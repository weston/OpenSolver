// Build view (#113): two 13x13 range editors (OOP left, IP right) painted with a weight slider,
// a card-button board picker, the bet-size form, and the solve panel with the convergence chart.

import { H, RANKS, SUITS, GLYPH, el, cardEl } from "./cards.js";
import { startPreview, previewOn } from "./preview.js";
import { parseRange, formatRange, rangeStats } from "./ranges.js";
import { flopPreviewOn, smartTree, flopStability, autoTrees } from "./settings.js";
import { get, post, toast, fail, prefs, fmt, fmtChips, fmtEvPct } from "./api.js";
import { drawChart } from "./chart.js";
import { openLibrary } from "./library.js";
import { STREETS, renderSizes, readSizes, validateSizes as validateSizeTable } from "./sizes.js";
import { chipsToBb100 } from "./preflop.js";
import { CHIPS } from "./preflop_spots.js";
import { mountSpotPicker, detachLine, attachLine } from "./spotpicker.js";
import { POT_TYPES, PREVIEW_PCT, FLOP_BET, flopBetOf, potTypeOf, autoTree, autoMatch, describeAuto } from "./autotree.js";

const $ = (id) => document.getElementById(id);

const DEFAULTS = {
  OOP: "AA,KK,QQ,JJ,TT,99,88,AK,AQ,AJ,AT,KQ,KJ,QJ,JT,T9s,98s,87s,76s,A5s,A4s",
  IP: "AA,KK,QQ,JJ,TT,99,88,77,66,AK,AQ,AJ,AT,A9s,A8s,KQ,KJ,KTs,QJ,QTs,JTs,T9s,98s,87s",
  board: ["Qs", "8d", "7s"],
};

let weight = 1;          // current paint weight (0..1)
const editors = {};
let board = [];
let builtSig = null;     // config signature of the tree currently in the solver
let onBuilt = () => {};
let spot = { name: null, sig: null };  // the library spot the form came from (#116)

/* ------------------------------------------------------------------ range editor */

class RangeEditor {
  constructor(root, player, onChange) {
    this.player = player;
    this.onChange = onChange;
    this.w = new Float32Array(1326);
    root.textContent = "";

    const head = el("div", "editor-head");
    this.title = el("h2", null, player === "OOP" ? "Out of position" : "In position");
    head.append(el("span", `badge ${player.toLowerCase()}`, player), this.title);
    this.stats = el("div", "stats");
    head.appendChild(this.stats);
    const tools = el("div", "editor-tools");
    const tb = (label, title, fn) => { const b = el("button", "btn small ghost", label); b.title = title; b.onclick = fn; tools.appendChild(b); };
    tb("Fill", "Set every hand to the click weight", () => { this.w.fill(weight); this.changed(); });
    tb("Clear", "Remove every hand", () => { this.w.fill(0); this.changed(); });
    tb("Copy", "Copy the range text", () => {
      navigator.clipboard && navigator.clipboard.writeText(this.text.value).then(() => toast("Range copied"), () => {});
    });
    tb("Load…", "Load a saved range", () => openLibrary({
      kind: "range", mode: "load", onLoad: (text, name) => { this.setText(text.trim()); this.source = name; toast(`Loaded “${name}” into ${player}`); },
    }));
    tb("Save…", "Save this range to the library", () => openLibrary({
      kind: "range", mode: "save", content: this.value(), suggest: this.source || "",
      onLoad: (_, name) => { this.source = name; },
    }));
    root.appendChild(head);

    this.grid = el("div", "rgrid");
    this.cells = H.classes.map((cls) => {
      const c = el("div", "cell");
      const fill = el("div", "fill"), lbl = el("div", "lbl", cls), val = el("div", "val");
      fill.appendChild(el("span"));
      fill.firstChild.style.background = `var(--${player.toLowerCase()})`;
      fill.firstChild.style.flexGrow = 1;
      c.append(fill, lbl, val);
      c.dataset.cls = cls;
      this.grid.appendChild(c);
      return { cls, c, fill, val };
    });
    // paint: press sets the target (toggle off if the cell already has the click weight), drag applies it
    let target = null;
    const apply = (cls) => { for (const i of H.byClass[cls]) this.w[i] = target; this.changed(true); };
    this.grid.addEventListener("pointerdown", (e) => {
      const c = e.target.closest(".cell");
      if (!c) return;
      e.preventDefault();
      const cls = c.dataset.cls;
      const cur = this.classAvg(cls);
      target = Math.abs(cur - weight) < 1e-4 && weight > 0 ? 0 : weight;
      apply(cls);
      this.grid.setPointerCapture(e.pointerId);
    });
    this.grid.addEventListener("pointermove", (e) => {
      if (target == null) return;
      const c = document.elementFromPoint(e.clientX, e.clientY);
      const cell = c && c.closest && c.closest(".rgrid .cell");
      if (cell && cell.parentElement === this.grid && Math.abs(this.classAvg(cell.dataset.cls) - target) > 1e-4) apply(cell.dataset.cls);
    });
    const end = () => { if (target != null) { target = null; this.changed(); } };
    this.grid.addEventListener("pointerup", end);
    this.grid.addEventListener("pointercancel", end);
    root.appendChild(this.grid);

    this.text = el("textarea", "rtext");
    this.text.spellcheck = false;
    this.text.placeholder = "AA,KK,AKs,AQo:0.5,…";
    this.err = el("div", "rerr");
    let t = null;
    this.text.addEventListener("input", () => {
      clearTimeout(t);
      t = setTimeout(() => this.setText(this.text.value, false), 250);
    });
    const foot = el("div", "editor-foot");
    foot.append(tools, this.err);
    root.append(this.text, foot);
  }

