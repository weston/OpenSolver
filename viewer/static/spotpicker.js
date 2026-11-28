// The Tree tab's preflop spot picker (#643): a library range set's preflop actions to a heads-up flop
// whose ranges, pot and stack go into the Build form. A row of decision cards (each seat's actions with
// their frequencies, the one taken marked; seats still to act further on), the deciding seat's hands as a
// 13x13 strategy grid, and the spot the line ends in. The walking is preflop_spots.js.

import { el, H } from "./cards.js";
import { get, prefs, fail } from "./api.js";
import { parseRange } from "./ranges.js";
import { actionColor } from "./drill_controls.js";
import { act, foldTo, choices, decision, outcome, actionLabel, replay, mix, sizeOf } from "./preflop_spots.js";

const $ = (id) => document.getElementById(id);
const bb = (x) => `${Math.round(x * 100) / 100}`;
const pct = (x) => `${(100 * x).toFixed(x > 0 && x < 0.1 ? 1 : 0)}%`;
const sum = (w) => w.reduce((x, y) => x + y, 0);

let sets = [];          // library entries
let set = null;         // the open range set
let h = null;           // the hand walked so far
let view = null;        // the final ranges' tab: "oop" | "ip"
let onApply = () => {};

function color(hand, action) {
  if (action === "F") return actionColor({ kind: "fold" });
  if (action === "X" || action === "C") return actionColor({ kind: "call" });
  return actionColor({ kind: "bet", fraction: Math.min(sizeOf(hand, action), 6) });
}

function dialog() {
  let d = $("pf-dialog");
  if (d) return d;
  d = el("dialog", "dialog wide pf-dialog");
  d.id = "pf-dialog";
  d.setAttribute("aria-labelledby", "pf-title");
  const head = el("div", "pf-head");
  const title = el("h2", null, "Preflop spot");
  title.id = "pf-title";
  const pick = el("select");
  pick.id = "pf-set";
  pick.setAttribute("aria-label", "Range set");
  pick.onchange = () => openSet(pick.value);
  const close = el("button", "btn ghost small", "✕");
  close.setAttribute("aria-label", "Close");
  close.onclick = () => d.close();
  head.append(title, pick, close);
  const cards = el("div", "pf-cards");
  cards.id = "pf-cards";
  const body = el("div", "pf-body");
  const grid = el("div", "pf-grid");
  grid.id = "pf-grid";
  const side = el("div", "pf-side");
  side.id = "pf-side";
  body.append(grid, side);
  const foot = el("div", "pf-foot");
  const result = el("div", "pf-result");
  result.id = "pf-result";
  const use = el("button", "btn primary", "Use this spot");
  use.id = "pf-use";
  foot.append(result, use);
  d.append(head, cards, body, foot);
  document.body.appendChild(d);
  return d;
}

function show(next) {
  h = next;
  view = null;
  if (h) prefs.set("preflop-spot", { set: set.name, line: h.steps.map((s) => `${s.seat} ${s.action}`) });
  render();
}

/* ------------------------------------------------------------------ decision cards */

function card(seat, behind, cls) {
  const c = el("div", `pf-card ${cls}`);
  const head = el("div", "pf-card-head");
  head.append(el("b", null, seat), el("span", "muted", `${bb(behind)} bb`));
  c.appendChild(head);
  return c;
}

/** One decision's actions as rows; `taken` marks one, `pick` makes them buttons. */
function actionRows(before, list, taken, pick) {
  const rows = el("div", "pf-card-acts");
  for (const c of [...list].reverse()) {  // the biggest raise first, the fold last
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
  h.steps.forEach((st, i) => {
    if (!st.node) {  // a seat with no decision in the set: folds by itself
      const c = card(st.seat, h.set.stack - (st.seat in h.set.blinds ? h.set.blinds[st.seat] : 0), "past auto");
      c.appendChild(el("div", "pf-card-note muted", "Folds"));
      cards.appendChild(c);
      return;
    }
    const before = replay(set, h.steps.slice(0, i));
    const c = card(st.seat, h.set.stack - before.contrib[st.seat], `past${st.action === "F" ? " folded" : ""}`);
    c.appendChild(actionRows(before, choices(before), st.action, (a) => show(replay(set, [...h.steps.slice(0, i), { seat: st.seat, action: a }]))));
    cards.appendChild(c);
  });
  if (h.toAct) {
    const c = card(h.toAct, h.set.stack - h.contrib[h.toAct], "active");
    c.appendChild(actionRows(h, choices(h), null, (a) => show(act(h, a))));
    cards.appendChild(c);
    // the seats still to act this round, in order: a click folds everyone before it
    const seats = h.set.seats, n = seats.length, from = seats.indexOf(h.toAct);
    for (let k = 1; k < n; k++) {
      const s = seats[(from + k) % n];
      if (h.folded.has(s) || h.contrib[s] >= h.set.stack) continue;
      const ahead = foldTo(h, s);
      if (!ahead) break;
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
  start.disabled = !h.steps.some((st) => st.node);
  start.onclick = () => show(replay(set, []));
  cards.appendChild(start);
  requestAnimationFrame(() => { cards.scrollLeft = cards.scrollWidth; });
}

/* ------------------------------------------------------------------ the 13x13 grid */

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
      if (total >= 0.6) cell.classList.add("in");  // the label sits on the fill
      cell.appendChild(fill);
    } else cell.classList.add("empty");
    cell.appendChild(el("span", null, cls));
    cell.onmouseenter = () => detail(cls, p, total);
    grid.appendChild(cell);
  });
}

