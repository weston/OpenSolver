// Sizes panel (#117, made seamless; steps #630): at a decision, solve from here with other sizes, or find
// the best N of a list of candidates. The result is shown in place: the tree being browsed answers from
// the re-solve at and below that node (viewer/resolve.py overlay), with the same ids, tabs and line,
// until "Restore original". Sizes again below that node re-solves from there inside it (nested; "Restore
// previous sizes" goes back one level). Nothing is saved; the main tree itself is untouched.
//
// The panel goes through three steps, each with its buttons in a footer whose primary one is on the right:
// choose (Close · Solve / Find best), solving (Stop), and the result (Restore original | Other sizes · Done).
// Find best has no result step: the panel closes on the best sizes, and a toast names them.

import { el } from "./cards.js";
import { get, post, toast, fail, prefs, fmt, fmtEvPct, q } from "./api.js";
import { study, sizesHere, variantChanged, variantText, nodeEv } from "./study.js";
import { STREETS, renderSizes, readSizes, validateSizes, SIZE_RE, RAISE_RE, sizeParts, inBounds } from "./sizes.js";
import { autoTrees } from "./settings.js";
import { AUTO_BEST, autoBestLabel, autoMatch } from "./autotree.js";

const $ = (id) => document.getElementById(id);

const R = {
  id: null,        // the node the panel is open at
  ctx: null,       // /api/resolve/context there
  timer: null,     // status poll while a job runs
  job: null,       // {kind, node, before} of the job this page started
  shown: null,     // the applied re-solve ({root, sizes, ...}) last seen in /api/resolve/status (the innermost)
  layers: [],      // every re-solve shown, outermost first (a re-solve inside a shown one nests)
  pollSeq: 0,      // only the latest status request counts (one sent before a Start says "idle")
  mode: prefs.get("rs-mode", "sizes") === "search" ? "search" : "sizes",   // the panel's tab
  result: null,    // the job that finished at this node while the panel was open: {kind, applied, before}
  st: null,        // the last /api/resolve/status
};

const potOf = (ctx) => ctx.pot.oop + ctx.pot.ip + ctx.pot.dead;
const sizeLabel = (s) => (/^a$/i.test(s) ? "all-in" : /^[\d.]+$/.test(s) ? s + "%" : s);
const mine = (st) => !!st && st.node === R.id;

/* ------------------------------------------------------------------ the panel */

function field(cls, labelText, input) {
  const f = el("label", cls);
  if (labelText) f.appendChild(el("span", null, labelText));
  f.appendChild(input);
  return f;
}

function button(cls, text, onclick, id) {
  const b = el("button", cls, text);
  b.type = "button";
  if (id) b.id = id;
  b.onclick = onclick;
  return b;
}

