// Auto trees: the Tree tab's default, so a spot needs no tree of its own. A small tree that solves fast
// and plays like the real game, solved for the spot the preflop line or the ranges give; at a decision in
// Browse, Sizes then re-solves from there with the sizes that matter there.
//
// One tree for single-raised (and limped) pots, high SPR, and the same with 25% for 75% for 3-bet and
// 4-bet pots, low SPR (the owner's trees). Both players have the same sizes:
//   flop   bet 33 (the card's Flop bet)  raise 50   cap 4
//   turn   bet 75, 2e    raise 2e (IP: 50)    cap 3, no donk
//   river  bet 75, 2e, a raise 50, 2e, a      cap 3, no donk
// with all-ins on, the last raise the cap allows all-in, and similar sizes merged within 5% of the pot.

export const POT_TYPES = { srp: "Single-raised pot", "3bp": "3-bet or 4-bet pot" };

/** Where Browse opens while an Auto tree solves on: 1.5% of the pot (the solve goes on to the target). */
export const PREVIEW_PCT = 1.5;

/** Browse with an Auto tree finds the sizes at each turn and river decision by itself (resolve.js
 *  autoBest): the best N of these for the player to act (raises as % of the pot after the call), with
 *  the all-in beside them; N from the node head, 1 by default. */
export const AUTO_BEST = {
  streets: ["turn", "river"],
  bets: ["25", "33", "50", "75", "100", "150"],
  raises: ["50", "75", "100", "150"],
  counts: [1, 2, 3, 4],
};
/** The label viewer/resolve.py gives a search of the best n with the all-in (its "best N + all-in"). */
export const autoBestLabel = (n) => `best ${n} + all-in`;

/** Single-raised (and limped) pots: 1 raise or none before the flop; 3-bet and 4-bet pots: 2 or more. */
export const potTypeOf = (raises) => (raises >= 2 ? "3bp" : "srp");

/** The flop bet the card starts with; the one size Auto asks for (the c-bet: both players bet it). */
export const FLOP_BET = "33";

/** A flop bet the card takes: one size in % of the pot (as the sizes table takes it), else null. */
export function flopBetOf(v) {
  const t = String(v ?? "").trim();
  if (!/^\d+(\.\d+)?$/.test(t) || !(Number(t) > 0) || Number(t) > 1000) return null;
  return String(Number(t));
}

/** The tree's size fields in sizes.js readSizes's order (street by street, OOP then IP). */
export function autoSizes(potType, flopBet = FLOP_BET) {
  const b = potType === "3bp" ? "25" : "75";
  const f = flopBetOf(flopBet) || FLOP_BET;
  return {
    flop_bet: f, flop_raise: "50", flop_raisecap: "4", flop_allin: true,
    flop_bet_ip: f, flop_raise_ip: "50", flop_allin_ip: true,
    turn_bet: `${b},2e`, turn_raise: "2e", turn_donk: "", turn_raisecap: "3", turn_allin: true,
    turn_bet_ip: `${b},2e`, turn_raise_ip: "50", turn_allin_ip: true,
    river_bet: `${b},2e,a`, river_raise: "50,2e,a", river_donk: "", river_raisecap: "3", river_allin: true,
    river_bet_ip: `${b},2e,a`, river_raise_ip: "50,2e,a", river_allin_ip: true,
  };
}

/** The tree part of a Build form: the sizes, the last raise all-in, and merging within 5% of the pot. */
export function autoTree(potType, flopBet = FLOP_BET) {
  return { ...autoSizes(potType, flopBet), cap_allin: true, pio_extra: ["#MergeSimilarBets#True", "#MergeSimilarBetsThreshold#5"] };
}

const norm = (v) => (typeof v === "boolean" ? v : String(v ?? "").toLowerCase().split(/[,\s]+/).filter(Boolean).join(","));

/** The pot type whose Auto tree a saved form (a library spot) builds, else null: its sizes, last raise
 *  all-in and merging are the Auto tree's, and it has no other PioViewer settings. */
export function autoMatch(f) {
  if (!f || typeof f !== "object") return null;
  const extra = Array.isArray(f.pio_extra) ? f.pio_extra.map(String) : [];
  const kv = Object.fromEntries(extra.map((l) => { const [, k, v = ""] = l.split("#"); return [k, v.trim()]; }));
  if (Object.keys(kv).some((k) => !/^MergeSimilarBets(Threshold)?$/.test(k))) return null;
  if (!/^true$/i.test(kv.MergeSimilarBets || "true") || Number(kv.MergeSimilarBetsThreshold ?? 5) !== 5) return null;
  if (f.cap_allin === false) return null;
  const fb = flopBetOf(f.flop_bet) || FLOP_BET;   // any one flop bet: the card's Flop bet
  for (const pt of Object.keys(POT_TYPES)) {
    const want = autoSizes(pt, fb);
    if (Object.keys(want).every((k) => norm(f[k] ?? (typeof want[k] === "boolean" ? false : "")) === norm(want[k]))) return pt;
  }
  return null;
}

/** One line per street for the collapsed Tree card: "Turn · bet 75%, 2e · raise 2e (IP 50%)". */
export function describeAuto(potType, flopBet = FLOP_BET) {
  const s = autoSizes(potType, flopBet);
  const lab = (v) => v.split(",").map((x) => (x === "a" ? "all-in" : /^\d+$/.test(x) ? x + "%" : x)).join(", ");
  return ["flop", "turn", "river"].map((st) => {
    const raise = s[`${st}_raise`] === s[`${st}_raise_ip`] ? lab(s[`${st}_raise`])
      : `${lab(s[`${st}_raise`])} (IP ${lab(s[`${st}_raise_ip`])})`;
    return { street: st, bet: lab(s[`${st}_bet`]), raise, cap: s[`${st}_raisecap`] };
  });
}
