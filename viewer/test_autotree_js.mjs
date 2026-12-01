// Unit test for the Tree tab's Auto trees (viewer/static/autotree.js).
// usage: node viewer/test_autotree_js.mjs
import { autoSizes, autoTree, autoMatch, potTypeOf, describeAuto, PREVIEW_PCT, FLOP_BET, flopBetOf, AUTO_BEST, autoBestLabel } from "./static/autotree.js";
import { SIZE_RE, RAISE_RE, sizeParts, inBounds } from "./static/sizes.js";

let fails = 0;
const check = (cond, msg) => { console.log((cond ? "  ok: " : "  FAIL: ") + msg); if (!cond) fails++; };

// the owner's tree for single-raised pots, as the Tree tab's table would read it
const srp = autoSizes("srp");
check(srp.flop_bet === "33" && srp.flop_raise === "50" && srp.flop_raisecap === "4", "flop: bet 33, raise 50, cap 4");
check(srp.turn_bet === "75,2e" && srp.turn_raise === "2e" && srp.turn_raise_ip === "50" && srp.turn_raisecap === "3",
  "turn: bet 75 and 2e, OOP raises 2e, IP 50, cap 3");
check(srp.river_bet === "75,2e,a" && srp.river_raise === "50,2e,a" && srp.river_raisecap === "3", "river: 75, 2e, a; raise 50, 2e, a; cap 3");
check(srp.turn_donk === "" && srp.river_donk === "", "no donk bets");
check(Object.keys(srp).filter((k) => k.endsWith("allin") || k.endsWith("allin_ip")).every((k) => srp[k] === true), "all-ins on everywhere");
for (const st of ["flop", "turn", "river"])
  check(srp[`${st}_bet`] === srp[`${st}_bet_ip`], `${st}: IP bets as OOP does`);

// 3-bet and 4-bet pots: every 75 becomes 25, and nothing else changes
const low = autoSizes("3bp");
const diff = Object.keys(srp).filter((k) => srp[k] !== low[k]);
check(diff.join() === "turn_bet,turn_bet_ip,river_bet,river_bet_ip", `only the 75% bets differ: ${diff.join()}`);
check(diff.every((k) => low[k] === srp[k].replace("75", "25")), "and they are 25% there");

// every size is one the table (and the server) accepts
for (const [k, v] of Object.entries(srp).concat(Object.entries(low))) {
  if (typeof v !== "string" || k.endsWith("raisecap")) continue;
  const re = /_raise/.test(k) ? RAISE_RE : SIZE_RE;
  if (!sizeParts(v).every((p) => re.test(p) && inBounds(p))) check(false, `${k} = ${v} is not a valid size list`);
}
check(true, "every size field is valid");

// pot type from the preflop line's raises: limped and single-raised high SPR, 3-bet and 4-bet low
check(potTypeOf(0) === "srp" && potTypeOf(1) === "srp", "limped and single-raised pots: srp");
check(potTypeOf(2) === "3bp" && potTypeOf(3) === "3bp" && potTypeOf(5) === "3bp", "3-bet, 4-bet, 5-bet pots: 3bp");

// a saved spot is recognised as an Auto tree only when it is one
const form = (pt, more = {}) => ({ range_oop: "AA", range_ip: "KK", pot: 500, stack: 9750, ...autoTree(pt), ...more });
check(autoMatch(form("srp")) === "srp" && autoMatch(form("3bp")) === "3bp", "Auto trees match their pot type");
check(autoMatch({ ...form("srp"), turn_bet: "75 2e" }) === "srp", "spacing in a size list does not matter");
check(autoMatch(form("srp", { river_bet: "75,a" })) === null, "another size: no match");
check(autoMatch(form("srp", { cap_allin: false })) === null, "last raise not all-in: no match");
check(autoMatch(form("srp", { pio_extra: ["#MergeSimilarBets#False"] })) === null, "no merging: no match");
check(autoMatch(form("srp", { pio_extra: ["#MergeSimilarBets#True", "#MergeSimilarBetsThreshold#12"] })) === null, "other merge threshold: no match");
check(autoMatch(form("srp", { pio_extra: ["#MergeSimilarBets#True", "#MergeSimilarBetsThreshold#5", "#CapEnabled#True"] })) === null,
  "other PioViewer settings: no match");
check(autoMatch(null) === null && autoMatch({}) === null, "nothing: no match");

// the flop bet is the one size Auto asks for: both players bet it, and a spot with any one flop bet matches
check(FLOP_BET === "33" && autoSizes("srp").flop_bet === "33", "the flop bet starts at 33");
const fifty = autoSizes("3bp", "50");
check(fifty.flop_bet === "50" && fifty.flop_bet_ip === "50" && fifty.turn_bet === "25,2e", "flop bet 50: both players, the rest as before");
check(autoMatch(form("3bp", autoSizes("3bp", "50"))) === "3bp", "a spot with another flop bet is still an Auto tree");
check(autoMatch(form("srp", { flop_bet: "50", flop_bet_ip: "33" })) === null, "players betting different flop sizes: no match");
check(autoMatch(form("srp", { flop_bet: "33,75", flop_bet_ip: "33,75" })) === null, "two flop bets: no match");
check(flopBetOf(" 40 ") === "40" && flopBetOf("12.5") === "12.5" && flopBetOf("040") === "40", "a flop bet is one size");
check([null, undefined, "", "0", "-5", "33,75", "a", "2e", "abc"].every((v) => flopBetOf(v) === null), "and nothing else");
check(describeAuto("srp", "50")[0].bet === "50%", "the card's line shows it");

// Browse finds the sizes from the turn on: bets and raises the size search (and the table) accept
check(AUTO_BEST.streets.join() === "turn,river" && AUTO_BEST.counts.join() === "1,2,3,4", "turn and river, the best 1 to 4");
check(AUTO_BEST.bets.every((x) => SIZE_RE.test(x) && inBounds(x)) && AUTO_BEST.raises.every((x) => RAISE_RE.test(x) && inBounds(x)),
  "every candidate is a valid size");
check(autoBestLabel(2) === "best 2 + all-in", "the label viewer/resolve.py gives such a search");

const rows = describeAuto("3bp");
check(rows.length === 3 && rows[1].bet === "25%, 2e" && rows[1].raise === "2e (IP 50%)" && rows[2].bet === "25%, 2e, all-in",
  `the card's line: ${JSON.stringify(rows)}`);
check(PREVIEW_PCT === 1.5, "Browse opens at 1.5% of the pot");

console.log(fails ? `${fails} FAILED` : "ALL PASSED");
if (fails) process.exit(1);
