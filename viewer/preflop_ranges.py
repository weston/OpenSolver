#!/usr/bin/env python3
"""Preflop range sets (#643): solved preflop strategies the Build tab picks postflop spots from.

A range set is one JSON object:

    {"schema": 1, "kind": "preflop_ranges", "name": "...", "source": "...",
     "seats": ["UTG", "MP", "CO", "BTN", "SB", "BB"],      preflop action order
     "blinds": {"SB": 0.5, "BB": 1}, "ante": 0, "stack": 100,   big blinds
     "weights": "range", "rake": {"percent": 5, "cap": 2.5},   optional: what the ranges were solved for
     "nodes": [{"line": ["CO R2.25", "BB R9.25"], "actor": "CO",
                "actions": {"C": "<range>", "R20.25": "<range>", "A": "<range>", "F": "<range>"}}, ...]}

Each node is one player's decision: `line` is the actions before it, `actor` the player deciding and
`actions` a weight for each hand and action, in the solver's range syntax (hand classes or combos, a
missing hand 0). With "weights": "range" (as PioSOLVER range folders have them) each action's weights
are the player's whole range after taking it, their earlier actions included: a player's range at the
end of a line is the weights of their last action. With "weights": "strategy" they are the frequency of
the action at this decision alone, and a player's range is the product of theirs along the line.
Actions are F (fold), X (check), C (call; a limp when it only
matches the big blind), A (all-in) and R<n> (raise or open to n big blinds in all). A line lists every
action except a player's first one when it is a fold, as PioSOLVER range folders name their files:
`CO R2.25, BB C` is UTG and MP folding, CO opening, BTN and SB folding and BB calling.

`import_pio_folder` reads a PioSOLVER range folder: one file per action, named by its line
(`CO_2.25bb_BB_9.25bb_CO_Call.txt`: the frequencies of CO's call), in any subfolders.

`import_pot_folder` reads a heads-up folder per pot type instead (SRP/OOP.txt, SRP/IP.txt, 3BP/...: the
ranges on the flop), given each raise's size.

The library keeps sets as <game>/<stack depth>/<name> ("Heads-up/100bb/500NL Rake", "6-max/100bb/..."):
the Tree tab picks them by those.

    python3 viewer/preflop_ranges.py import <folder> --name "6-max/100bb/My ranges" [--stack 100]
        [--seats UTG,MP,CO,BTN,SB,BB] [--blinds 0.5,1] [--ante 0] [--library DIR] [--out FILE]
    python3 viewer/preflop_ranges.py import-pots <folder> --sizes 2.5,10,25,50 --name "Heads-up/100bb/My ranges"
"""

import argparse
import json
import os
import re
import sys

SCHEMA = 1
KIND = "preflop_ranges"
RANKS = "23456789TJQKA"
SUITS = "cdhs"
# Seat orders (preflop action order) the importer recognizes; others are given with --seats.
KNOWN_SEATS = [
    ["SB", "BB"], ["BTN", "BB"],
    ["BTN", "SB", "BB"],
    ["CO", "BTN", "SB", "BB"],
    ["HJ", "CO", "BTN", "SB", "BB"],
    ["UTG", "MP", "CO", "BTN", "SB", "BB"], ["LJ", "HJ", "CO", "BTN", "SB", "BB"],
    ["UTG", "HJ", "CO", "BTN", "SB", "BB"],
    ["UTG", "UTG1", "MP", "HJ", "CO", "BTN", "SB", "BB"],
    ["UTG", "UTG1", "UTG2", "LJ", "HJ", "CO", "BTN", "SB", "BB"],
    ["UTG", "UTG1", "MP", "MP1", "HJ", "CO", "BTN", "SB", "BB"],
    ["UTG", "UTG1", "UTG2", "MP", "HJ", "CO", "BTN", "SB", "BB"],
    ["EP", "EP1", "MP", "MP1", "HJ", "CO", "BTN", "SB", "BB"],
]


class RangeSetError(ValueError):
    pass


# ----------------------------------------------------------------------------- hands

def _combos():
    """The 1326 combos as (high card, low card), card = rank * 4 + suit, in the solver's order."""
    return [(hi, lo) for hi in range(1, 52) for lo in range(hi)]


COMBOS = _combos()
COMBO_INDEX = {c: i for i, c in enumerate(COMBOS)}