function draw() {
  const ctx = R.ctx;
  const pop = $("rs-pop");
  pop.textContent = "";
  const raising = !!ctx.facing;
  const what = raising ? "raises" : "bets";

  const head = el("div", "rs-pop-head");
  head.append(el("span", `badge ${ctx.actor.toLowerCase()}`, ctx.actor),
              el("b", null, raising ? "Raise sizes" : "Bet sizes"),
              el("span", "muted", `${ctx.street} · pot ${fmt(potOf(ctx), 0)}`));
  const x = button("rs-x", "×", closeSizes);
  x.title = "Close (Esc)";
  x.setAttribute("aria-label", "Close");
  head.appendChild(x);
  pop.appendChild(head);

  // the two ways in: type the sizes, or let it find the best ones
  const tabs = el("div", "seg rs-tabs");
  tabs.id = "rs-tabs";
  for (const [mode, text] of [["sizes", "Choose sizes"], ["search", "Find the best"]]) {
    const b = button(R.mode === mode ? "active" : "", text, () => setMode(mode));
    b.dataset.mode = mode;
    tabs.appendChild(b);
  }
  pop.appendChild(tabs);

  // 1. the sizes
  const choose = el("div", "rs-body");
  choose.id = "rs-choose";
  const inp = el("input", "rs-sizes-in");
  inp.id = "rs-sizes";
  inp.spellcheck = false;
  inp.autocomplete = "off";
  inp.value = sizesHere();
  inp.placeholder = raising ? "e.g. 50, 100, a" : "e.g. 33, 75, a";
  inp.oninput = edited;
  inp.onkeydown = (e) => { if (e.key === "Enter") primary(); };
  choose.append(field("field", `${ctx.actor}'s ${what} here`, inp),
                el("div", "hint rs-hint", raising
                  ? "% of the pot after calling, comma-separated (2.5x for a multiple); a = all-in. Blank: only call or fold."
                  : "% of the pot, comma-separated; a = all-in. Blank: only check."));
  pop.appendChild(choose);

  // 2. or the best N of some candidates
  const srch = el("div", "rs-body");
  srch.id = "rs-find";
  const row = el("div", "rs-row rs-find-row");
  const n = el("select");
  n.id = "rs-n";
  for (const k of [1, 2, 3, 4]) {
    const o = el("option", null, String(k));
    if (k === Number(prefs.get("rs-n", 2))) o.selected = true;
    n.appendChild(o);
  }
  n.onchange = edited;
  const cand = el("input");
  cand.id = "rs-candidates";
  cand.spellcheck = false;
  cand.value = prefs.get("rs-candidates", "25, 33, 50, 75, 100, 150");
  cand.oninput = edited;
  cand.onkeydown = (e) => { if (e.key === "Enter") primary(); };
  row.append(el("span", "rs-word", "Keep the best"), n, el("span", "rs-word", "of"), cand);
  const ai = el("input");
  ai.type = "checkbox";
  ai.id = "rs-allin";
  ai.checked = prefs.get("rs-allin", true) !== false;
  ai.onchange = edited;
  const aiLabel = field("check rs-ai", null, ai);
  aiLabel.append(" and always all-in");
  aiLabel.title = "Every set also offers the all-in, on top of its N sizes";
  srch.append(row, aiLabel, el("div", "hint rs-hint",
    `Each set of ${what} is solved to the accuracy below and ranked by ${ctx.actor}'s EV here; the best is then shown from here.`));
  pop.appendChild(srch);

  // 3. what else the subtree uses: the tree's own sizes on later streets, the accuracy
  const more = el("details", "rs-more");
  more.appendChild(el("summary", null, "Accuracy and the other sizes"));
  const acc = el("input");
  acc.id = "rs-accuracy";
  acc.type = "number"; acc.step = "0.1"; acc.min = "0.05";
  acc.value = prefs.get("rs-accuracy", "0.5");
  acc.oninput = edited;
  const sfx = el("div", "suffix");
  sfx.append(acc, el("i", null, "% pot"));
  const t = el("table", "sizes rs-sizes");
  t.innerHTML = "<thead><tr><th></th><th></th><th>Bet</th><th>Raise</th><th>Donk</th><th title=\"Maximum bets + raises on the street\">Cap</th><th>All-in</th></tr></thead>";
  const tb = el("tbody");
  tb.id = "rs-rows";
  t.appendChild(tb);
  renderSizes(tb, STREETS.slice(STREETS.indexOf(ctx.street)), ctx.built || prefs.get("build", {}) || {});
  tb.addEventListener("input", edited);
  more.append(field("field rs-acc", "Accuracy", sfx),
              el("p", "hint", (ctx.built ? "The tree's own sizes, as it was built. " : "From the Tree form (this tree was loaded from a file). ")
                + `The sizes above replace ${ctx.actor}'s ${what} on this street.`),
              t);
  pop.appendChild(more);

  // 4. progress, the result, the search's table
  const state = el("div", "rs-state hidden");
  state.id = "rs-state";
  pop.appendChild(state);

  pop.appendChild(el("p", "hint rs-foot-note", "The opponent's range here stays as solved (an unsafe re-solve, like Pio's). "
    + "Nothing is saved: Restore original brings the solve back."));

  // 5. the buttons: secondary on the left, the step's primary action at the right
  const foot = el("div", "rs-actions");
  foot.id = "rs-actions";
  pop.appendChild(foot);
  sync();
}

