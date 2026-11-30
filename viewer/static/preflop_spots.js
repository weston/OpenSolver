// Preflop range sets (#643, viewer/preflop_ranges.py has the format): walking a set's preflop actions
// seat by seat to a postflop spot, and that spot's ranges, pot and stack. No DOM here.

import { parseRange, formatRange } from "./ranges.js";

export const CHIPS = 100;  // chips in a big blind, as the preflop tool's trees have it

const key = (line, actor) => `${line.join(",")}|${actor}`;

/** The set's decisions by line and actor (cached on the set). */
function index(set) {
  if (!set._index) {
    set._index = new Map();
    for (const n of set.nodes) set._index.set(key(n.line, n.actor), n);
  }
  return set._index;
}

const parsed = new WeakMap();
function weights(node, action) {
  let m = parsed.get(node);
  if (!m) parsed.set(node, (m = {}));
  return m[action] || (m[action] = parseRange(node.actions[action]));
}

/** A new hand: blinds posted, the first seat in the preflop order to act. */
export function startHand(set) {
  const contrib = Object.fromEntries(set.seats.map((s) => [s, Math.min(set.blinds[s] || 0, set.stack)]));
  const h = {
    set, contrib, folded: new Set(), entered: new Set(), acted: new Set(),
    bet: Math.max(...Object.values(contrib)), line: [], steps: [], toAct: null,
  };
  h.toAct = nextToAct(h, -1);
  return h;
}

const allIn = (h, s) => h.contrib[s] >= h.set.stack - 1e-9;
const needsToAct = (h, s) => !h.folded.has(s) && !allIn(h, s) && (h.contrib[s] < h.bet - 1e-9 || !h.acted.has(s));

function nextToAct(h, from) {
  const n = h.set.seats.length;
  const live = h.set.seats.filter((s) => !h.folded.has(s));
  if (live.length < 2) return null;
  // a lone player not all-in facing nothing to call has no one to act against
  if (live.filter((s) => !allIn(h, s)).length < 2 && live.every((s) => h.contrib[s] >= h.bet - 1e-9 || allIn(h, s)))
    return null;
  for (let k = 1; k <= n; k++) {
    const s = h.set.seats[(from + k + n) % n];
    if (needsToAct(h, s)) return s;
  }
  return null;
}

/** The decision of the seat to act: its node in the set, or null (the set has none: the seat folds). */
export function decision(h) {
  return h.toAct ? index(h.set).get(key(h.line, h.toAct)) || null : null;
}

/** How an action of the seat to act in h reads (F X C A R<bb>); a past step's: actionLabel(h, step). */
export function actionLabel(h, action) {
  if (typeof action === "object") return actionLabel({ set: h.set, bet: action.bet }, action.action);
  if (action === "F") return "Fold";
  if (action === "X") return "Check";
  if (action === "A") return "All-in";
  if (action === "C") return h && h.bet <= (h.set.blinds[h.set.seats[h.set.seats.length - 1]] || 1) + 1e-9 ? "Limp" : "Call";
  return `${h && h.bet > Math.max(...Object.values(h.set.blinds)) + 1e-9 ? "Raise" : "Open"} ${action.slice(1)}`;
}

/** The actions of the seat to act, each with the share of its range that takes it (0..1): [{action, share}]. */
export function choices(h) {
  const node = decision(h);
  if (!node) return [];
  const acts = Object.keys(node.actions);
  const totals = acts.map((a) => weights(node, a).reduce((x, y) => x + y, 0));
  let reach = null;
  if (h.set.weights !== "range") {  // the actor's reach so far scales each hand
    reach = rangeOf(h, h.toAct);
  }
  const mass = acts.map((a, i) => reach ? weights(node, a).reduce((x, w, j) => x + w * reach[j], 0) : totals[i]);
  const sum = mass.reduce((x, y) => x + y, 0) || 1;
  const order = (a) => (a === "F" ? 0 : a === "X" ? 1 : a === "C" ? 2 : a === "A" ? 4 : 3);
  return acts.map((a, i) => ({ action: a, share: mass[i] / sum }))
    .sort((x, y) => order(x.action) - order(y.action) || Number(x.action.slice(1)) - Number(y.action.slice(1)));
}

/** A copy of the hand with the seat to act taking `action` (F X C A R<bb>). */
export function act(h, action) {
  const s = h.toAct;
  if (!s) throw new Error("no one is to act");
  const n = {
    ...h, contrib: { ...h.contrib }, folded: new Set(h.folded), entered: new Set(h.entered),
    acted: new Set(h.acted), line: [...h.line], steps: [...h.steps],
  };
  const node = decision(h);
  n.steps.push({ seat: s, action, before: h, node, bet: h.bet });
  if (action === "F") {
    n.folded.add(s);
    if (h.entered.has(s)) n.line.push(`${s} F`);  // a first-action fold stays out of the line
  } else {
    if (action === "X") {
      if (h.contrib[s] < h.bet - 1e-9) throw new Error(`${s} cannot check facing a bet`);
    } else if (action === "C") {
      n.contrib[s] = Math.min(h.bet, h.set.stack);
    } else if (action === "A") {
      n.contrib[s] = h.set.stack;
    } else if (/^R\d+(\.\d+)?$/.test(action)) {
      n.contrib[s] = Math.min(Number(action.slice(1)), h.set.stack);
    } else throw new Error(`unknown action ${action}`);
    if (n.contrib[s] > h.bet + 1e-9) {  // a raise: everyone else acts again
      n.bet = n.contrib[s];
      n.acted = new Set();
    }
    n.acted.add(s);
    n.entered.add(s);
    n.line.push(`${s} ${action}`);
  }
  n.toAct = nextToAct(n, h.set.seats.indexOf(s));
  return n;
}