  classAvg(cls) {
    const idx = H.byClass[cls];
    let s = 0;
    for (const i of idx) s += this.w[i];
    return s / idx.length;
  }

  setText(text, rewrite = true, notify = true) {
    try {
      this.w = parseRange(text);
      this.text.classList.remove("invalid");
      this.err.textContent = "";
      this.draw();
      if (rewrite) this.text.value = formatRange(this.w);
      if (notify) this.onChange();
    } catch (e) {
      this.text.classList.add("invalid");
      this.err.textContent = e.message;
    }
  }

  changed(live = false) {
    this.draw();
    this.text.value = formatRange(this.w);
    this.text.classList.remove("invalid");
    this.err.textContent = "";
    if (!live) this.onChange();
  }

  draw() {
    for (const x of this.cells) {
      const a = this.classAvg(x.cls);
      x.fill.style.height = (a * 100).toFixed(1) + "%";
      x.c.classList.toggle("on-fill", a > 0.62);
      x.c.classList.toggle("blank", a === 0);
      x.val.textContent = a > 0 && a < 0.995 ? Math.round(a * 100) : "";
    }
    const st = rangeStats(this.w);
    this.stats.innerHTML = `<span><b>${fmt(st.combos, 0)}</b> combos</span><span><b>${fmt(st.pct)}%</b></span>`;
  }

  value() { return formatRange(this.w); }
}

/* ------------------------------------------------------------------ board picker */

/** The flop's three slots. Saved turn and river cards can be removed in the picker. */
function drawBoard() {
  const slots = $("board-slots");
  slots.textContent = "";
  slots.setAttribute("aria-label", board.length ? `Select board, current cards: ${board.join(" ")}` : "Select board");
  for (let i = 0; i < Math.max(3, board.length); i++) {
    if (i >= 3) slots.appendChild(el("span", "sep"));
    if (board[i]) {
      slots.appendChild(cardEl(board[i]));
    } else {
      const ph = el("span", "pc placeholder");
      ph.appendChild(el("span", "r", "F"));
      ph.title = "flop";
      slots.appendChild(ph);
    }
  }
  document.querySelectorAll("#deck button").forEach((b) => {
    const picked = board.includes(b.dataset.card);
    b.classList.toggle("picked", picked);
    b.classList.toggle("used", !picked && board.length >= 3);
  });
  syncNext();
}

function buildDeck() {
  const deck = $("deck");
  deck.textContent = "";
  for (const s of SUITS) for (const r of RANKS) {
    const card = r + s;
    const b = el("button");
    b.dataset.card = card;
    b.style.background = `var(--suit-${s})`;
    b.append(el("span", null, r), el("small", null, GLYPH[s]));
    b.title = card;
    b.onclick = () => {
      if (boardDue) { board = []; boardDue = false; }  // the dimmed flop was the ranges before: a new one starts here
      const i = board.indexOf(card);
      if (i >= 0) board.splice(i, 1);
      else if (board.length < 3) board.push(card);
      if (board.length >= 3) boardDue = false;
      boardChanged();
      if (i < 0 && board.length === 3) $("tree-board-picker").hidePopover();  // the flop is complete
    };
    deck.appendChild(b);
  }
}

function boardChanged() { drawBoard(); saveForm(); }

/* The next step is the accent button: the board after the ranges change (a preset line reaching a flop),
 * then Build & solve, then Browse once the solve is done, and Build & solve again once the form no longer
 * matches the tree built (formChanged): Browse would show the old one. */
let boardDue = false, solvedNow = false, formChanged = false;
function syncNext() {
  const due = boardDue || board.length < 3;
  document.querySelector(".tree-board").classList.toggle("due", due);
  $("btn-solve").classList.toggle("primary", !due && (!solvedNow || formChanged));
  const browse = $("btn-to-study"), next = solvedNow && !formChanged;
  browse.classList.toggle("ghost", !next);
  browse.classList.toggle("primary", next);
  browse.classList.toggle("ready", next);
}

/* ------------------------------------------------------------------ form */

const sizesBody = () => $("sizes-body");

/* The tree: Manual (the default) builds the sizes table; Auto (autotree.js) builds the Auto tree of the pot type the preflop line gives
 * (its raises: single-raised or limped, else 3-bet or 4-bet), and keeps the card collapsed. Ranges with no preflop line (Custom, changed by hand, a saved spot's) have no pot type,
 * so their tree is Manual's until a line is picked again. The table is kept as it is while Auto is on
 * ("tree-manual"), so switching back finds it again. With Settings' Auto trees off there is no switch:
 * the card is the table, as Manual. The choice is kept as "tree-build": "tree-mode" was saved while Auto
 * was the default, so it is left behind and every tree starts Manual once. */
let treeMode = prefs.get("tree-build", "manual") === "auto" ? "auto" : "manual";
// the pot type of the preflop line's flop last put in the form, and whether the ranges are still the line's
let potType = POT_TYPES[prefs.get("tree-pot", null)] ? prefs.get("tree-pot", null) : null;
let fromLine = prefs.get("preflop-spot", null)?.active !== false;
let flopBet = flopBetOf(prefs.get("tree-flop-bet", FLOP_BET)) || FLOP_BET;   // the c-bet: the one size Auto asks for
let formReady = false;   // loadForm has run: a change of range source saves the form
const autoReady = () => fromLine && !!potType;   // a pot type from the preflop line
const autoOn = () => autoTrees() && treeMode === "auto" && autoReady();