/** Show the tab's fields and the step's state and buttons. */
function sync() {
  if (!R.ctx || !$("rs-pop") || !$("rs-actions")) return;
  const st = R.st;
  const busy = !!(st && st.busy);
  const phase = busy ? "busy" : R.result ? "result" : "choose";
  $("rs-pop").dataset.phase = phase;
  for (const b of $("rs-tabs").querySelectorAll("button")) {
    b.classList.toggle("active", b.dataset.mode === R.mode);
    b.disabled = busy;
  }
  $("rs-choose").classList.toggle("hidden", R.mode !== "sizes");
  $("rs-find").classList.toggle("hidden", R.mode !== "search");
  for (const i of $("rs-pop").querySelectorAll("#rs-choose input, #rs-find input, #rs-find select, .rs-more input"))
    i.disabled = busy;
  drawState(st, phase);
  drawActions(st, phase);
}

function setMode(mode) {
  if (R.mode === mode) return;
  R.mode = mode;
  prefs.set("rs-mode", mode);
  R.result = null;
  sync();
  const focus = $(mode === "sizes" ? "rs-sizes" : "rs-candidates");
  if (focus) focus.focus();
}

/** An input changed: its result no longer describes what is typed, so back to choosing. */
function edited() {
  if (R.result) { R.result = null; sync(); }
  validate();
}

function drawActions(st, phase) {
  const foot = $("rs-actions");
  foot.textContent = "";
  const left = el("div", "rs-actions-left"), right = el("div", "rs-actions-right");
  foot.append(left, right);
  const here = R.layers.some((l) => l.root === R.id);
  if (phase === "busy") {
    right.appendChild(button("btn danger", mine(st) ? "Stop" : `Stop the solve at ${st.node}`, stop, "rs-stop"));
    return;
  }
  if (here) {
    const inner = R.layers.findIndex((l) => l.root === R.id) > 0;
    const r = button("btn ghost", inner ? "Restore previous sizes" : "Restore original", () => restore(R.id), "rs-restore");
    r.title = inner ? "Show the sizes this re-solve was made inside again" : "Show the original solve again";
    left.appendChild(r);
  }
  if (phase === "result") {
    right.append(button("btn", R.mode === "search" ? "Search again" : "Other sizes", again, "rs-again"),
                 button("btn primary", "Done", closeSizes, "rs-done"));
    setTimeout(() => { const d = $("rs-done"); if (d && !$("rs-pop").classList.contains("hidden")) d.focus(); });
    return;
  }
  right.appendChild(button("btn ghost", "Close", closeSizes, "rs-close"));
  if (R.mode === "sizes") right.appendChild(button("btn primary", "Solve", solve, "rs-solve"));
  else right.appendChild(button("btn primary", "Find best", search, "rs-search"));
}

/** "Other sizes" / "Search again": back to choosing, with what was solved still typed in. */
function again() {
  R.result = null;
  sync();
  const focus = $(R.mode === "sizes" ? "rs-sizes" : "rs-candidates");
  if (focus) { focus.focus(); focus.select(); }
}

function primary() {
  if (R.result) closeSizes();
  else if (R.mode === "sizes") solve();
  else search();
}

function validate() {
  if (!R.ctx || !$("rs-sizes")) return false;
  const re = R.ctx.facing ? RAISE_RE : SIZE_RE;
  const bad = (v, rx) => sizeParts(v).some((x) => !rx.test(x) || !inBounds(x));   // blank sizes: no bets (or raises) here
  const sOk = !bad($("rs-sizes").value, re);
  const cOk = !bad($("rs-candidates").value, re) && sizeParts($("rs-candidates").value).length >= 2;
  const acc = $("rs-accuracy");
  const aOk = acc.value.trim() !== "" && Number(acc.value) > 0;
  $("rs-sizes").classList.toggle("invalid", !sOk);
  $("rs-candidates").classList.toggle("invalid", !cOk);
  acc.classList.toggle("invalid", !aOk);
  const rowsOk = validateSizes($("rs-rows"));
  if (!aOk || !rowsOk) $("rs-pop").querySelector(".rs-more").open = true;
  return { sizes: sOk && aOk && rowsOk, search: cOk && aOk && rowsOk };
}

