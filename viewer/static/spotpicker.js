// The Tree tab's Preflop range source (#643): a library range set (by game, stack depth and name) walked
// seat by seat to a heads-up flop, whose ranges, pot and stack then fill the Build form. A row of
// decision cards (each seat's actions with their frequencies, the one taken marked; the seats still to
// act after the active card) sits at the top of the Ranges card; while the line is open the deciding
// seat's hands show as a 13x13 strategy grid where the range editors are. The walking is preflop_spots.js.

import { el, H } from "./cards.js";
import { get, prefs, fail } from "./api.js";
import { actionColor } from "./drill_controls.js";
import { act, autoFold, decision, foldTo, choices, outcome, actionLabel, replay, mix, sizeOf } from "./preflop_spots.js";

const $ = (id) => document.getElementById(id);
const bb = (x) => `${Math.round(x * 100) / 100}`;
const pct = (x) => `${(100 * x).toFixed(x > 0 && x < 0.1 ? 1 : 0)}%`;
const sum = (w) => w.reduce((x, y) => x + y, 0);

let sets = [];          // library entries
let set = null;         // the open range set
let h = null;           // the hand walked so far
let active = false;     // the ranges are the line's (else, edited by hand or a saved spot's, it shows greyed)
let hooks = { apply() {}, layout() {}, source() {} };

function color(hand, action) {
  if (action === "F") return actionColor({ kind: "fold" });
  if (action === "X" || action === "C") return actionColor({ kind: "call" });
  return actionColor({ kind: "bet", fraction: Math.min(sizeOf(hand, action), 6) });
}

// Library names are <game>/<stack depth>/<name>: "Heads-up/100bb/500NL Rake", "6-max/100bb/...".
const GAMES = ["6-max", "Heads-up", "9-max"];  // in this order; the first is the default
function parts(name) {
  const p = name.split("/");
  return p.length >= 3 ? { game: p[0], depth: p[1], label: p.slice(2).join("/") } : { game: "Other", depth: "", label: name };
}
const depthValue = (d) => parseFloat(d) || 0;
const gameOrder = (g) => (GAMES.includes(g) ? GAMES.indexOf(g) : GAMES.length);

function segment(id, values, current, choose) {
  const seg = $(id);
  seg.textContent = "";
  for (const v of values) {
    const b = el("button", v === current ? "active" : "", v);
    b.type = "button";
    b.setAttribute("aria-pressed", String(v === current));
    b.onclick = () => choose(v);
    seg.appendChild(b);
  }
  seg.classList.toggle("hidden", !values.length);
}

/** The game, depth and set selectors for the open set (or the given game / depth); the set to open
 *  when that choice is another set's, else null. */
function renderPickers(game, depth) {
  const all = sets.map((e) => ({ ...parts(e.name), name: e.name }));
  const games = [...new Set(all.map((e) => e.game))].sort((a, b) => gameOrder(a) - gameOrder(b) || a.localeCompare(b));
  const cur = set ? parts(set.name) : {};
  game = game || cur.game || games[0];
  const depths = [...new Set(all.filter((e) => e.game === game).map((e) => e.depth))].sort((a, b) => depthValue(a) - depthValue(b));
  depth = depths.includes(depth) ? depth : depths.includes(cur.depth) && cur.game === game ? cur.depth : depths[0];
  const here = all.filter((e) => e.game === game && e.depth === depth);
  segment("pf-game", games, game, (g) => { const r = renderPickers(g); if (r) openSet(r); });
  const depthPick = $("pf-depth");
  depthPick.textContent = "";
  for (const d of depths) depthPick.appendChild(Object.assign(el("option", null, d), { value: d }));
  depthPick.value = depth;
  depthPick.classList.toggle("hidden", !depths.length);
  depthPick.onchange = () => { const r = renderPickers(game, depthPick.value); if (r) openSet(r); };
  const pick = $("pf-set");
  pick.textContent = "";
  for (const e of here) pick.appendChild(Object.assign(el("option", null, e.label), { value: e.name }));
  pick.classList.toggle("hidden", here.length < 2);
  $("pf-set-name").textContent = here.length === 1 ? here[0].label : "";
  const keep = set && here.some((e) => e.name === set.name) ? set.name : (here[0] && here[0].name);
  if (keep) pick.value = keep;
  return keep && (!set || keep !== set.name) ? keep : null;
}

