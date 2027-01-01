// Unit test for the Study view's keyboard shortcuts (viewer/static/shortcuts.js, #915).
// usage: node viewer/test_shortcuts_js.mjs
import { KEYS, actionFor } from "./static/shortcuts.js";

let fails = 0;
const check = (cond, msg) => { console.log((cond ? "  ok: " : "  FAIL: ") + msg); if (!cond) fails++; };

/* ---- the table itself: complete, clash-free, and everything on it reachable ---- */

const binds = [];
for (const k of KEYS) {
  check(k.binds.length > 0 && typeof k.show === "string" && typeof k.help === "string" && k.do,
    `row "${k.show}": keys, a label and a help line`);
  check(k.do !== "click" || typeof k.sel === "string", `row "${k.show}": a click row names its button`);
  if (k.show === "?") check(k.help.toLowerCase().includes("panel"), "? says what it opens");
  for (const b of k.binds) binds.push(b);
  // the handler fires every bound key (what the Keys panel lists is what works)
  const what = actionFor(k.binds[0], {});
  check(!!what, `row "${k.show}": its first key fires (${k.binds[0]})`);
}
check(new Set(binds).size === binds.length, `no key is bound twice (${binds.length} keys)`);
check(new Set(KEYS.filter((k) => k.sel).map((k) => k.sel)).size === KEYS.filter((k) => k.sel).length,
  "every click row has its own button");
const digitRow = KEYS.find((k) => k.do === "action");
check(digitRow && digitRow.binds.join("") === "123456789", "the action keys are 1-9");

/* ---- the mapping ---- */

check(actionFor("3", {}).do === "action" && actionFor("3", {}).n === 3, "digit: the n-th action");
check(actionFor("9", {}).n === 9 && actionFor("1", {}).n === 1, "digits: the ends");
check(actionFor("0", {}) === null && actionFor("a", {}) === null, "unbound keys do nothing");

const pairs = [
  ["s", "strategy"], ["r", "range"], ["e", "ev"], ["o", "OOP"], ["i", "IP"],
  ["h", "hand"], ["t", "cats"], ["b", "blockers"], ["g", "graphs"], ["x", "beta"],
];
for (const [key, what] of pairs) {
  const a = actionFor(key, {});
  check(a && a.do === "click" && a.sel.includes(`"${what}"`), `${key}: clicks the ${what} button`);
}
check(actionFor("S", {}).sel === actionFor("s", {}).sel, "shift does not change the key");

check(actionFor("ArrowLeft", {}).do === "back" && actionFor("Backspace", {}).do === "back", "left / Backspace: up one node");
check(actionFor("Escape", {}).do === "escape", "Escape: unpin");
check(actionFor("Escape", { helpOpen: true }).do === "close-help", "Escape with the panel open: close it");
check(actionFor("?", {}).do === "help", "?: the help panel");
check(actionFor("c", {}).do === "unlocked" && actionFor("C", {}).do === "unlocked", "c: the unlocked solve");
check(actionFor("?", { helpOpen: true }).do === "help", "? toggles the panel (the toggle is in the caller)");

/* ---- held keys: a long press must not walk a line or re-ask, but Backspace repeats as before ---- */

check(actionFor("5", { repeat: true }) === null, "a held action key fires once");
check(actionFor("c", { repeat: true }) === null, "a held C asks once");
check(actionFor("s", { repeat: true }) === null, "a held view key fires once");
check(actionFor("Backspace", { repeat: true }).do === "back", "Backspace still repeats");

/* ---- the guards of #915: no shortcut fires here ---- */

check(actionFor("s", { typing: true }) === null, "typing: nothing");
check(actionFor("3", { typing: true }) === null, "typing: no actions either");
check(actionFor("s", { dialog: true }) === null, "a dialog open: nothing");
check(actionFor("s", { study: false }) === null, "Study hidden: nothing");
check(actionFor("ArrowLeft", { study: false }) === null, "Study hidden: not even back");
for (const mod of ["ctrl", "alt", "meta"]) {
  check(actionFor("s", { [mod]: true }) === null && actionFor("5", { [mod]: true }) === null &&
        actionFor("c", { [mod]: true }) === null && actionFor("?", { [mod]: true }) === null,
    `${mod} held: nothing`);
}

if (fails) { console.log(`${fails} FAILED`); process.exit(1); }
console.log("ALL PASSED");