/* ------------------------------------------------------------------ side panel and footer */

function renderSide() {
  const side = $("pf-side");
  side.textContent = "";
  const o = outcome(h);
  const info = el("div", "pf-detail muted");
  if (h.toAct) {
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
  } else if (o.kind === "flop") {
    view = view || "oop";
    const tabs = el("div", "pf-tabs");
    for (const [key, seat, text] of [["oop", o.oop, o.range_oop], ["ip", o.ip, o.range_ip]]) {
      const t = el("button", `btn small${view === key ? " primary" : " ghost"}`, `${seat} · ${key.toUpperCase()} · ${Math.round(sum(parseRange(text)))} combos`);
      t.onclick = () => { view = key; renderSide(); };
      tabs.appendChild(t);
    }
    side.append(el("div", "pf-side-title", o.label), tabs, info);
    const w = parseRange(view === "oop" ? o.range_oop : o.range_ip);
    renderGrid([{ color: "var(--accent)", w }], (cls, parts, total) => {
      info.textContent = "";
      const top = el("div");
      top.append(el("b", null, cls), total > 0.001 ? ` · ${pct(total)} in the range` : " · not in the range");
      info.appendChild(top);
    });
  } else {
    side.appendChild(el("div", "pf-side-title", o.kind === "multiway" ? "Multiway" : o.kind === "allin" ? "All-in preflop" : "Hand over"));
    $("pf-grid").textContent = "";
  }
}

function renderFoot() {
  const o = outcome(h);
  const result = $("pf-result");
  result.textContent = "";
  if (o.kind === "flop")
    result.append(el("b", null, o.label), el("span", "muted", ` · pot ${bb(o.potBb)} bb · ${bb(o.stackBb)} bb behind · ${o.oop} out of position`));
  else if (o.kind === "multiway") result.append(el("span", "muted", `${o.seats.join(", ")} see the flop: only heads-up spots solve`));
  else if (o.kind === "allin") result.append(el("span", "muted", "All-in before the flop: no postflop spot"));
  else if (o.kind === "folded") result.append(el("span", "muted", `Everyone folds to ${o.winner}`));
  else result.append(el("span", "muted", `${h.toAct} to act`));
  $("pf-use").disabled = o.kind !== "flop";
  $("pf-use").onclick = () => { if (o.kind === "flop") { onApply(o, set); $("pf-dialog").close(); } };
}

function render() {
  if (!h) {
    $("pf-cards").textContent = "";
    $("pf-grid").textContent = "";
    $("pf-side").textContent = "";
    $("pf-side").appendChild(el("div", "muted", sets.length ? "" : "No preflop range sets in the library."));
    $("pf-result").textContent = "";
    $("pf-use").disabled = true;
    return;
  }
  renderCards();
  renderSide();
  renderFoot();
}

async function openSet(name, line = []) {
  set = null;
  try {
    if (name) set = (await get(`/api/library/get?kind=preflop&name=${encodeURIComponent(name)}`)).content;
  } catch (e) { fail(e); }
  if (set) set.name = name;
  show(set ? replay(set, line) : null);  // the line last walked, as far as it still goes
}

/** Open the picker; apply(spot, set) gets a heads-up flop spot from preflop_spots.outcome. */
export async function openSpotPicker(apply) {
  onApply = apply;
  const d = dialog();
  d.showModal();
  try { sets = (await get("/api/library/list?kind=preflop")).entries; } catch (e) { sets = []; fail(e); }
  const pick = $("pf-set");
  pick.textContent = "";
  for (const s of sets) pick.appendChild(Object.assign(el("option", null, s.name), { value: s.name }));
  pick.disabled = !sets.length;
  const last = prefs.get("preflop-spot", null);
  const name = last && sets.some((s) => s.name === last.set) ? last.set : sets[0] && sets[0].name;
  if (name) pick.value = name;
  await openSet(name, name && last && last.set === name ? last.line || [] : []);
}

export const _test = { classParts };