function build(panel, body) {
  panel.textContent = body.textContent = "";
  const head = el("div", "pf-head");
  const game = el("div", "seg small");
  game.id = "pf-game";
  game.setAttribute("aria-label", "Game");
  const depth = el("select");
  depth.id = "pf-depth";
  depth.setAttribute("aria-label", "Stack depth");
  const pick = el("select");
  pick.id = "pf-set";
  pick.setAttribute("aria-label", "Range set");
  pick.onchange = () => openSet(pick.value);
  const name = el("span", "muted pf-set-name");
  name.id = "pf-set-name";
  const ante = el("span", "muted pf-set-name");
  ante.id = "pf-ante";
  const status = el("div", "pf-result");
  status.id = "pf-result";
  head.append(game, depth, pick, name, ante, status);
  const cards = el("div", "pf-cards");
  cards.id = "pf-cards";
  const back = el("button", "path-back", "‹");
  back.type = "button";
  back.id = "pf-back";
  back.disabled = true;
  back.setAttribute("aria-label", "Back");
  const history = el("div", "pf-history");
  history.append(back, cards);
  panel.append(head, history);
  const grid = el("div", "pf-grid");
  grid.id = "pf-grid";
  const side = el("div", "pf-side");
  side.id = "pf-side";
  body.append(grid, side);
}

/** The hand after a pick (or the open set's line): a pick puts the line back in charge of the ranges. */
function show(next, pick = true) {
  h = next;
  if (pick) active = true;
  hooks.source(active ? "preflop" : "custom");
  if (h) prefs.set("preflop-spot", { set: set.name, line: h.steps.map((s) => `${s.seat} ${s.action}`), active });
  render();
  if (!active) return;
  const o = h ? outcome(h) : { kind: "none" };
  hooks.layout(o.kind === "flop" ? "ranges" : "grid");
  if (o.kind === "flop") hooks.apply(o, set);
}

/* ------------------------------------------------------------------ decision cards */

function card(seat, behind, cls, reopen) {
  const c = el("div", `pf-card ${cls}`);
  const head = el(reopen ? "button" : "div", "pf-card-head");
  if (reopen) {
    head.type = "button";
    c.onclick = (e) => { if (!e.target.closest(".pf-act")) reopen(); };
  }
  head.append(el("b", null, seat), el("span", "muted", `${bb(behind)} bb`));
  c.appendChild(head);
  return c;
}

/** One decision's actions as rows, the biggest raise first; `taken` marks one. */
function actionRows(before, list, taken, pick) {
  const rows = el("div", "pf-card-acts");
  for (const c of [...list].reverse()) {
    const row = el("button", `pf-act${c.action === taken ? " taken" : ""}`);
    row.type = "button";
    row.style.setProperty("--c", color(before, c.action));
    row.append(el("span", null, actionLabel(before, c.action)), el("span", "pf-share", pct(c.share)));
    row.onclick = () => pick(c.action);
    rows.appendChild(row);
  }
  return rows;
}