/** The sizes table and the settings under it, as the tree part of a form. */
function manualTree() {
  const f = readSizes(sizesBody());
  f.cap_allin = $("f-cap-allin").checked;
  const extra = [...pioExtra];
  const merge = $("f-merge-similar").checked;
  const threshold = $("f-merge-threshold").value;
  // on by default: a form with it off says so (a spot that says nothing merges)
  extra.push(`#MergeSimilarBets#${merge ? "True" : "False"}`);
  if (merge || (threshold !== "" && Number(threshold) !== 5))
    extra.push(`#MergeSimilarBetsThreshold#${threshold}`);
  if (extra.length) f.pio_extra = extra;
  return f;
}

function readForm() {
  const f = {
    range_oop: editors.OOP.value(), range_ip: editors.IP.value(), board: board.join(""),
    pot: Number($("f-pot").value), stack: Number($("f-stack").value), big_blind: Number($("f-bb").value),
    allin_threshold: Number($("f-allin-threshold").value), add_allin_limit: Number($("f-allin-limit").value),
  };
  return Object.assign(f, autoOn() ? autoTree(potType, flopBet) : manualTree());
}

/** The Tree card for the mode: Auto collapsed to its pot type and a line of its sizes, Manual the table. */
function syncTreeMode() {
  const auto = autoOn();
  prefs.set("tree-auto-on", auto);   // Settings' autoTreeMode: Browse's early open and accent Sizes
  $("tree-card").classList.toggle("auto", auto);
  $("tree-mode").classList.toggle("hidden", !autoTrees());
  for (const b of document.querySelectorAll("#tree-mode button")) {
    const on = b.dataset.mode === (auto ? "auto" : "manual");
    b.classList.toggle("active", on);
    b.setAttribute("aria-pressed", String(on));
    if (b.dataset.mode === "auto") {
      b.disabled = !autoReady();
      b.title = autoReady() ? "A small tree that solves fast, for the preflop line's pot; the sizes from the turn on are found in Browse"
        : "Auto needs the preflop line: its raises say what pot this is. Pick Preset in Ranges (or an action on the line).";
    }
  }
  if (potType) $("tree-pot").textContent = `${POT_TYPES[potType]}, from the preflop line`;
  const fb = $("tree-flop-bet");
  if (document.activeElement !== fb) { fb.value = flopBet; fb.classList.remove("invalid"); }
  const box = $("tree-auto-sizes");
  box.textContent = "";
  for (const r of describeAuto(potType, flopBet)) {
    const d = el("span", "ta-street");
    d.append(el("b", null, r.street[0].toUpperCase() + r.street.slice(1)), ` bet ${r.bet} · raise ${r.raise}`);
    d.title = `Up to ${r.cap} bets and raises on the ${r.street}, the last one all-in`;
    box.appendChild(d);
  }
}

function setTreeMode(m) {
  if (m === treeMode || (m === "auto" && !autoReady())) return;
  treeMode = m;
  prefs.set("tree-build", m);
  syncTreeMode();
  if (m === "manual") validateSizes();
  saveForm();
}

function setFlopBet(v) {
  const fb = flopBetOf(v);
  $("tree-flop-bet").classList.toggle("invalid", !fb);
  if (!fb || fb === flopBet) return;
  flopBet = fb;
  prefs.set("tree-flop-bet", fb);
  syncTreeMode();
  saveForm();
}

/* PioViewer settings the form has no field for (#317), kept from an imported tree file and sent
 * with every build: street caps, forced bets, unified re-raises, hand edits. */
let pioExtra = [];

