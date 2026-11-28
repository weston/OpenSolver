// The Tree tab's preflop spot picker (#643): a library range set's preflop actions, seat by seat, to a
// heads-up flop whose ranges, pot and stack go into the Build form. The walking is preflop_spots.js.

import { el } from "./cards.js";
import { get, prefs, fail } from "./api.js";
import { parseRange } from "./ranges.js";
import { act, foldTo, autoFold, choices, outcome, actionLabel, replay } from "./preflop_spots.js";

const $ = (id) => document.getElementById(id);
const bb = (x) => `${Math.round(x * 100) / 100}`;
const combos = (text) => parseRange(text).reduce((x, y) => x + y, 0);

let sets = [];          // library entries
let set = null;         // the open range set
let h = null;           // the hand walked so far
let onApply = () => {};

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
  const seats = el("div", "pf-seats");
  seats.id = "pf-seats";
  const line = el("div", "pf-line");
  line.id = "pf-line";
  const acts = el("div", "pf-actions");
  acts.id = "pf-actions";
  const foot = el("div", "pf-foot");
  const result = el("div", "pf-result");
  result.id = "pf-result";
  const use = el("button", "btn primary", "Use this spot");
  use.id = "pf-use";
  foot.append(result, use);
  d.append(head, seats, line, acts, foot);
  document.body.appendChild(d);
  return d;
}

function show(next) {
  h = next && autoFold(next);
  if (h) prefs.set("preflop-spot", { set: set.name, line: h.steps.map((s) => `${s.seat} ${s.action}`) });
  render();
}

function render() {
  const seats = $("pf-seats"), line = $("pf-line"), acts = $("pf-actions");
  seats.textContent = line.textContent = acts.textContent = "";
  if (!h) {
    acts.append(el("div", "muted", sets.length ? "" : "No preflop range sets in the library."));
    $("pf-result").textContent = "";
    $("pf-use").disabled = true;
    return;
  }
  // seats in action order: what each has put in and done; a seat further on folds everyone before it
  for (const s of h.set.seats) {
    const last = [...h.steps].reverse().find((st) => st.seat === s);
    const card = el("button", "pf-seat");
    card.type = "button";
    card.append(el("b", null, s), el("span", "muted", `${bb(h.contrib[s])} bb`));
    if (h.folded.has(s)) card.classList.add("folded");
    if (h.toAct === s) card.classList.add("to-act");
    if (last && last.action !== "F") card.append(el("span", "tag", actionLabel(h, last)));
    const ahead = h.toAct && s !== h.toAct && !h.folded.has(s) && foldTo(h, s);
    card.disabled = !ahead;
    if (ahead) {
      card.title = `Fold to ${s}`;
      card.onclick = () => show(ahead);
    }
    seats.appendChild(card);
  }
  // the steps so far; a click goes back to before that step
  const crumbs = [el("button", "btn ghost small", "Start")];
  crumbs[0].onclick = () => show(replay(set, []));
  crumbs[0].disabled = !h.steps.some((st) => st.node);
  h.steps.forEach((st, i) => {
    if (st.action === "F") return;  // folds show on the seats
    const b = el("button", "btn ghost small", `${st.seat} ${actionLabel(h, st)}`);
    b.title = "Back to this action";
    b.onclick = () => show(replay(set, h.steps.slice(0, i)));
    crumbs.push(b);
  });
  line.append(...crumbs);
  // the seat to act and its choices
  if (h.toAct) {
    acts.append(el("div", "pf-actor", `${h.toAct} to act`));
    const row = el("div", "btn-row");
    for (const c of choices(h)) {
      const b = el("button", `btn${c.action === "F" ? " ghost" : ""}`);
      b.append(el("span", null, actionLabel(h, c.action)), el("span", "pf-share", `${(100 * c.share).toFixed(c.share < 0.1 ? 1 : 0)}%`));
      b.onclick = () => show(act(h, c.action));
      row.appendChild(b);
    }
    acts.appendChild(row);
  }
  const o = outcome(h);
  const result = $("pf-result");
  result.textContent = "";
  if (o.kind === "flop") {
    result.append(el("b", null, o.label),
      el("span", "muted", ` · pot ${bb(o.potBb)} bb · ${bb(o.stackBb)} bb behind · OOP ${o.oop} ${combos(o.range_oop).toFixed(0)} combos, IP ${o.ip} ${combos(o.range_ip).toFixed(0)} combos`));
  } else if (o.kind !== "open") {
    result.append(el("span", "muted", o.kind === "multiway" ? `${o.seats.join(", ")} see the flop: only heads-up spots solve`
      : o.kind === "allin" ? "All-in before the flop: no postflop spot" : `Everyone folds to ${o.winner}`));
  }
  $("pf-use").disabled = o.kind !== "flop";
  $("pf-use").onclick = () => { if (o.kind === "flop") { onApply(o, set); $("pf-dialog").close(); } };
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