function renderCards() {
  const cards = $("pf-cards");
  cards.textContent = "";
  h.steps.forEach((st) => {
    const before = st.before;
    const behind = h.set.stack - before.contrib[st.seat];
    if (!st.node) {  // a seat with no decision in the set: folds by itself
      const c = card(st.seat, behind, "past auto");
      c.appendChild(el("div", "pf-card-note muted", "Folds"));
      cards.appendChild(c);
      return;
    }
    const reopen = () => {
      show(before);
      cards.querySelector(".active .pf-act").focus({ preventScroll: true });
    };
    const c = card(st.seat, behind, `past${st.action === "F" ? " folded" : ""}`, reopen);
    c.appendChild(actionRows(before, choices(before), st.action, (a) => {
      if (a === st.action) reopen();
      else show(autoFold(act(before, a)));
    }));
    cards.appendChild(c);
  });
  if (h.toAct) {
    const c = card(h.toAct, h.set.stack - h.contrib[h.toAct], "active");
    c.appendChild(actionRows(h, choices(h), null, (a) => show(autoFold(act(h, a)))));
    cards.appendChild(c);
    // the seats still to act this round, in order: a click folds everyone before it
    const seats = h.set.seats, n = seats.length, from = seats.indexOf(h.toAct);
    for (let k = 1; k < n; k++) {
      const s = seats[(from + k) % n];
      if (h.folded.has(s) || h.contrib[s] >= h.set.stack) continue;
      const ahead = foldTo(h, s);
      if (!ahead) break;
      if (!decision(ahead)) continue;
      const u = card(s, h.set.stack - h.contrib[s], "upcoming");
      u.title = `Fold to ${s}`;
      u.tabIndex = 0;
      u.setAttribute("role", "button");
      u.onclick = () => show(ahead);
      u.onkeydown = (e) => { if (e.key === "Enter" || e.key === " ") { e.preventDefault(); show(ahead); } };
      cards.appendChild(u);
    }
  } else {
    const o = outcome(h);
    const c = el("div", `pf-card end ${o.kind === "flop" ? "flop" : ""}`);
    c.append(el("b", null, o.kind === "flop" ? "Flop" : o.kind === "multiway" ? "Multiway" : o.kind === "allin" ? "All-in" : "Hand over"),
      el("span", "muted", o.kind === "flop" ? `${bb(o.potBb)} bb pot` : ""));
    cards.appendChild(c);
  }
  const start = el("button", "btn ghost small pf-reset", "Start over");
  const last = h.steps.findLast((st) => st.node);
  const back = $("pf-back");
  back.disabled = start.disabled = !last;
  back.onclick = () => show(last.before);
  start.onclick = () => show(replay(set, []));
  cards.appendChild(start);
  requestAnimationFrame(() => {
    const current = cards.querySelector(".active, .end");
    if (!current) return;
    const left = current.offsetLeft - 2, right = current.offsetLeft + current.offsetWidth + 2;
    if (left < cards.scrollLeft) cards.scrollLeft = left;
    else if (right > cards.scrollLeft + cards.clientWidth) cards.scrollLeft = right - cards.clientWidth;
  });
}

/* ------------------------------------------------------------------ the strategy grid */

/** Per hand class: [{color, part}] with parts adding up to the class's share in the range (0..1). */
function classParts(layers) {
  return H.classes.map((cls) => {
    const idx = H.byClass[cls] || [];
    return layers.map((l) => ({ color: l.color, part: idx.reduce((x, i) => x + l.w[i], 0) / (idx.length || 1) }));
  });
}

function renderGrid(layers, detail) {
  const grid = $("pf-grid");
  grid.textContent = "";
  const parts = classParts(layers);
  H.classes.forEach((cls, k) => {
    const p = parts[k];
    const total = p.reduce((x, y) => x + y.part, 0);
    const cell = el("div", "pf-cell");
    if (total > 0.001) {
      const fill = el("div", "pf-fill");
      let at = 0;
      const stops = [];
      for (const { color, part } of p) {
        if (part <= 0) continue;
        const to = at + (100 * part) / total;
        stops.push({ color, at, to });
        at = to;
      }
      fill.style.height = `${Math.min(100, 100 * total)}%`;
      fill.style.background = stops.length === 1 ? stops[0].color
        : `linear-gradient(to right, ${stops.map((s) => `${s.color} ${s.at}% ${s.to}%`).join(", ")})`;
      cell.appendChild(fill);
      if (total >= 0.6) cell.classList.add("in");  // the label sits on the fill
    } else cell.classList.add("empty");
    cell.appendChild(el("span", null, cls));
    cell.onmouseenter = () => detail(cls, p, total);
    grid.appendChild(cell);
  });
}