/** Folds every seat up to `seat` (who then acts), where each of them can fold; else null. */
export function foldTo(h, seat) {
  let n = h;
  for (let guard = 0; n.toAct && n.toAct !== seat && guard < 32; guard++) {
    const node = decision(n);
    if (node && !("F" in node.actions)) return null;
    n = act(n, "F");
  }
  return n.toAct === seat ? n : null;
}

/** The hand after `steps` ([{seat, action}] or "SEAT ACTION" strings) from the start, each seat with no
 *  decision folding by itself; it stops where a step no longer fits (a changed set). */
export function replay(set, steps) {
  let h = startHand(set);
  for (const st of steps) {
    const [seat, action] = typeof st === "string" ? st.split(" ") : [st.seat, st.action];
    if (h.toAct !== seat) h = autoFold(h);
    if (h.toAct !== seat) break;
    const node = decision(h);
    if (node ? !(action in node.actions) : action !== "F") break;
    h = act(h, action);
  }
  return autoFold(h);
}

/** Seats with no decision in the set fold by themselves (PioSOLVER folders leave such folds out). */
export function autoFold(h) {
  let n = h;
  for (let guard = 0; n.toAct && !decision(n) && guard < 32; guard++) n = act(n, "F");
  return n;
}

/** A seat's range now: 1326 weights (their last action's weights, or their actions' product). */
export function rangeOf(h, seat) {
  const own = h.steps.filter((st) => st.seat === seat && st.node && st.action !== "F");
  if (h.set.weights === "range") {
    const last = own[own.length - 1];
    return last ? Float32Array.from(weights(last.node, last.action)) : new Float32Array(1326).fill(1);
  }
  const w = new Float32Array(1326).fill(1);
  for (const st of own) {
    const a = weights(st.node, st.action);
    for (let i = 0; i < 1326; i++) w[i] *= a[i];
  }
  return w;
}

/** Where the line stands once no one is to act: {kind: "flop" | "folded" | "allin" | "multiway" | "open", ...};
 *  a flop spot carries {oop, ip, range_oop, range_ip, pot, stack} (pot and stack in chips), the raises
 *  before the flop (1: a single-raised pot, 2: a 3-bet pot...) and a label. */
export function outcome(h) {
  if (h.toAct) return { kind: "open" };
  const live = h.set.seats.filter((s) => !h.folded.has(s));
  if (live.length < 2) return { kind: "folded", winner: live[0] };
  if (live.some((s) => allIn(h, s))) return { kind: "allin", seats: live };
  if (live.length > 2) return { kind: "multiway", seats: live };
  const seats = h.set.seats;
  const post = seats.length === 2 ? [seats[1], seats[0]] : [...seats.slice(-2), ...seats.slice(0, -2)];
  const [oop, ip] = [...live].sort((a, b) => post.indexOf(a) - post.indexOf(b));
  const potBb = Object.values(h.contrib).reduce((x, y) => x + y, 0) + (h.set.ante || 0) * seats.length;
  const behind = h.set.stack - h.contrib[oop];
  const raises = h.steps.filter((st) => st.action[0] === "R" || st.action === "A").length;
  const kind = ["Limped pot", "SRP", "3BP", "4BP", "5BP"][Math.min(raises, 4)] || `${raises + 1}BP`;
  return {
    kind: "flop", oop, ip, potBb, stackBb: behind, raises,
    pot: Math.round(potBb * CHIPS), stack: Math.round(behind * CHIPS),
    range_oop: formatRange(rangeOf(h, oop)), range_ip: formatRange(rangeOf(h, ip)),
    label: `${ip} vs ${oop} ${kind}`,
  };
}

/** The seat to act's hands at its decision: [{action, share, w}] in choices' order, w the 1326 weights of
 *  the hands that take the action (their reach so far times its frequency). */
export function mix(h) {
  const node = decision(h);
  if (!node) return [];
  const reach = h.set.weights === "range" ? null : rangeOf(h, h.toAct);
  return choices(h).map((c) => {
    const w = Float32Array.from(weights(node, c.action));
    if (reach) for (let i = 0; i < 1326; i++) w[i] *= reach[i];
    return { ...c, w };
  });
}

/** How large an action is: a raise's (or shove's) added chips over the pot before it; 0 for the others. */
export function sizeOf(h, action) {
  if (action !== "A" && action[0] !== "R") return 0;
  const pot = Object.values(h.contrib).reduce((x, y) => x + y, 0) + (h.set.ante || 0) * h.set.seats.length;
  const to = action === "A" ? h.set.stack : Number(action.slice(1));
  return Math.max(0, to - h.bet) / Math.max(pot, 1e-9);
}