function body() {
  const base = R.ctx.built || prefs.get("build", {}) || {};
  prefs.set("rs-accuracy", $("rs-accuracy").value);
  return Object.assign(readSizes($("rs-rows")), {
    id: R.id,
    accuracy: (Number($("rs-accuracy").value) / 100) * potOf(R.ctx),
    allin_threshold: base.allin_threshold ?? 67,
    big_blind: base.big_blind ?? 100,
    cap_allin: base.cap_allin !== false,
    add_allin_limit: base.add_allin_limit ?? 300,
    apply: true,
  });
}

/* ------------------------------------------------------------------ jobs */

async function start(kind, extra) {
  const b = Object.assign(body(), extra);
  // the re-solves this one is not inside (the one at this node, and any elsewhere) go
  const gone = R.layers.find((l) => !R.id.startsWith(l.root + ":"));
  const before = nodeEv(R.ctx.actor);   // what this node shows now, for the result's "was"
  try {
    await post(kind === "search" ? "/api/resolve/search" : "/api/resolve/start", b);
  } catch (e) { fail(e); return; }
  R.job = { kind, node: R.id, before };
  R.result = null;
  // until the new one is ready, the tree around it shows
  if (gone) { R.layers = R.layers.slice(0, R.layers.indexOf(gone)); R.shown = R.layers.at(-1) || null; variantChanged(gone.root); }
  watch();
}

function solve() {
  const ok = validate();
  if (!ok.sizes) { toast("Fix the highlighted sizes", "err"); return; }
  start("resolve", { sizes: sizeParts($("rs-sizes").value).join(",") });
}

function search() {
  const ok = validate();
  if (!ok.search) { toast("Give at least two valid candidate sizes", "err"); return; }
  prefs.set("rs-candidates", $("rs-candidates").value);
  prefs.set("rs-n", Number($("rs-n").value));
  prefs.set("rs-allin", $("rs-allin").checked);
  start("search", {
    street: R.ctx.street,
    candidates: sizeParts($("rs-candidates").value).join(","),
    n: Number($("rs-n").value),
    allin: $("rs-allin").checked,
  });
}

async function stop() {
  try { await post("/api/resolve/stop"); } catch (e) { fail(e); }
  poll();
}

function watch() {
  clearTimeout(R.timer);
  poll();
}

async function poll() {
  clearTimeout(R.timer);
  const seq = ++R.pollSeq;
  let st;
  try { st = await get("/api/resolve/status"); } catch (e) { return; }
  if (seq !== R.pollSeq) return;
  // a job running from before a reload (or another tab): show its result when it ends, too
  if (st.busy && !R.job) R.job = { kind: st.kind, node: st.node, before: null, auto: st.node === A.node };
  const before = R.shown;
  if (!st.busy) { R.shown = st.applied || null; R.layers = st.layers || (st.applied ? [st.applied] : []); }   // before drawing: the table marks the row shown
  R.st = st;
  drawBusy(st);
  if (st.busy) { sync(); R.timer = setTimeout(poll, 600); return; }
  // finished
  const job = R.job;
  R.job = null;
  const open = !$("rs-pop").classList.contains("hidden");
  const here = job && st.applied && open && R.id === job.node && st.applied.root === R.id;
  if (here && job.kind === "search") {
    // the best of N is what was asked for: the panel closes on it, and the toast says what it is
    closeSizes();
  } else if (here) {
    // the panel's result step: what is shown now, and Done (the footer's right) to look at it
    R.result = { kind: job.kind, applied: st.applied, before: job.before };
  }
  sync();
  if (!job) return;
  if (st.error) { toast(st.error, "err"); return; }
  if (st.applied) {
    variantChanged(st.applied.root);
    if (!R.result && !job.auto) {
      const what = job.kind === "search" ? `the best sizes found, ${variantText(st.applied)},` : variantText(st.applied);
      toast(`Now showing ${what} from ${st.applied.root}. ${(st.layers || []).length > 1 ? "Restore previous sizes" : "Restore original"} any time.`);
    }
  } else if (before) {
    variantChanged(before.root);
  }
}

