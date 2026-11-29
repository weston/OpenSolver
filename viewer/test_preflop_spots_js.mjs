// Unit test for walking a preflop range set to a postflop spot (viewer/static/preflop_spots.js, #643).
// usage: node viewer/test_preflop_spots_js.mjs
import { startHand, act, foldTo, autoFold, choices, decision, outcome, rangeOf, actionLabel, replay } from "./static/preflop_spots.js";
import { parseRange } from "./static/ranges.js";
import { initHands } from "./static/cards.js";

// the solver's 1326 combo order, as the viewer gets it from /api/hand_order
const cards = [];
for (const r of "23456789TJQKA") for (const s of "cdhs") cards.push(r + s);
const order = [];
for (let i = 1; i < 52; i++) for (let j = 0; j < i; j++) order.push(cards[i] + cards[j]);
initHands(order);

let fails = 0;
const check = (cond, msg) => { console.log((cond ? "  ok: " : "  FAIL: ") + msg); if (!cond) fails++; };
const combos = (w) => w.reduce((x, y) => x + y, 0);
const same = (a, b) => { const x = parseRange(a), y = parseRange(b); return x.every((v, i) => Math.abs(v - y[i]) < 1e-6); };

// A 3-handed set with whole-range weights (as PioSOLVER folders have them): BTN opens AA,KK,QQ,AK and
// folds the rest; SB 3-bets AA and folds; BB calls KK,QQ or folds; facing the 3-bet BTN calls QQ,AK
// (its range after calling), shoves AA,KK.
const node = (line, actor, actions) => ({ line, actor, actions });
const set = {
  schema: 1, kind: "preflop_ranges", name: "test", seats: ["BTN", "SB", "BB"], blinds: { SB: 0.5, BB: 1 },
  ante: 0, stack: 100, weights: "range",
  nodes: [
    node([], "BTN", { R2: "AA,KK,QQ,AK", F: "JJ,TT,AQ" }),
    node(["BTN R2"], "SB", { R9: "AA", F: "KK,QQ,JJ,AK" }),
    node(["BTN R2"], "BB", { C: "KK,QQ", F: "AA,JJ,AK" }),
    node(["BTN R2", "SB R9"], "BB", { F: "KK,QQ" }),
    node(["BTN R2", "SB R9"], "BTN", { C: "QQ,AK", A: "AA,KK", F: "" }),
  ],
};

let h = startHand(set);
check(h.toAct === "BTN" && h.bet === 1 && h.contrib.SB === 0.5, "the first seat in the order acts; blinds posted");
check(actionLabel(h, "R2") === "Open 2" && actionLabel(h, "C") === "Limp" && actionLabel(h, "F") === "Fold", "labels: open, limp, fold");
const c = choices(h);
check(c.map((x) => x.action).join() === "F,R2", "choices in order fold, raise");
check(Math.abs(c[1].share - combos(parseRange("AA,KK,QQ,AK")) / combos(parseRange("AA,KK,QQ,AK,JJ,TT,AQ"))) < 1e-6,
      "a choice's share is its weight over the decision's");

// BTN opens, SB folds (first action: left out of the line), BB calls: BTN vs BB single-raised
h = act(h, "R2");
check(h.toAct === "SB" && h.line.join() === "BTN R2" && actionLabel(h, "C") === "Call" && actionLabel(h, "R9") === "Raise 9", "SB to act after the open");
let f = foldTo(h, "BB");
check(f && f.toAct === "BB" && f.line.join() === "BTN R2" && f.folded.has("SB"), "fold to BB: SB folds, the line unchanged");
f = act(f, "C");
let o = outcome(f);
check(o.kind === "flop" && o.oop === "BB" && o.ip === "BTN", "the BB call closes the action: BB out of position, BTN in position");
check(o.pot === 450 && o.stack === 9800, `pot 2 + 2 + 0.5 bb = 450 chips, 98 bb = 9800 behind (got ${o.pot}, ${o.stack})`);
check(same(o.range_ip, "AA,KK,QQ,AK") && same(o.range_oop, "KK,QQ"), `ranges: each player's last action (got ${o.range_ip} / ${o.range_oop})`);
check(o.label === "BTN vs BB SRP", `label (got ${o.label})`);