function renderSide() {
  const side = $("pf-side");
  side.textContent = "";
  $("pf-grid").textContent = "";
  if (!h.toAct) return;
  const m = mix(h);
  const all = m.reduce((x, c) => x + sum(c.w), 0);
  side.appendChild(el("div", "pf-side-title", `${h.toAct} · ${Math.round(all)} combos`));
  const legend = el("div", "pf-legend");
  for (const c of [...m].reverse()) {
    const row = el("div", "pf-legend-row");
    row.style.setProperty("--c", color(h, c.action));
    row.append(el("i"), el("span", null, actionLabel(h, c.action)), el("span", "pf-share", pct(c.share)),
      el("span", "muted", `${Math.round(sum(c.w))}`));
    legend.appendChild(row);
  }
  const info = el("div", "pf-detail muted");
  side.append(legend, info);
  const layers = [...m].reverse().map((c) => ({ color: color(h, c.action), w: c.w, label: actionLabel(h, c.action) }));
  renderGrid(layers, (cls, parts, total) => {
    info.textContent = "";
    const top = el("div");
    top.append(el("b", null, cls), total <= 0.001 ? " · not in the range" : ` · ${pct(total)} in the range`);
    info.appendChild(top);
    if (total <= 0.001) return;
    parts.forEach((p, i) => { if (p.part > 0) info.appendChild(el("div", null, `${layers[i].label}: ${pct(p.part / total)}`)); });
  });
}

function renderStatus() {
  const o = outcome(h);
  const result = $("pf-result");
  result.textContent = "";
  $("pf-panel").classList.toggle("detached", !active);
  if (!active) {
    result.append(el("span", "muted", "Ranges set by hand: pick an action to use the line"));
    return;
  }
  if (o.kind === "flop")
    result.append(el("b", null, o.label), el("span", "muted", ` · pot ${bb(o.potBb)} bb · ${bb(o.stackBb)} bb behind`));
  else if (o.kind === "multiway") result.append(el("span", "muted", `${o.seats.join(", ")} see the flop: pick a line that ends heads-up`));
  else if (o.kind === "allin") result.append(el("span", "muted", "All-in before the flop: pick a line with a flop to play"));
  else if (o.kind === "folded") result.append(el("span", "muted", `Everyone folds to ${o.winner}`));
  else result.append(el("span", "muted", `${h.toAct} to act`));
}

function render() {
  if (!h) {
    $("pf-back").disabled = true;
    $("pf-cards").textContent = $("pf-grid").textContent = $("pf-side").textContent = $("pf-result").textContent = "";
    return;
  }
  renderCards();
  renderSide();
  renderStatus();
}

async function openSet(name, line = [], pick = true) {
  set = null;
  try {
    if (name) set = (await get(`/api/library/get?kind=preflop&name=${encodeURIComponent(name)}`)).content;
  } catch (e) { fail(e); }
  if (set) set.name = name;
  $("pf-ante").textContent = !set ? "" : set.ante ? `Ante ${bb(set.ante)} bb` : "No ante";
  renderPickers();
  show(set ? replay(set, line) : null, pick);  // the line last walked, as far as it still goes
}

/** Put the picker in panel (above the range editors) and body (beside them, for the strategy grid).
 *  apply(spot, set) gets each heads-up flop the line reaches while the source is Preset; layout("grid" |
 *  "ranges") says which of the grid and the editors to show. Resolves to whether there are range sets. */
export async function mountSpotPicker(panel, body, apply, layout, source = () => {}) {
  hooks = { apply, layout, source };
  build(panel, body);
  try { sets = (await get("/api/library/list?kind=preflop")).entries; } catch (e) { sets = []; fail(e); }
  const last = prefs.get("preflop-spot", null);
  const known = (n) => sets.some((s) => s.name === n);
  const first = [...sets].sort((a, b) => gameOrder(parts(a.name).game) - gameOrder(parts(b.name).game))[0];
  const name = last && known(last.set) ? last.set : first && first.name;
  active = !last || last.active !== false;
  await openSet(name, name && last && last.set === name ? last.line || [] : [], active);
  if (!name) renderPickers();
  panel.classList.toggle("hidden", !sets.length);
  if (!active || !sets.length) hooks.layout("ranges");
  if (!sets.length) hooks.source(null);
  return sets.length > 0;
}

/** The ranges are no longer the line's (Custom, changed by hand, or a saved spot's): the editors show and
 *  the line greys out, nothing else moving, until an action is picked or Preset chosen. */
export function detachLine() {
  if (!active) return;
  active = false;
  hooks.layout("ranges");
  if (h) show(h, false);
  else hooks.source("custom");
}

/** The line's ranges again (Preset chosen). */
export function attachLine() {
  if (h) show(h, true);
}

export const _test = { classParts };