/** The node head's "Solving…" tag, shown while a job runs (panel open or not). */
function drawBusy(st) {
  const tag = $("rs-busy");
  if (!tag) return;
  tag.classList.toggle("hidden", !st.busy);
  if (!st.busy) return;
  tag.textContent = progressText(st);
  tag.title = `Re-solving at ${st.node}` + (st.kind === "search" ? ` (${st.method === "brute" ? "every set" : "greedy"})` : "");
}

function progressText(st) {
  const ctx = st.context;
  const pot = ctx ? ctx.pot.oop + ctx.pot.ip + ctx.pot.dead : 0;
  if (st.kind === "search") return `Finding sizes ${st.done}/${st.total || "…"}`;
  const ex = (st.solve && st.solve.progress || []).find((l) => l.startsWith("Exploitable"));
  const exv = ex ? Number(ex.split(":")[1]) : null;
  return exv != null && pot ? `Solving sizes · ${fmt((exv / pot) * 100, 2)}%` : "Solving sizes…";
}

/** The panel's state: progress while a job runs, what is shown after one, the search's table. */
function drawState(st, phase) {
  const box = $("rs-state");
  if (!box || !R.ctx) return;
  box.textContent = "";
  const pot = potOf(R.ctx);
  if (phase === "busy") {
    const line = el("div", "rs-status", mine(st) ? progressText(st)
      : `Solving sizes at ${st.node}: stop it to start one here.`);
    const bar = el("div", "rs-bar" + (st.kind === "search" && st.total ? "" : " indet"));
    const fill = el("span");
    if (st.kind === "search" && st.total) fill.style.width = Math.round((100 * st.done) / st.total) + "%";
    bar.appendChild(fill);
    box.append(line, bar);
  }
  if (phase === "result") {
    const a = R.result.applied;
    const done = el("div", "rs-done");
    done.append(el("span", "rs-check", "✓"),
                el("span", null, R.result.kind === "search" ? "Best found, and shown from here: " : "Shown from here: "));
    const chips = el("span", "rs-chips");
    for (const s of a.sizes.length ? a.sizes.map(sizeLabel) : [a.label]) chips.appendChild(el("span", "chip", s));
    done.appendChild(chips);
    box.appendChild(done);
    const ev = a.ev && a.ev[R.ctx.actor];
    if (Number.isFinite(ev)) {
      const before = R.result.before;
      let text = `${R.ctx.actor} EV ${fmtEvPct(ev, pot)} of the pot`;
      if (Number.isFinite(before)) text += ` · was ${fmtEvPct(before, pot)} (${ptsDelta(ev - before, pot)})`;
      if (a.accuracy > 0) text += ` · solved to ${fmt((100 * a.accuracy) / pot, 2)}% of the pot`;
      box.appendChild(el("div", "rs-status", text));
    }
  }
  if (mine(st) && !st.busy && st.error) box.appendChild(el("div", "rs-status rerr", st.error));
  if (R.mode === "search" && mine(st) && st.kind === "search" && st.rows && st.rows.length) box.appendChild(searchTable(st, pot));
  box.classList.toggle("hidden", !box.childNodes.length);
}

function searchTable(st, pot) {
  // greedy's warm-up rows have fewer sizes than N: once it is done, only the N-size ones compete
  const rows = [...st.rows].filter((r) => !st.best || r.sizes.length === st.best.sizes.length)
    .sort((a, b) => b.ev - a.ev);
  const top = rows.length ? rows[0].ev : 0;
  const extra = st.allin ? ["a"] : [];
  const at = R.layers.find((l) => l.root === R.id);
  const shown = at ? JSON.stringify(at.sizes) : null;
  const t = el("table", "rs-table");
  t.innerHTML = `<tr><th>Sizes</th><th>${R.ctx.actor} EV</th><th>vs best</th><th></th></tr>`;
  for (const r of rows) {
    const sizes = r.sizes.concat(extra);
    const tr = el("tr");
    const c = el("td");
    for (const s of sizes) c.appendChild(el("span", "chip", sizeLabel(s)));
    const btd = el("td");
    if (!st.busy) {
      if (shown && JSON.stringify(sizes) === shown) btd.appendChild(el("span", "rs-shown", "Shown"));
      else {
        const b = button("btn small", "Show", () => start("resolve", { sizes: sizes.join(",") }));
        b.title = "Solve with these sizes to the full accuracy and show them";
        btd.appendChild(b);
      }
    }
    tr.append(c, el("td", "num", fmtEvPct(r.ev, pot)),
              el("td", "num delta", r === rows[0] ? "best" : ptsBehind(r.ev - top, pot)), btd);
    t.appendChild(tr);
  }
  return t;
}

