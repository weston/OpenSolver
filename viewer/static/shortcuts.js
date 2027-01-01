// Keyboard shortcuts in the Study view (#915): the key table, and the pure mapping
// key + context -> what to do. Nothing here touches the DOM, so the viewer's JS unit
// tests (node / jsc) can import this file; the handlers that run the actions are in study.js.

// One row per shortcut. `binds` are the KeyboardEvent.key values it fires on (letters lowercase;
// "?" arrives already shifted). `sel` is the button a press clicks for a view switch, so a key
// does exactly what the click does. The Keys panel in Browse lists this same table, so the help
// and the handler cannot disagree.
export const KEYS = [
  { binds: ["1", "2", "3", "4", "5", "6", "7", "8", "9"], show: "1 … 9", do: "action",
    help: "Take the n-th action shown in the strip (same as clicking its card)" },
  { binds: ["ArrowLeft", "Backspace"], show: "← / Backspace", do: "back", help: "Up one node" },
  { binds: ["Escape"], show: "Esc", do: "escape", help: "Unpin the hand; close the Keys panel" },
  { binds: ["s"], show: "S", do: "click", sel: '#view-seg button[data-mode="strategy"]', help: "Strategy matrix" },
  { binds: ["r"], show: "R", do: "click", sel: '#view-seg button[data-mode="range"]', help: "Range matrix" },
  { binds: ["e"], show: "E", do: "click", sel: '#view-seg button[data-mode="ev"]', help: "EV matrix" },
  { binds: ["o"], show: "O", do: "click", sel: '#player-seg button[data-player="OOP"]', help: "OOP (in Range / EV)" },
  { binds: ["i"], show: "I", do: "click", sel: '#player-seg button[data-player="IP"]', help: "IP (in Range / EV)" },
  { binds: ["h"], show: "H", do: "click", sel: '.side-tabs button[data-side="hand"]', help: "Hand tab" },
  { binds: ["t"], show: "T", do: "click", sel: '.side-tabs button[data-side="cats"]', help: "Cats tab" },
  { binds: ["b"], show: "B", do: "click", sel: '.side-tabs button[data-side="blockers"]', help: "Blockers tab" },
  { binds: ["g"], show: "G", do: "click", sel: '.side-tabs button[data-side="graphs"]', help: "Graphs tab" },
  { binds: ["x"], show: "X", do: "click", sel: '.side-tabs button[data-side="beta"]', help: "Experimental tab" },
  { binds: ["c"], show: "C (hold)", do: "unlocked",
    help: "Hold: the node's strategy from before it was locked (the kept copy; does nothing without one)" },
  { binds: ["?"], show: "?", do: "help", help: "Open / close the Keys panel" },
];

/** What pressing `key` does in the given context, as a plain descriptor, or null for nothing.
 *  ctx: {study: the Study view is visible, typing: focus is in an input/textarea/select/
 *  contenteditable, dialog: a dialog is open, helpOpen: the Keys panel is open, repeat, ctrl,
 *  alt, meta}. Returns {do} plus, per kind: {do:"action", n}, {do:"click", sel},
 *  {do:"back" | "escape" | "help" | "close-help" | "unlocked"}. */
export function actionFor(key, ctx = {}) {
  if (ctx.ctrl || ctx.alt || ctx.meta) return null;
  if (ctx.typing || ctx.dialog || ctx.study === false) return null;
  const k = key.length === 1 ? key.toLowerCase() : key;
  const entry = KEYS.find((t) => t.binds.some((b) => (b.length === 1 ? b.toLowerCase() : b) === k));
  if (!entry) return null;
  switch (entry.do) {
    case "back":
      return { do: "back" };
    case "escape":
      return ctx.helpOpen ? { do: "close-help" } : { do: "escape" };
    case "help":
      return { do: "help" };
    case "action":
      if (ctx.repeat) return null;   // a held key must not walk a whole line by itself
      return { do: "action", n: Number(k) };
    case "unlocked":
      return ctx.repeat ? null : { do: "unlocked" };
    case "click":
      return ctx.repeat ? null : { do: "click", sel: entry.sel };
    default:
      return null;
  }
}