// SB 3-bets, BB folds, BTN calls: BTN vs SB 3-bet pot; BTN's range is its call, not the product
h = act(act(act(startHand(set), "R2"), "R9"), "F");
check(h.toAct === "BTN" && h.line.join() === "BTN R2,SB R9", "after the 3-bet and BB's fold BTN acts");
o = outcome(act(h, "C"));
check(o.kind === "flop" && o.oop === "SB" && o.ip === "BTN" && o.pot === 1900 && o.stack === 9100, `3-bet pot: 9 + 9 + 1 bb (got ${o.pot}, ${o.stack})`);
check(same(o.range_ip, "QQ,AK") && same(o.range_oop, "AA") && o.label === "BTN vs SB 3BP", `3BP ranges and label (got ${o.range_ip} / ${o.range_oop}, ${o.label})`);
check(outcome(act(h, "A")).kind === "open" && outcome(act(act(h, "A"), "C")).kind === "allin",
      "a shove leaves SB to act; called, the spot is all-in preflop");
check(outcome(act(h, "F")).kind === "folded", "BTN folding the 3-bet ends the hand");

// a seat with no decision in the set folds by itself; a fold after entering stays in the line
const set2 = { ...set, nodes: set.nodes.filter((n) => !(n.actor === "BB" && n.line.length === 2)), _index: undefined };
h = autoFold(act(act(startHand(set2), "R2"), "R9"));
check(h.toAct === "BTN" && h.folded.has("BB"), "BB, with no decision in the set, folds by itself");
const back = act(h, "F");
check(back.line.join() === "BTN R2,SB R9,BTN F", "a fold after the open is in the line");
for (const line of [["BTN R2", "SB R9", "BB F", "BTN C"], ["BTN R2", "SB R9", "BTN C"]]) {
  const flop = replay(set2, line);
  const beforeCall = flop.steps.at(-1).before;
  check(outcome(flop).kind === "flop" && beforeCall.toAct === "BTN" && beforeCall.folded.has("BB")
    && outcome(act(beforeCall, "F")).winner === "SB", "restoring " + line.join(", ") + " keeps BTN's exact decision against the 3-bet");
}

// strategy weights: a range is the product of the player's frequencies
const strat = {
  ...set, weights: "strategy", _index: undefined,
  nodes: [node([], "BTN", { R2: "AA,KK:0.5", F: "KK:0.5,QQ" }), node(["BTN R2"], "SB", { F: "AA,KK,QQ" }),
          node(["BTN R2"], "BB", { C: "QQ,KK", F: "AA" }), node(["BTN R2", "BB R6"], "BTN", { C: "AA,KK:0.5", F: "KK:0.5" })],
};
h = act(foldTo(act(startHand(strat), "R2"), "BB"), "R6");
check(h.toAct === "BTN", "BB raises: BTN to act");
const w = rangeOf(act(h, "C"), "BTN");
check(Math.abs(combos(w) - (6 + 6 * 0.25)) < 1e-6, `strategy weights multiply: AA x1, KK 0.5 x 0.5 (got ${combos(w)} combos)`);
check(Math.abs(choices(h).find((x) => x.action === "C").share - (6 + 1.5) / (6 + 3)) < 1e-6, "a strategy choice's share is over the reach so far");

// heads-up: SB is first preflop and in position after
const hu = { ...set, seats: ["SB", "BB"], blinds: { SB: 0.5, BB: 1 }, _index: undefined,
  nodes: [node([], "SB", { C: "22+", R2: "AA" }), node(["SB C"], "BB", { X: "22+" }), node(["SB R2"], "BB", { C: "22+" })] };
o = outcome(act(act(startHand(hu), "C"), "X"));
check(o.kind === "flop" && o.oop === "BB" && o.ip === "SB" && o.pot === 200 && o.label === "SB vs BB Limped pot",
      `heads-up limp, check: BB out of position, pot 2 bb (got ${o.oop}/${o.ip} ${o.pot} ${o.label})`);
check(decision(startHand(hu)).actor === "SB" && actionLabel(startHand(hu), "C") === "Limp", "heads-up: SB acts first and limps");

// three players see the flop
o = outcome(act(act(act(startHand(set), "R2"), "F"), "C"));
check(o.kind === "flop", "BTN opens, SB folds, BB calls: heads-up");
const three = { ...set, _index: undefined, nodes: [...set.nodes, node(["BTN R2"], "SB", { C: "AK", R9: "AA", F: "KK,QQ,JJ" })].filter((n, i, a) => a.findIndex((m) => m.actor === n.actor && m.line.join() === n.line.join()) === a.lastIndexOf(n)) };
o = outcome(act(act(act(startHand(three), "R2"), "C"), "C"));
check(o.kind === "multiway" && o.seats.length === 3, "BTN opens, SB and BB call: multiway");

console.log(fails ? `FAILED (${fails})` : "ALL PASSED");
if (fails) process.exit(1);