def _card(text):
    if len(text) != 2 or text[0] not in RANKS or text[1] not in SUITS:
        raise RangeSetError(f"bad card {text!r}")
    return RANKS.index(text[0]) * 4 + SUITS.index(text[1])


def hand_combos(token):
    """The combo indices of a hand class (AA, AKs, AKo, AK) or a combo (AhKs)."""
    t = token.strip()
    if len(t) == 4:
        a, b = _card(t[:2]), _card(t[2:])
        if a == b:
            raise RangeSetError(f"bad combo {token!r}")
        return [COMBO_INDEX[(max(a, b), min(a, b))]]
    if len(t) not in (2, 3) or t[0] not in RANKS or t[1] not in RANKS:
        raise RangeSetError(f"bad hand {token!r}")
    r1, r2 = RANKS.index(t[0]), RANKS.index(t[1])
    kind = t[2] if len(t) == 3 else ""
    if kind not in ("", "s", "o") or (r1 == r2 and kind):
        raise RangeSetError(f"bad hand {token!r}")
    out = []
    for s1 in range(4):
        for s2 in range(4):
            a, b = r1 * 4 + s1, r2 * 4 + s2
            if a == b or (r1 == r2 and a < b):
                continue
            if (kind == "s" and s1 != s2) or (kind == "o" and s1 == s2):
                continue
            out.append(COMBO_INDEX[(max(a, b), min(a, b))])
    return out


def _class(text):
    """(high rank, low rank, kind "" / "s" / "o") of a hand class, ranks 0 (deuce) to 12 (ace); None if not one."""
    if len(text) not in (2, 3) or text[0] not in RANKS or text[1] not in RANKS:
        return None
    a, b = RANKS.index(text[0]), RANKS.index(text[1])
    kind = text[2] if len(text) == 3 else ""
    if kind not in ("", "s", "o") or (a == b and kind):
        return None
    return max(a, b), min(a, b), kind


def _class_name(hi, lo, kind):
    return RANKS[hi] + RANKS[lo] + ("" if hi == lo else kind)


def _item_hands(body):
    """The hands of one range item: a combo, a class, or the solver's 22+ / A2s+ / TT-77 / A5s-A2s forms."""
    if len(body) == 4 and body[1] in SUITS and body[3] in SUITS:
        return [body]
    if "-" in body:
        x, y = (_class(p) for p in body.split("-", 1))
        if not x or not y or x[2] != y[2]:
            raise RangeSetError(f"bad dash range {body!r}")
        if x[0] == x[1] and y[0] == y[1]:
            return [_class_name(r, r, "") for r in range(min(x[0], y[0]), max(x[0], y[0]) + 1)]
        if x[0] != y[0]:
            raise RangeSetError(f"dash range with two high ranks {body!r}")
        return [_class_name(x[0], r, x[2]) for r in range(min(x[1], y[1]), max(x[1], y[1]) + 1)]
    if body.endswith("+"):
        c = _class(body[:-1])
        if not c:
            raise RangeSetError(f"bad hand {body!r}")
        if c[0] == c[1]:
            return [_class_name(r, r, "") for r in range(c[0], 13)]
        return [_class_name(c[0], r, c[2]) for r in range(c[1], c[0])]
    return [body]


def parse_range(text):
    """Range text (the solver's syntax: hands, combos and their ranges, optional :weight, comma separated;
    later items override earlier ones) as 1326 weights."""
    w = [0.0] * len(COMBOS)
    for item in text.replace("\n", ",").split(","):
        item = item.strip()
        if not item:
            continue
        body, _, weight = item.partition(":")
        try:
            v = float(weight) if weight.strip() else 1.0
        except ValueError:
            raise RangeSetError(f"bad weight in {item!r}") from None
        if not 0 <= v <= 1.0000001:
            raise RangeSetError(f"weight out of 0..1 in {item!r}")
        for hand in _item_hands(body.strip()):
            for c in hand_combos(hand):
                w[c] = min(v, 1.0)
    return w


# pairs, then suited, then offsuit hands, each strongest first (as the viewer's formatRange writes them)
CLASSES = [_class_name(hi, lo, k) for k in ("", "s", "o") for hi in range(12, -1, -1) for lo in range(hi, -1, -1)
           if (hi == lo) == (k == "")]
CLASS_COMBOS = {c: hand_combos(c) for c in CLASSES}