/** How far a row is behind the best, in points of the pot: "−0.8 pts", "−0.04 pts" (never "−0.0"). */
function ptsBehind(d, pot) {
  const x = Math.abs((100 * d) / pot);
  return x < 0.005 ? "same" : `−${fmt(x, x < 0.1 ? 2 : 1)} pts`;
}

/** A change in points of the pot, signed: "+0.4 pts", "−0.04 pts", "the same". */
function ptsDelta(d, pot) {
  const x = (100 * d) / pot;
  if (Math.abs(x) < 0.005) return "the same";
  return `${x > 0 ? "+" : "−"}${fmt(Math.abs(x), Math.abs(x) < 0.1 ? 2 : 1)} pts`;
}

/* ------------------------------------------------------------------ public */

export async function openSizes(nodeId) {
  const pop = $("rs-pop");
  if (!pop.classList.contains("hidden") && R.id === nodeId) { closeSizes(); return; }
  let ctx;
  try { ctx = await get("/api/resolve/context?id=" + encodeURIComponent(nodeId)); } catch (e) { fail(e); return; }
  if (study.id !== nodeId) return;   // moved on meanwhile
  R.id = nodeId;
  R.ctx = ctx;
  R.result = null;
  draw();
  pop.classList.remove("hidden");
  $("btn-resolve").classList.add("active");
  const inp = $(R.mode === "sizes" ? "rs-sizes" : "rs-candidates");
  inp.focus();
  inp.select();
  poll();
}

export function closeSizes() {
  $("rs-pop").classList.add("hidden");
  $("btn-resolve").classList.remove("active");
  R.id = null;
  R.result = null;
}

/** Stop showing the re-solve at root (and any inside it): the one around it, or the original, shows. */
async function restore(root) {
  let r;
  try { r = await post("/api/resolve/restore", { root }); } catch (e) { fail(e); return; }
  A.declined.add(root);   // the best sizes found by themselves are not looked for again here
  R.shown = r.applied || null;
  R.layers = R.layers.filter((l) => !(l.root === root || l.root.startsWith(root + ":")));
  closeSizes();
  if (r.restored) variantChanged(r.restored);
  toast(r.applied ? `Back to ${variantText(r.applied)} from ${r.applied.root}.` : "Original solve restored.");
}

/* ------------------------------------------------------------------ Auto trees: the best sizes by themselves */
// In a tree built as an Auto tree (with Settings' Auto trees on) a turn or river decision finds its own
// sizes: Find best runs there as soon as it is shown, for the player to act (bets, or raises facing a
// bet), keeping the best N (the node head's "Best sizes", 1 by default) and the all-in, and shows them in
// place. Below it the next decision does the same inside that re-solve (viewer/resolve.py layers), so a
// line down the turn and river is played with the best sizes at every decision. The flop keeps the
// Auto tree's. Custom sizes chosen with Sizes at a node are left alone, as is a node restored by hand.

const A = {
  node: null,            // the decision this page started a search at by itself
  declined: new Set(),   // nodes whose found sizes were restored by hand: not looked for again
  timer: null,
  gen: 0,
};

export function autoBestN() {
  const n = Number(prefs.get("auto-best-n", 1));
  return AUTO_BEST.counts.includes(n) ? n : 1;
}

function syncBestSeg(show) {
  const seg = $("auto-best");
  if (!seg) return;
  seg.classList.toggle("hidden", !show);
  for (const b of seg.querySelectorAll("button")) {
    const on = Number(b.dataset.n) === autoBestN();
    b.classList.toggle("active", on);
    b.setAttribute("aria-pressed", String(on));
  }
}