function describePioExtra(lines) {
  const kv = Object.fromEntries(lines.map((l) => { const m = l.match(/^#([^#]+)#(.*)$/); return m ? [m[1], m[2]] : ["", ""]; }));
  const out = [];
  if (/^true$/i.test(kv.CapEnabled || "") && kv.CapPerStreet) out.push(`street caps ${kv.CapPerStreet.split(/\\n/).join("/")}`);
  if (/^true$/i.test(kv.ForceOOPBet || "")) out.push("OOP must bet the flop");
  if (/^true$/i.test(kv.ForceIPBet || "")) out.push("IP must bet the flop");
  if (/^true$/i.test(kv.UseUnifiedRaiseAfterRaise || "")) out.push(`re-raises ${kv.UnifiedRaiseAfterRaise || ""}`);
  const edits = lines.filter((l) => /^#(Removed|Extra)Lines/.test(l))
    .reduce((n, l) => n + l.replace(/^#[^#]+#/, "").split(/\\+0/).filter((p) => p.trim()).length, 0);
  if (edits) out.push(`${edits} hand-edited line${edits === 1 ? "" : "s"}`);
  return out.length ? out.join(", ") : `${lines.length} PioViewer setting${lines.length === 1 ? "" : "s"}`;
}

function renderPioExtra() {
  $("pio-extra").classList.toggle("hidden", !pioExtra.length);
  $("pio-extra-text").textContent = pioExtra.length ? `Also from PioViewer: ${describePioExtra(pioExtra)}.` : "";
}

function saveForm() {
  const f = readForm();
  prefs.set("build", f);
  prefs.set("tree-manual", manualTree());
  updateSpr();
  markDirty();
  markSpot();
}

function loadForm() {
  const saved = prefs.get("build", null);
  applyForm(saved);
  const manual = prefs.get("tree-manual", null);   // the table as Manual left it (the form may be Auto's)
  if (manual && typeof manual === "object") applyTree(manual);
  const sp = prefs.get("spot", null);
  if (sp && sp.sig === sig(spotForm())) spot = sp;
  else if (sp && sp.sig === legacySig(spotForm())) { spot = { ...sp, sig: sig(spotForm()) }; prefs.set("spot", spot); }
  markSpot();
  if (!saved) openDefaultSpot();
}

const DEFAULT_SPOT = "HUNL 3BP";

/** A Tree tab with no form of its own (a first launch, or the app on a port it has not had before)
 *  opens the library's HUNL 3BP spot; the built-in form above stays if that spot has been deleted. */
async function openDefaultSpot() {
  let c = null;
  try { c = (await get(`/api/library/get?kind=config&name=${encodeURIComponent(DEFAULT_SPOT)}`)).content; } catch (e) { return; }
  if (!c || typeof c !== "object" || prefs.get("build", null)) return;  // gone, or the form was edited meanwhile
  detachLine();  // the spot's own ranges, as any saved spot's: no preflop line, so a Manual tree
  applyForm(c);
  validateSizes();
  prefs.set("build", readForm());
  prefs.set("tree-manual", manualTree());
  setSpot(DEFAULT_SPOT);
  markDirty();
}

/** Put a saved config (or null for the defaults) into the form. */
function applyForm(f) {
  editors.OOP.setText(f && f.range_oop != null ? f.range_oop : DEFAULTS.OOP, true, false);
  editors.IP.setText(f && f.range_ip != null ? f.range_ip : DEFAULTS.IP, true, false);
  board = f && typeof f.board === "string" ? cleanBoard(f.board) : [...DEFAULTS.board];
  boardDue = false;
  if (f && f.accuracy != null && Number.isFinite(Number(f.accuracy))) {
    $("f-accuracy").value = f.accuracy;
    prefs.set("accuracy", $("f-accuracy").value);  // 3. as typing does: an opened spot survives a reload (#384)
  }
  if (f) {
    const set = (id, v) => { if (v != null && Number.isFinite(v)) $(id).value = v; };
    set("f-pot", f.pot); set("f-stack", f.stack); set("f-bb", f.big_blind ?? 100);
    set("f-allin-threshold", f.allin_threshold); set("f-allin-limit", f.add_allin_limit);
  }
  applyTree(f);
  drawBoard();
  updateSpr();
}

/** The tree part of a saved form into the sizes table and the settings under it. */
function applyTree(f) {
  renderSizes(sizesBody(), STREETS, f || {});
  $("f-cap-allin").checked = f?.cap_allin !== false;
  let mergeFlag, threshold;
  pioExtra = [];
  const extra = Array.isArray(f?.pio_extra) ? f.pio_extra.map(String) : [];
  for (const line of extra) {
    const [, key, value = ""] = line.split("#");
    if (key === "MergeSimilarBets") mergeFlag = value.trim().toLowerCase() === "true";
    else if (key === "MergeSimilarBetsThreshold") threshold = value.trim();
    else pioExtra.push(line);
  }
  const merge = mergeFlag ?? true;  // on unless the spot turns it off
  $("f-merge-similar").checked = merge;
  $("f-merge-threshold").disabled = !merge;
  $("f-merge-threshold").value = threshold ?? (mergeFlag === true ? 12 : 5);  // 12: a PioViewer file turning it on alone
  renderPioExtra();
}

function updateSpr() {
  const p = Number($("f-pot").value), s = Number($("f-stack").value);
  $("f-spr").textContent = p > 0 && s > 0 ? (s / p).toFixed(2) : "—";
}

function validateSizes() { return validateSizeTable(sizesBody()); }

/* An empty number input reads as 0, and the server takes 0 literally: a 0 all-in threshold turns
 * every bet into a shove, a 0 "add all-in below" never adds one, a 0 pot builds a tree with no
 * bets. So each of these must hold before a build (the target, before a solve). */
const NUMBER_FIELDS = {
  "f-pot": ["Pot (a whole number of chips, at least 1)", (v) => Number.isInteger(v) && v >= 1],
  "f-stack": ["Effective stack (a whole number of chips, at least 1)", (v) => Number.isInteger(v) && v >= 1],
  "f-bb": ["Big blind (a whole number of chips, at least 1)", (v) => Number.isInteger(v) && v >= 1],
  "f-allin-threshold": ["All-in threshold (above 0)", (v) => v > 0],
  "f-allin-limit": ["Add all-in below (0 or more)", (v) => v >= 0],
  "f-merge-threshold": ["Merge threshold (0 or more)", (v) => v >= 0],
  "f-accuracy": ["Target exploitability (above 0)", (v) => v > 0],
};
function checkNumber(id) {
  const raw = $(id).value.trim();
  const good = $(id).disabled || (raw !== "" && Number.isFinite(Number(raw)) && NUMBER_FIELDS[id][1](Number(raw)));
  $(id).classList.toggle("invalid", !good);
  return good;
}
/** Names of the invalid fields among ids (marked in the form), empty when all are fine. */
function badNumbers(ids) { return ids.filter((id) => !checkNumber(id)).map((id) => NUMBER_FIELDS[id][0]); }

const sig = (f) => JSON.stringify(f);
/** A form's signature as it was before merging similar sizes became the default (#630), when the form
 *  wrote no merge lines with merging off: so a spot remembered from then is still recognised. */
function legacySig(f) {
  const extra = (f.pio_extra || []).filter((l) => !/^#MergeSimilarBets(Threshold)?#/.test(l));
  const g = { ...f };
  if (extra.length) g.pio_extra = extra; else delete g.pio_extra;
  return sig(g);
}

/* ------------------------------------------------------------------ spots (library configs, #116) */

function spotContent() { return { schema: 1, ...readForm(), accuracy: Number($("f-accuracy").value) }; }
// Spot "edited" state also tracks the target accuracy, which is not part of the tree (review of #127).
function spotForm() { return { ...readForm(), accuracy: $("f-accuracy").value }; }

function markSpot() {
  $("spot-name").textContent = spot.name || "Unsaved";
  $("spot-dirty").classList.toggle("hidden", !spot.name || spot.sig === sig(spotForm()));
}

function setSpot(name) {
  spot = { name, sig: sig(spotForm()) };
  prefs.set("spot", spot);
  markSpot();
}

function openSpot() {
  openLibrary({
    kind: "config", mode: "load",
    onLoad: (c, name) => {
      detachLine();  // the spot's own ranges
      seatTitles();
      // the spot's own ranges have no preflop line, so its tree is the table's (Manual), whatever it is
      applyForm(c);
      if (autoMatch(c)) { flopBet = flopBetOf(c.flop_bet) || FLOP_BET; prefs.set("tree-flop-bet", flopBet); }
      syncTreeMode();
      validateSizes();
      prefs.set("build", readForm());
      prefs.set("tree-manual", manualTree());
      setSpot(name);
      markDirty();
      const n = Array.isArray(c.locks) ? c.locks.length : 0;
      toast(`Opened spot “${name}”${n ? ` · ${plural(n, "node lock")}, set again when you build it` : ""}`);
    },
  });
}

const plural = (n, w) => `${n} ${w}${n === 1 ? "" : "s"}`;

/* ------------------------------------------------------------------ the preflop line (#643) */

// The Ranges card's preflop line (spotpicker.js) fills both ranges, the pot and the stack at each
// heads-up flop it reaches; while it is open the deciding seat's strategy grid stands where the editors
// are. Custom, a range changed by hand, or a saved spot's ranges grey the line out (the editors show,
// nothing else moves) until Preset is chosen or an action picked.
function showSource(source) {
  const line = source === "preflop";
  if (line !== fromLine) {   // the ranges are the line's again, or no longer: Auto has a pot type, or not
    fromLine = line;
    syncTreeMode();
    if (!autoOn()) validateSizes();
    if (formReady) saveForm();
  }
  const seg = $("range-source");
  seg.classList.toggle("hidden", !source);
  for (const b of seg.querySelectorAll("button")) {
    b.classList.toggle("active", b.dataset.source === source);
    b.setAttribute("aria-pressed", String(b.dataset.source === source));
  }
}

// The editors and the strategy grid take turns in one place, as tall as the taller of them, so that
// nothing below moves when they swap.
let rangeAreaHeight = 0;
function showRanges(what) {
  const editorsEl = document.querySelector(".range-setup .editors"), grid = $("pf-body");
  for (const e of [editorsEl, grid]) e.style.minHeight = "";
  rangeAreaHeight = Math.max(rangeAreaHeight, editorsEl.offsetHeight, grid.offsetHeight);  // the one showing
  editorsEl.classList.toggle("hidden", what !== "ranges");
  document.querySelector(".weight-tool").classList.toggle("hidden", what !== "ranges");  // painting is for the editors
  grid.classList.toggle("hidden", what === "ranges");
  rangeAreaHeight = Math.max(rangeAreaHeight, editorsEl.offsetHeight, grid.offsetHeight);  // and the other
  for (const e of [editorsEl, grid]) e.style.minHeight = `${rangeAreaHeight}px`;
}

/** The editors' headings, with the seats a preflop line gives them. */
function seatTitles(oop, ip) {
  editors.OOP.title.textContent = `Out of position${oop ? ` · ${oop}` : ""}`;
  editors.IP.title.textContent = `In position${ip ? ` · ${ip}` : ""}`;
}

/** A heads-up flop from the preflop line: its ranges, pot and stack into the form; the board and the
 *  sizes stay. */
function applyPreflopSpot(o, set) {
  const before = editors.OOP.value() + "|" + editors.IP.value();
  editors.OOP.setText(o.range_oop, true, false);
  editors.IP.setText(o.range_ip, true, false);
  // new ranges (not the same line again, as on a reload): the flop is what to pick next
  if (editors.OOP.value() + "|" + editors.IP.value() !== before) boardDue = true;
  editors.OOP.source = `${set.name}/${o.label} ${o.oop}`;
  editors.IP.source = `${set.name}/${o.label} ${o.ip}`;
  seatTitles(o.oop, o.ip);
  $("f-pot").value = o.pot;
  $("f-stack").value = o.stack;
  $("f-bb").value = CHIPS;  // the preflop line's chips (preflop_spots.js)
  if (o.raises != null && POT_TYPES[potTypeOf(o.raises)]) {   // the Auto tree for this pot
    potType = potTypeOf(o.raises);
    prefs.set("tree-pot", potType);
  }
  fromLine = true;
  syncTreeMode();
  checkNumber("f-pot");
  checkNumber("f-stack");
  checkNumber("f-bb");
  saveForm();
  syncNext();
}

function rangeEdited() {
  detachLine();
  saveForm();
}

/** Save the form as a spot. The node locks set on the tree built from this very form go with it
 *  (#200); building the spot again sets them again. */
async function saveSpot() {
  const suggest = spot.name || (board.length ? `Spots/${board.join("")}` : "");
  const content = spotContent();
  if (treeReady && builtSig === sig(buildForm())) {
    try {
      const r = await get("/api/lock/export");
      if (r.locks && r.locks.length) content.locks = r.locks;
    } catch (e) { toast(`The node locks could not be read, so the spot is saved without them: ${e.message || e}`, "err"); }
  }
  // the dialog's preview lists the locks that go with the spot
  openLibrary({ kind: "config", mode: "save", content, suggest, onLoad: (_, name) => setSpot(name) });
}

/** The saved spot's node locks when the form is that spot, unchanged; else null. */
async function savedSpotLocks() {
  if (!spot.name || spot.sig !== sig(spotForm())) return null;
  try {
    const r = await get(`/api/library/get?kind=config&name=${encodeURIComponent(spot.name)}`);
    const locks = r.content && r.content.locks;
    return Array.isArray(locks) && locks.length ? locks : null;
  } catch (e) { return null; }  // renamed or deleted since: build without
}
function syncResume() {
  $("btn-resume").disabled = busy || !treeReady || treeBB > 0;
}

function markDirty() {
  const tag = $("build-state");
  const same = !!builtSig && builtSig === sig(buildForm());
  formChanged = !!builtSig && !same;
  syncNext();
  if (!builtSig) { tag.textContent = "not built"; tag.className = "tag"; return; }
  tag.textContent = same ? "built" : "changed — rebuild";
  tag.className = same ? "tag ok" : "tag";
}

/* ------------------------------------------------------------------ build & solve */

function syncSolveMode() {
  const stability = flopStability();
  $("target-exploitability").classList.toggle("hidden", stability);
  $("solve-details").classList.toggle("hidden", stability);
  $("preview-info").classList.toggle("hidden", stability);
  $("solve-progress").classList.toggle("hidden", !stability);
  $("f-accuracy").disabled = stability;
  if (stability) $("f-accuracy").classList.remove("invalid");
}

let busy = false;
let treeReady = false, rootPotNow = 0;
let treeBB = 0;   // chips in a big blind of the tree in the solver when it is a preflop tree, else 0
function setBusy(b, label) {
  busy = b;
  $("btn-build").disabled = b;
  $("btn-solve").disabled = b;
  syncResume();
  if (label) info(label);
}
/** A status line: html for our own messages; an error is plain text (it can echo server or file input, #384). */
function info(html, err = false) {
  const box = $("build-info");
  if (!err) { box.innerHTML = html; return; }
  const s = document.createElement("span");
  s.className = "err";
  s.textContent = html;
  box.replaceChildren(s);
}

/** A saved/imported board: 0-5 distinct valid cards, else none (#384). */
function cleanBoard(text) {
  const cards = typeof text === "string" ? text.replace(/\s+/g, "").match(/../g) || [] : [];
  const ok = cards.length <= 5 && cards.every((c) => /^[2-9TJQKA][cdhs]$/.test(c)) && new Set(cards).size === cards.length;
  return ok ? cards : [];
}

function memLine(text) {
  const m = /([\d.]+)\s*(MB|GB|KB)/i.exec(text || "");
  return m ? `${m[1]} ${m[2].toUpperCase()}` : "";
}

function buildForm() { return { ...readForm(), smart_tree: smartTree() }; }

async function build(willSolve = false) {
  if (!autoOn() && !validateSizes()) { info("Fix the highlighted sizes: 33 (% pot), 2e (geometric), 3x (raises only), a (all-in).", true); return false; }
  if (board.length < 3) { info("Pick at least a flop (3 cards).", true); return false; }
  const bad = badNumbers(["f-pot", "f-stack", "f-bb", "f-allin-threshold", "f-allin-limit", "f-merge-threshold"]);
  if (bad.length) { info(`Fix ${bad.join(", ")}.`, true); return false; }
  const f = buildForm();
  setBusy(true, "Generating the tree…");
  paintSolveBar("idle");
  if (willSolve) paintSolveBar("running");
  try {
    const g = await post("/api/generate", { ...f, flop_preview: flopPreviewOn() });
    let est = "";
    try { est = memLine((await get("/api/estimate")).text); } catch (e) { /* estimate is optional */ }
    info(`${g.lines} lines${est ? ` · about ${est}` : ""} — building…`);
    const b = await post("/api/build");
    builtSig = sig(f);
    treeReady = true;
    treeBB = 0;
    rootPotNow = f.pot;   // the target of a Resume right after this build (before a poll sets it)
    const total = /TOTAL\D*(\d+)/.exec(b.node_count);
    let locked = "";
    const locks = await savedSpotLocks();
    if (locks) {
      const r = await post("/api/lock/apply", { locks });
      locked = ` · ${plural(r.applied.length, "node lock")} from the spot`;
      if (r.skipped.length) {
        locked += `, ${r.skipped.length} skipped`;
        toast(`${plural(r.skipped.length, "lock")} of the spot did not fit the tree: ${r.skipped.map((x) => `${x.id} (${x.error})`).join("; ")}`, "err");
      }
    }
    info(`Built: ${total ? Number(total[1]).toLocaleString() + " nodes" : "ok"}${est ? ` · ${est}` : ""}${locked}`);
    markDirty();
    onBuilt();
    return true;
  } catch (e) {
    paintSolveBar("idle");
    info(String(e.message || e), true);
    return false;
  } finally { setBusy(false); }
}

async function solve() {
  const bad = badNumbers(["f-accuracy"]);
  if (bad.length) { info(`Fix ${bad.join(", ")}.`, true); return; }
  const pot = rootPotNow || Number($("f-pot").value);
  const pct = Number($("f-accuracy").value);
  const accuracy = ((Number.isFinite(pct) && pct > 0 ? pct : 0.3) / 100) * pot;
  if (solveStarting) return;  // a double click sent two solves; the second failed with "solver is running" (#386)
  solveStarting = true;
  if ($("solve-progress").dataset.motion !== "running") paintSolveBar("idle");
  paintSolveBar("running");
  try {
    // Auto trees: Browse opens once the solve is within PREVIEW_PCT of the pot, and it carries on. With
    // the instant flop preview it opens on that, which gives way to the solve at the same point.
    const r = await post("/api/solve", {
      accuracy, preview: previewOn() || (flopPreviewOn() && board.length === 3), preview_at: (PREVIEW_PCT / 100) * pot, flop_stability: flopStability(),
    });
    if (!r.preview) toast("Solving…");
    startPreview(!!r.preview);
  } catch (e) { paintSolveBar("idle"); fail(e); } finally { solveStarting = false; }
}
let solveStarting = false;

/** The Study view's board picker: the same tree (ranges, sizes, everything in the form) on other
 *  root cards, rebuilt and solved like Build & solve. False if a build or solve start is busy. */
export async function rebuildWithBoard(cards) {
  if (busy) return false;
  board = [...cards];
  boardChanged();
  toast(`Rebuilding on ${cards.join(" ")}…`);
  if (!(await build(true))) {   // the Build panel shows why; say it here too (the Study view is open)
    toast($("build-info").textContent || "The build failed", "err");
    return true;
  }
  rootPotNow = Number($("f-pot").value);
  await solve();
  return true;
}

/** Always rebuild from the form (a fresh tree), then solve it. */
async function buildAndSolve() {
  if (!(await build(true))) return;
  rootPotNow = Number($("f-pot").value);
  await solve();
}

/* ------------------------------------------------------------------ live progress */

const solveMotion = [
  { lead: 0.16, limit: 0.42, duration: 12000 },
  { lead: 0.54, limit: 0.76, duration: 24000 },
  { lead: 0.84, limit: 0.94, duration: 14000 },
];
let fillAnimation;

function paintSolveBar(motion, stage = 0) {
  const bar = $("solve-progress"), fill = bar.firstElementChild;
  const previous = bar.dataset.motion;
  if (motion === "running" && stage === 0) bar.removeAttribute("aria-valuenow");
  else bar.setAttribute("aria-valuenow", stage);
  bar.style.setProperty("--measured", motion === "running" && !stage ? 0.08 : stage / 3);
  if (motion === previous && (motion !== "running" || stage <= Number(bar.dataset.stage))) return;

  const transform = getComputedStyle(fill).transform;
  const current = transform === "none" || (previous === "done" && motion === "running")
    ? 0 : new DOMMatrixReadOnly(transform).a;
  const from = `scaleX(${current})`;
  fillAnimation?.cancel();
  bar.dataset.motion = motion;
  bar.dataset.stage = stage;
  if (motion === "idle" || motion === "paused") {
    fill.style.transform = motion === "idle" ? "scaleX(0)" : from;
    return;
  }
  const done = motion === "done";
  const target = done ? 1 : Math.max(current, solveMotion[stage].limit);
  const end = `scaleX(${target})`;
  fill.style.transform = end;
  if (matchMedia("(prefers-reduced-motion: reduce)").matches) return;
  const frames = [{ transform: from, easing: "ease-out" }];
  if (!done) {
    const { lead, duration } = solveMotion[stage];
    frames.push({ transform: `scaleX(${Math.max(current, lead)})`, offset: 360 / duration, easing: "cubic-bezier(.15,.75,.3,1)" });
  }
  frames.push({ transform: end });
  fillAnimation = fill.animate(frames, done ? 280 : solveMotion[stage].duration);
}

/** bb: chips in a big blind when the tree in the solver is a preflop tree (its exploitability is
 *  then shown in bb/100), else 0. EVs are a share of the root's pot for both kinds (#459). */
export function updateProgress(st, series, rootPot, bb = 0) {
  const solving = st && st.solving;
  treeReady = !!(st && st.tree);
  if (rootPot) rootPotNow = rootPot;
  treeBB = treeReady ? bb : 0;
  $("btn-stop").classList.toggle("hidden", !solving);
  $("btn-solve").classList.toggle("hidden", !!solving);
  $("btn-resume").classList.toggle("hidden", !!solving);
  syncResume();
  const pre = treeBB > 0;
  const pot = rootPot || Number($("f-pot").value) || 1;
  if (pre) drawChart($("chart"), series, treeBB, null, "bb/100");
  else {
    const useTarget = series?.length ? !st?.flop_stability : !$("f-accuracy").disabled;
    drawChart($("chart"), series, pot, useTarget ? Number($("f-accuracy").value) : null);
  }
  const last = series && series.length ? series[series.length - 1] : null;
  const stage = st?.stability_stage ?? 0;
  const hasResult = st?.tree && st.iters > 0 && last;
  const reachedAccuracy = hasResult && !st.partial && st.solver_status === "stopped (required accuracy reached)";
  // the Browse button: there once a tree is built, the main button once its solve is done
  const solved = !solving && !busy && !solveStarting && hasResult && (stage === 3 || reachedAccuracy);
  $("btn-to-study").classList.toggle("hidden", !treeReady);
  solvedNow = !!solved;
  syncNext();   // Browse's accent too
  if (!busy && !solveStarting) {
    if (stage === 3 || reachedAccuracy) paintSolveBar("done", 3);
    else if (solving && !st.suspended) paintSolveBar("running", stage);
    else if (hasResult || st?.suspended) paintSolveBar("paused", stage);
    else paintSolveBar("idle");
  }
  const box = $("solve-stats");
  box.textContent = "";
  const kv = (k, v) => { const d = el("div", "kv"); d.append(el("div", "k", k), el("div", "v num", v)); box.appendChild(d); };
  kv("Exploitability", !last ? "—" : pre ? fmt(chipsToBb100(last.explo, treeBB), 2) + " bb/100" : fmt((last.explo / pot) * 100, 3) + "%");
  kv("Time", last ? fmt(last.t, 1) + "s" : "—");
  kv(pre ? "EV BB (OOP)" : "EV OOP", last ? fmtEvPct(last.ev_oop, pot) : "—");
  kv(pre ? "EV SB (IP)" : "EV IP", last ? fmtEvPct(last.ev_ip, pot) : "—");
  $("chart-legend").textContent = st && st.iters ? `${st.iters} iterations` : "";
}

/* ------------------------------------------------------------------ init */

export function initBuild({ built }) {
  $("smart-tree").addEventListener("change", markDirty);
  $("flop-stability").addEventListener("change", syncSolveMode);
  syncSolveMode();
  onBuilt = built || onBuilt;
  editors.OOP = new RangeEditor(document.querySelector('.editor[data-player="OOP"]'), "OOP", rangeEdited);
  editors.IP = new RangeEditor(document.querySelector('.editor[data-player="IP"]'), "IP", rangeEdited);
  buildDeck();
  const picker = $("tree-board-picker"), selectBoard = $("board-slots");
  selectBoard.onclick = () => {
    if (picker.matches(":popover-open")) { picker.hidePopover(); return; }
    picker.showPopover();
    const anchor = selectBoard.getBoundingClientRect(), bounds = picker.getBoundingClientRect();
    picker.style.left = `${Math.max(12, Math.min(innerWidth - bounds.width - 12, anchor.left))}px`;
    picker.style.top = `${Math.max(12, anchor.bottom + bounds.height + 6 <= innerHeight - 12 ? anchor.bottom + 6 : anchor.top - bounds.height - 6)}px`;
  };
  picker.addEventListener("beforetoggle", (event) => selectBoard.setAttribute("aria-expanded", String(event.newState === "open")));

  const slider = $("weight");
  const setW = (v) => {
    weight = v / 100;
    slider.value = v;
    slider.style.setProperty("--p", v + "%");
    $("weight-out").textContent = v + "%";
    document.querySelectorAll(".presets button").forEach((b) => b.classList.toggle("active", Number(b.dataset.w) === Number(v)));
  };
  slider.oninput = () => setW(Number(slider.value));
  document.querySelectorAll(".presets button").forEach((b) => (b.onclick = () => setW(Number(b.dataset.w))));
  setW(100);

  const clearBoard = () => { board = []; boardChanged(); };
  $("board-clear").onclick = clearBoard;
  $("board-picker-clear").onclick = clearBoard;
  $("f-merge-similar").oninput = () => {
    $("f-merge-threshold").disabled = !$("f-merge-similar").checked;
    checkNumber("f-merge-threshold");
  };
  // the sizes, and the pot, stack, blind and all-in fields beside the board (outside .tree-form)
  for (const part of document.querySelectorAll(".tree-form, .tree-basics"))
    part.addEventListener("input", () => { validateSizes(); saveForm(); });
  $("f-accuracy").addEventListener("input", () => { prefs.set("accuracy", $("f-accuracy").value); markSpot(); });
  let acc = prefs.get("accuracy", null);
  if (acc != null && !Number.isFinite(Number(acc))) acc = null;  // a damaged pref, not "[object Object]" (#392)
  if (acc) $("f-accuracy").value = acc;

  for (const b of document.querySelectorAll("#tree-mode button")) b.onclick = () => setTreeMode(b.dataset.mode);
  $("tree-flop-bet").addEventListener("input", (e) => setFlopBet(e.target.value));
  $("tree-flop-bet").addEventListener("change", () => syncTreeMode());
  syncTreeMode();
  window.addEventListener("auto-trees", () => { syncTreeMode(); if (!autoOn()) validateSizes(); saveForm(); });
  $("spot-open").onclick = openSpot;
  for (const b of document.querySelectorAll("#range-source button"))
    b.onclick = () => (b.dataset.source === "preflop" ? attachLine() : detachLine());
  mountSpotPicker($("pf-panel"), $("pf-body"), applyPreflopSpot, showRanges, showSource);
  window.addEventListener("resize", () => { rangeAreaHeight = 0; });
  $("spot-save").onclick = saveSpot;
  $("pio-extra-clear").onclick = () => { pioExtra = []; renderPioExtra(); saveForm(); };
  $("btn-build").onclick = () => { if (!busy) build(); };
  $("btn-solve").onclick = () => { if (!busy) buildAndSolve(); };
  $("btn-resume").onclick = () => { if (!busy && treeReady && treeBB === 0) solve(); };
  for (const id of Object.keys(NUMBER_FIELDS))   // a marked field clears once it is fixed
    $(id).addEventListener("input", () => { if ($(id).classList.contains("invalid")) checkNumber(id); });
  $("btn-stop").onclick = async () => { try { await post("/api/stop"); } catch (e) { fail(e); } };
  loadForm();
  formReady = true;
  validateSizes();
  markDirty();
  syncResume();
}

export function treeLoadedElsewhere() { builtSig = null; markDirty(); }

// The Build form as a tree config for the job queue (#196): everything but the board, which each job sets.
export function currentTree(withBoard = false) {
  if (!autoOn() && !validateSizes()) throw new Error("Fix the highlighted sizes on the Tree tab first.");
  const bad = badNumbers(["f-pot", "f-stack", "f-bb", "f-allin-threshold", "f-allin-limit", "f-merge-threshold"]);
  if (bad.length) throw new Error(`Fix ${bad.join(", ")} on the Tree tab first.`);
  const f = readForm();
  if (!f.range_oop || !f.range_ip) throw new Error("Set both ranges on the Tree tab first.");
  return { ...f, smart_tree: smartTree(), board: withBoard ? f.board : "" };
}