def format_range(w):
    """1326 weights as range text: a class where its combos agree, else its combos; zeros left out,
    weights of 1 bare and others to 4 decimals."""
    def item(name, v):
        return name if v >= 1 else f"{name}:{round(v, 4):g}"
    out = []
    for cls in CLASSES:
        vals = [w[i] for i in CLASS_COMBOS[cls]]
        if all(v == vals[0] for v in vals):
            if vals[0] > 0:
                out.append(item(cls, vals[0]))
            continue
        for i in CLASS_COMBOS[cls]:
            if w[i] > 0:
                hi, lo = COMBOS[i]
                out.append(item(RANKS[hi // 4] + SUITS[hi % 4] + RANKS[lo // 4] + SUITS[lo % 4], w[i]))
    return ",".join(out)


def compact_range(text):
    """The same range in the shortest plain form (format_range of its weights)."""
    return format_range(parse_range(text))


# ----------------------------------------------------------------------------- actions

ACTION_RE = re.compile(r"^(F|X|C|A|R\d+(?:\.\d+)?)$")


def pio_action(token):
    """A PioSOLVER file name's action word as F / X / C / A / R<bb>."""
    low = token.lower()
    if low in ("fold", "folds"):
        return "F"
    if low in ("call", "calls", "limp", "limps"):
        return "C"
    if low in ("check", "checks"):
        return "X"
    if low in ("allin", "all-in", "shove", "shoves", "jam", "jams"):
        return "A"
    m = re.fullmatch(r"(\d+(?:\.\d+)?)bb", low)
    if m:
        return f"R{float(m.group(1)):g}"
    raise RangeSetError(f"unknown action {token!r}")


def _seat_order(seen, seats=None):
    if seats:
        missing = sorted(set(seen) - set(seats))
        if missing:
            raise RangeSetError(f"seats {', '.join(missing)} are not in --seats")
        return list(seats)
    for order in KNOWN_SEATS:
        if set(seen) <= set(order) and len(set(seen)) == len(order):
            return order
    for order in KNOWN_SEATS:  # a set that never shows some seat (none of its files is theirs)
        if set(seen) <= set(order):
            return order
    raise RangeSetError(f"unknown seats {sorted(set(seen))}: give their preflop order with --seats")


def import_pio_folder(folder, name=None, stack=100.0, seats=None, blinds=(0.5, 1.0), ante=0.0):
    """A range set from a PioSOLVER range folder (every .txt below it)."""
    if not os.path.isdir(folder):
        raise RangeSetError(f"no folder {folder}")
    by_node = {}
    owner = {}  # (line, actor, action) -> whether its file was in the actor's own folder
    seen = []
    differing = []
    for dirpath, _, files in os.walk(folder):
        for f in sorted(files):
            if not f.lower().endswith(".txt"):
                continue
            words = f[:-4].split("_")
            if len(words) % 2:
                raise RangeSetError(f"{f}: not seat_action pairs")
            steps = [(words[i], pio_action(words[i + 1])) for i in range(0, len(words), 2)]
            for s, _ in steps:
                if s not in seen:
                    seen.append(s)
            with open(os.path.join(dirpath, f), encoding="utf-8-sig") as fh:
                text = fh.read().strip()
            try:
                compact = compact_range(text)
            except RangeSetError as e:
                raise RangeSetError(f"{f}: {e}") from None
            line = tuple(f"{s} {a}" for s, a in steps[:-1])
            actor, action = steps[-1]
            node = by_node.setdefault((line, actor), {})
            # a folder may hold copies of other seats' files (what its seat faces): the same file twice is
            # one; two that differ keep the one in the actor's own folder (<folder>/<seat>/...)
            top = os.path.relpath(dirpath, folder).replace(os.sep, "/").split("/")[0]
            mine = top == actor
            if action in node:
                if node[action] != compact:
                    differing.append(f)
                    if not mine or owner[(line, actor, action)]:
                        continue
                elif not mine or owner[(line, actor, action)]:
                    continue
            node[action] = compact
            owner[(line, actor, action)] = mine
    if not by_node:
        raise RangeSetError(f"no range files in {folder}")
    if differing:
        print(f"  {len(differing)} files have a copy in another seat's folder that differs (that seat's own view, as some "
              f"folders keep them); the one in the actor's folder kept: "
              f"{', '.join(sorted(set(differing))[:5])}{' ...' if len(set(differing)) > 5 else ''}", file=sys.stderr)
    order = _seat_order(seen, seats)
    if order == ["SB", "BB"]:  # heads-up the small blind is the button, and goes by BTN
        order = ["BTN", "BB"]
        rename = lambda s: "BTN" if s == "SB" else s
        by_node = {(tuple(" ".join([rename(st.split(" ")[0]), st.split(" ")[1]]) for st in line), rename(actor)): acts
                   for (line, actor), acts in by_node.items()}
    if len(order) < 2:
        raise RangeSetError("a range set needs two seats or more")
    sb, bb = blinds
    blind_seats = {order[0]: sb, order[1]: bb} if len(order) == 2 else {order[-2]: sb, order[-1]: bb}
    nodes = [{"line": list(line), "actor": actor, "actions": actions}
             for (line, actor), actions in sorted(by_node.items(), key=lambda kv: (len(kv[0][0]), kv[0]))]
    data = {"schema": SCHEMA, "kind": KIND, "name": name or os.path.basename(os.path.normpath(folder)),
            "source": os.path.abspath(folder), "seats": order, "blinds": blind_seats, "ante": ante,
            "stack": stack, "weights": "strategy", "nodes": nodes}
    data["weights"] = detect_weights(data)
    fill_folds(data)
    return data


def fill_folds(data):
    """Decisions with no fold file (some folders leave out the folds of opens and of the calls of an open):
    the fold is what the actor had before (their range, or every hand at their first decision; with
    "strategy" weights every hand) less what the other actions take. Not for a big blind facing only
    limps, who checks."""
    nodes = {(tuple(n["line"]), n["actor"]): n for n in data["nodes"]}
    bb = data["seats"][-1]
    for n in data["nodes"]:
        if "F" in n["actions"] or "X" in n["actions"]:
            continue
        raised = any(step.split(" ")[1][0] in "RA" for step in n["line"])
        if n["actor"] == bb and not raised:
            continue
        prev = _previous(nodes, n["line"], n["actor"])
        before = parse_range(prev[0]["actions"][prev[1]]) if data["weights"] == "range" and prev else [1.0] * len(COMBOS)
        taken = _sums(n)
        n["actions"]["F"] = format_range([max(0.0, b - t) for b, t in zip(before, taken)])


POT_TYPES = ["SRP", "3BP", "4BP", "5BP", "6BP"]


def sizes_from_name(folder):
    """Raise sizes a folder's name gives, as `2.5_11_25_100` or `GTOW_2.25_10.1_22.7_100` does; else None."""
    nums = [w for w in os.path.basename(os.path.normpath(folder)).split("_") if re.fullmatch(r"\d+(\.\d+)?", w)]
    return [float(w) for w in nums] if len(nums) >= 2 else None


def import_pot_folder(folder, sizes=None, name=None, stack=100.0, seats=("BTN", "BB"), blinds=(0.5, 1.0), ante=0.0):
    """A heads-up range set from the two players' ranges on the flop for each pot type (SRP, 3BP, 4BP, ...):
    <pot>/OOP.txt and <pot>/IP.txt, or "<pot> OOP.txt" and "<pot> IP.txt". The preflop decisions behind
    them: the button (the small blind) opens, the big blind 3-bets, and so on, each raise to `sizes[k]` big
    blinds (by default from the folder's name; one of the whole stack is an all-in); a decision calls with
    the range of the pot its call makes, raises with the next pot's, and folds what the player had before
    and keeps in neither."""
    sizes = sizes or sizes_from_name(folder)
    if not sizes:
        raise RangeSetError(f"give the raise sizes: the folder's name ({os.path.basename(os.path.normpath(folder))}) has none")
    levels = []
    for pot in POT_TYPES:
        files = [os.path.join(folder, pot, f"{side}.txt") for side in ("OOP", "IP")]
        if not all(os.path.isfile(f) for f in files):
            files = [os.path.join(folder, f"{pot} {side}.txt") for side in ("OOP", "IP")]
        if not all(os.path.isfile(f) for f in files):
            break
        with open(files[0], encoding="utf-8-sig") as f0, open(files[1], encoding="utf-8-sig") as f1:
            try:
                levels.append((pot, parse_range(f0.read()), parse_range(f1.read())))
            except RangeSetError as e:
                raise RangeSetError(f"{pot}: {e}") from None
    if not levels:
        raise RangeSetError(f"no SRP/OOP.txt and SRP/IP.txt in {folder}")
    if len(sizes) < len(levels):
        raise RangeSetError(f"{len(levels)} pot types ({', '.join(p for p, _, _ in levels)}) need {len(levels)} raise sizes")
    sb, bb = seats
    side = lambda seat, k: levels[k][2] if seat == sb else levels[k][1]  # IP is the small blind (the button)
    raise_to = lambda k: "A" if sizes[k] >= stack else f"R{sizes[k]:g}"
    ones = [1.0] * len(COMBOS)
    nodes = []
    for j in range(len(levels) + 1):  # decision j faces raise j (none at j = 0)
        actor = sb if j % 2 == 0 else bb
        line = [f"{sb if i % 2 == 0 else bb} {raise_to(i)}" for i in range(j)]
        actions = {}
        if j > 0:
            actions["C"] = side(actor, j - 1)
        if j < len(levels) and not (j and raise_to(j - 1) == "A"):  # no raise over an all-in
            actions[raise_to(j)] = side(actor, j)
        before = ones if j < 2 else side(actor, j - 2)
        actions["F"] = [max(0.0, b - sum(a[i] for a in actions.values())) for i, b in enumerate(before)]
        nodes.append({"line": line, "actor": actor, "actions": {a: format_range(w) for a, w in actions.items()}})
    return {"schema": SCHEMA, "kind": KIND, "name": name or os.path.basename(os.path.normpath(folder)),
            "source": os.path.abspath(folder), "seats": [sb, bb], "blinds": {sb: blinds[0], bb: blinds[1]},
            "ante": ante, "stack": stack, "weights": "range", "nodes": nodes}


# ----------------------------------------------------------------------------- checks

def _previous(nodes, line, actor):
    """The actor's own last action before this decision: (node, action), or None at their first."""
    for i in range(len(line) - 1, -1, -1):
        seat, action = line[i].split(" ")
        if seat == actor:
            node = nodes.get((tuple(line[:i]), seat))
            return (node, action) if node and action in node["actions"] else None
    return None


def _sums(node):
    sums = [0.0] * len(COMBOS)
    for text in node["actions"].values():
        for i, v in enumerate(parse_range(text)):
            sums[i] += v
    return sums


def mismatches(data, weights=None, tolerance=0.03):
    """Decisions whose actions' weights do not add up to the actor's range before it (weights "range")
    or to 1 (weights "strategy", and every first decision) for some hand: [(node, largest difference)]."""
    weights = weights or data.get("weights", "strategy")
    nodes = {(tuple(n["line"]), n["actor"]): n for n in data["nodes"]}
    out = []
    for n in data["nodes"]:
        sums = _sums(n)
        prev = _previous(nodes, n["line"], n["actor"])
        if weights == "range" and prev:
            before = parse_range(prev[0]["actions"][prev[1]])
        else:  # frequencies add up to 1, except for hands the decision leaves out (0 for every action)
            before = [1.0 if s > 0 else 0.0 for s in sums]
        worst = max((abs(s - b) for s, b in zip(sums, before)), default=0)
        if worst > tolerance:
            out.append((n, worst))
    return out


def detect_weights(data):
    """"range" when the later decisions add up to the actor's range before them, else "strategy"."""
    later = [n for n in data["nodes"] if any(step.split(" ")[0] == n["actor"] for step in n["line"])]
    if not later:
        return "strategy"
    bad = {id(n) for n, _ in mismatches(data, "range")}
    return "range" if sum(id(n) not in bad for n in later) > len(later) / 2 else "strategy"

def check_range_set(data):
    """Shape problems as exceptions; returns the set."""
    if not isinstance(data, dict) or data.get("kind") != KIND:
        raise RangeSetError("not a preflop range set")
    if data.get("schema") != SCHEMA:
        raise RangeSetError(f"unsupported range set schema {data.get('schema')!r}")
    seats = data.get("seats")
    if not isinstance(seats, list) or len(seats) < 2 or not all(isinstance(s, str) and s for s in seats) \
            or len(set(seats)) != len(seats):
        raise RangeSetError("seats must be two or more distinct names")
    blinds = data.get("blinds")
    if not isinstance(blinds, dict) or not all(s in seats and isinstance(v, (int, float)) and v >= 0
                                                for s, v in blinds.items()):
        raise RangeSetError("blinds must map seats to amounts")
    for key in ("stack", "ante"):
        if not isinstance(data.get(key, 0), (int, float)) or data.get(key, 0) < 0:
            raise RangeSetError(f"{key} must be a number")
    if not data.get("stack"):
        raise RangeSetError("stack must be positive")
    if data.get("weights") not in ("range", "strategy"):
        raise RangeSetError('weights must be "range" or "strategy"')
    nodes = data.get("nodes")
    if not isinstance(nodes, list) or not nodes:
        raise RangeSetError("nodes must be a non-empty list")
    for n in nodes:
        if not isinstance(n, dict) or n.get("actor") not in seats or not isinstance(n.get("line"), list) \
                or not isinstance(n.get("actions"), dict) or not n["actions"]:
            raise RangeSetError("each node needs a line, an actor among the seats and actions")
        for step in n["line"]:
            parts = step.split(" ") if isinstance(step, str) else []
            if len(parts) != 2 or parts[0] not in seats or not ACTION_RE.match(parts[1]):
                raise RangeSetError(f"bad line step {step!r}")
        for action, text in n["actions"].items():
            if not ACTION_RE.match(action) or not isinstance(text, str):
                raise RangeSetError(f"bad action {action!r}")
    return data


def describe(data):
    return (f"{data['name']}: {len(data['seats'])} seats ({' '.join(data['seats'])}), {data['stack']:g}bb, "
            f"{len(data['nodes'])} decisions, {sum(len(n['actions']) for n in data['nodes'])} actions, "
            f"weights as {'whole ranges' if data['weights'] == 'range' else 'frequencies at each decision'}")


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    imp = sub.add_parser("import", help="import a PioSOLVER range folder")
    imp.add_argument("folder")
    imp.add_argument("--name", help="the range set's library name, / for folders (default: the folder's name)")
    imp.add_argument("--stack", type=float, default=100.0, help="stack in big blinds (default 100)")
    imp.add_argument("--seats", help="seats in preflop action order, comma separated (default: recognized from the files)")
    imp.add_argument("--blinds", default="0.5,1", help="small and big blind in big blinds (default 0.5,1)")
    imp.add_argument("--ante", type=float, default=0.0, help="each seat's ante in big blinds (default 0)")
    imp.add_argument("--library", default=os.path.expanduser("~/.wsolver/library"), help="library root")
    imp.add_argument("--out", help="write the JSON here instead of into the library")
    imp.add_argument("--rake", help="the rake the ranges were solved for: percent and cap in big blinds (5,2.5)")
    pots = sub.add_parser("import-pots", help="import a heads-up folder per pot type (SRP/OOP.txt, SRP/IP.txt, 3BP/...)")
    pots.add_argument("folder")
    pots.add_argument("--sizes", help="each raise in big blinds in all: open, 3-bet, 4-bet, ... (2.5,10,25,100; "
                                    "default: from the folder's name, as 2.5_11_25_100)")
    for flag in ("--name", "--stack", "--blinds", "--ante", "--library", "--out", "--rake"):
        pots._add_action(next(x for x in imp._actions if flag in x.option_strings))
    a = p.parse_args(argv)
    blinds = tuple(float(x) for x in a.blinds.split(","))
    if a.cmd == "import-pots":
        sizes = [float(x) for x in a.sizes.split(",")] if a.sizes else None
        data = import_pot_folder(a.folder, sizes, a.name, a.stack, blinds=blinds, ante=a.ante)
    else:
        data = import_pio_folder(a.folder, a.name, a.stack, a.seats.split(",") if a.seats else None, blinds, a.ante)
    if a.rake:
        pct, cap = (float(x) for x in a.rake.split(","))
        data["rake"] = {"percent": pct, "cap": cap}
    check_range_set(data)
    print(describe(data))
    problems = mismatches(data)
    if problems:
        print(f"  {len(problems)} decisions whose actions do not add up to the range before them (by up to "
              f"{max(w for _, w in problems):.2f} for a hand), as the files have them:")
    for n, worst in problems[:5]:
        print(f"    {n['actor']} after {', '.join(n['line']) or 'nothing'} (off by {worst:.2f})")
    out = a.out or os.path.join(a.library, "preflop", *(data["name"].split("/"))) + ".json"
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "w", encoding="utf-8") as f:
        json.dump(data, f, separators=(",", ":"))
        f.write("\n")
    print(f"wrote {out} ({os.path.getsize(out) // 1024} KB)")


if __name__ == "__main__":
    sys.exit(main())