/** The sizing fields of the tree as built (the later streets of the search's subgames). */
function builtSizing(ctx) {
  const base = ctx.built || prefs.get("build", {}) || {};
  const out = {};
  for (const [k, v] of Object.entries(base)) if (/^(flop|turn|river)_/.test(k)) out[k] = v;
  return Object.assign(out, {
    allin_threshold: base.allin_threshold ?? 67, big_blind: base.big_blind ?? 100,
    cap_allin: base.cap_allin !== false, add_allin_limit: base.add_allin_limit ?? 300,
  });
}

const later = (nodeId, gen) => { clearTimeout(A.timer); A.timer = setTimeout(() => { if (gen === A.gen) autoBest(nodeId); }, 1500); };

/** Find the best sizes at the decision shown, if it is one an Auto tree looks for them at. */
async function autoBest(nodeId) {
  clearTimeout(A.timer);
  const gen = ++A.gen;
  const live = () => gen === A.gen && study.id === nodeId;
  if (!autoTrees() || !nodeId) { syncBestSeg(false); return; }
  let ctx;
  try { ctx = await get("/api/resolve/context?id=" + q(nodeId)); } catch (e) { if (live()) syncBestSeg(false); return; }   // no decision here
  if (!live()) return;
  // in a tree built as an Auto tree, a decision with a bet or raise to size: facing an all-in there is none
  const eligible = !!autoMatch(ctx.built) && AUTO_BEST.streets.includes(ctx.street) && !!sizesHere();
  syncBestSeg(eligible);
  if (!eligible || A.declined.has(nodeId)) return;
  const n = autoBestN();
  let st, pg;
  try { [st, pg] = await Promise.all([get("/api/resolve/status"), get("/api/progress")]); } catch (e) { return; }
  if (!live()) return;
  if (pg.solving) { later(nodeId, gen); return; }   // the main solve first: its ranges are still moving
  const here = (st.layers || []).find((l) => l.root === nodeId);
  if (here && (here.label === autoBestLabel(n) || !/^best \d/.test(here.label || ""))) return;   // found, or chosen by hand
  if (st.busy) {
    if (st.node === nodeId) return;
    const mineAuto = st.node === A.node;
    // a search above this node ends by showing its node again (the tree below it changes): let it
    if (mineAuto && nodeId.startsWith(st.node + ":")) return;
    if (!mineAuto) { later(nodeId, gen); return; }   // the Sizes panel's own job: after it
    try { await post("/api/resolve/stop"); } catch (e) { return; }
    for (;;) {
      try { st = await get("/api/resolve/status"); } catch (e) { return; }
      if (!st.busy) break;
      await new Promise((r) => setTimeout(r, 200));
    }
    if (!live()) return;
  }
  const pot = ctx.pot.oop + ctx.pot.ip + ctx.pot.dead;
  const b = Object.assign(builtSizing(ctx), {
    id: nodeId, apply: true, street: ctx.street, n, allin: true,
    candidates: (ctx.facing ? AUTO_BEST.raises : AUTO_BEST.bets).join(","),
    accuracy: (Number(prefs.get("rs-accuracy", "0.5")) / 100) * pot,
  });
  try { await post("/api/resolve/search", b); } catch (e) { if (live()) toast(e.message || String(e), "err"); return; }
  A.node = nodeId;
  R.job = { kind: "search", node: nodeId, before: null, auto: true };
  watch();
}

export function initResolve() {
  const seg = $("auto-best");
  for (const b of seg.querySelectorAll("button")) {
    b.onclick = () => {
      prefs.set("auto-best-n", Number(b.dataset.n));
      A.declined.delete(study.id);
      autoBest(study.id);
    };
  }
  $("btn-restore").onclick = () => { if (study.variant) restore(study.variant.root); };
  document.addEventListener("keydown", (e) => {
    if (e.key === "Escape" && !$("rs-pop").classList.contains("hidden")) { e.stopPropagation(); closeSizes(); }
  }, true);
  // the panel belongs to one node: moving away closes it
  document.addEventListener("study-node", (e) => {
    if (R.id && e.detail !== R.id) closeSizes();
    autoBest(e.detail);
  });
  // a job may be running, or a re-solve applied, from before a reload
  poll();
}
