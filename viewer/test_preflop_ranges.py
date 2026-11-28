#!/usr/bin/env python3
"""Tests for viewer/preflop_ranges.py (#643): importing a PioSOLVER range folder into a range set, its
checks, and the library's preflop section. Made-up ranges in a temp dir; no solver needed.

Usage: python3 viewer/test_preflop_ranges.py
"""
import json
import os
import shutil
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import library as libm  # noqa: E402
import preflop_ranges as pr  # noqa: E402


def combos(text):
    return sum(pr.parse_range(text))


class PreflopRangesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pfr-")
        self.folder = os.path.join(self.tmp, "3max")
        # whole-range weights, as PioSOLVER folders have them: BTN's call of the 3-bet is part of its open
        files = {
            "BTN/BTN_2.5bb.txt": "AA:1.0,KK:1.0,QQ:0.5,AKs:1.0,22:0.0",
            "BTN/BTN_Fold.txt": "QQ:0.5,JJ:1.0,22:1.0",
            "SB/BTN_2.5bb_SB_10.0bb.txt": "AA:1.0,KK:0.0",
            "SB/BTN_2.5bb_SB_Fold.txt": "KK:1.0,QQ:1.0,JJ:1.0,AKs:1.0,22:1.0",
            "BB/BTN_2.5bb_BB_Call.txt": "KK,QQ,JJ",
            "BB/BTN_2.5bb_BB_Fold.txt": "AA,AKs,22",
            "BTN/vs_3bet/BTN_2.5bb_SB_10.0bb_BTN_Call.txt": "QQ:0.5,AKs:1.0",
            "BTN/vs_3bet/BTN_2.5bb_SB_10.0bb_BTN_AllIn.txt": "AA,KK",
            "BTN/vs_3bet/BTN_2.5bb_SB_10.0bb_BTN_Fold.txt": "",
        }
        for name, text in files.items():
            path = os.path.join(self.folder, *name.split("/"))
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_hands(self):
        self.assertEqual(len(pr.COMBOS), 1326)
        self.assertEqual(combos("AA"), 6)
        self.assertEqual(combos("AKs"), 4)
        self.assertEqual(combos("AKo"), 12)
        self.assertEqual(combos("AK"), 16)
        self.assertEqual(combos("AhKh,QQ:0.5"), 4)
        self.assertEqual(pr.compact_range("AA:1.0,KK:0.0,QQ:0.25"), "AA,QQ:0.25")
        self.assertEqual(pr.compact_range("QQ+,A2s-A4s,K9o+:0.5,AhKh"), "AA,KK,QQ,AhKh,A4s,A3s,A2s,KQo:0.5,KJo:0.5,KTo:0.5,K9o:0.5")
        self.assertEqual(combos("22+"), 78)
        self.assertEqual(combos("TT-77"), 24)
        self.assertEqual(combos("A2s+"), 48)
        for bad in ("AAs", "AX", "AA:2", "AhAh"):
            with self.assertRaises(pr.RangeSetError, msg=bad):
                pr.parse_range(bad)

    def test_actions(self):
        self.assertEqual([pr.pio_action(a) for a in ("Fold", "Call", "Check", "AllIn", "2.25bb", "10.0bb")],
                         ["F", "C", "X", "A", "R2.25", "R10"])
        self.assertEqual([pr.pio_action(a) for a in ("folds", "calls", "checks", "allin", "jams")], ["F", "C", "X", "A", "A"])
        with self.assertRaises(pr.RangeSetError):
            pr.pio_action("Raise")

    def test_import(self):
        data = pr.import_pio_folder(self.folder, "Test/3max")
        pr.check_range_set(data)
        self.assertEqual(data["seats"], ["BTN", "SB", "BB"])
        self.assertEqual(data["blinds"], {"SB": 0.5, "BB": 1.0})
        self.assertEqual(data["weights"], "range")
        nodes = {(tuple(n["line"]), n["actor"]): n for n in data["nodes"]}
        self.assertEqual(set(nodes), {((), "BTN"), (("BTN R2.5",), "SB"), (("BTN R2.5",), "BB"),
                                      (("BTN R2.5", "SB R10"), "BTN")})
        self.assertEqual(nodes[((), "BTN")]["actions"], {"R2.5": "AA,KK,QQ:0.5,AKs", "F": "QQ:0.5,JJ,22"})
        self.assertEqual(nodes[(("BTN R2.5", "SB R10"), "BTN")]["actions"]["F"], "")
        self.assertEqual(pr.mismatches(data), [])  # every decision adds up to the range before it

    def test_copies(self):
        # another seat's folder holding a copy of SB's 3-bet (what it faces): the same file once
        shutil.copy(os.path.join(self.folder, "SB", "BTN_2.5bb_SB_10.0bb.txt"), os.path.join(self.folder, "BB"))
        data = pr.import_pio_folder(self.folder)
        self.assertEqual(len(data["nodes"]), 4)
        # a copy that differs: the actor's own folder wins
        with open(os.path.join(self.folder, "BB", "BTN_2.5bb_SB_10.0bb.txt"), "w") as f:
            f.write("22")
        nodes = {(tuple(n["line"]), n["actor"]): n["actions"] for n in pr.import_pio_folder(self.folder)["nodes"]}
        self.assertEqual(nodes[(("BTN R2.5",), "SB")]["R10"], "AA")

    def test_missing_folds(self):
        # no fold files for the open or BB's response (as some folders have them): rebuilt from the rest
        for name in ("BTN/BTN_Fold.txt", "BB/BTN_2.5bb_BB_Fold.txt"):
            os.remove(os.path.join(self.folder, *name.split("/")))
        data = pr.import_pio_folder(self.folder)
        nodes = {(tuple(n["line"]), n["actor"]): n["actions"] for n in data["nodes"]}
        self.assertEqual(combos(nodes[((), "BTN")]["F"]), 1326 - combos("AA,KK,QQ:0.5,AKs"))
        self.assertEqual(combos(nodes[(("BTN R2.5",), "BB")]["F"]), 1326 - combos("KK,QQ,JJ"))
        self.assertEqual(pr.mismatches(data), [])

    def test_strategy_weights_and_mismatches(self):
        # BTN's response to the 3-bet as frequencies (each hand's add up to 1), not ranges
        for action, text in (("Call", "QQ:1.0,AKs:1.0"), ("AllIn", "AA,KK"), ("Fold", "JJ,22")):
            with open(os.path.join(self.folder, "BTN", "vs_3bet", f"BTN_2.5bb_SB_10.0bb_BTN_{action}.txt"), "w") as f:
                f.write(text)
        data = pr.import_pio_folder(self.folder)
        self.assertEqual(data["weights"], "strategy")
        self.assertEqual(data["name"], "3max")
        # a decision that does not add up is reported
        with open(os.path.join(self.folder, "BB", "BTN_2.5bb_BB_Fold.txt"), "w") as f:
            f.write("AA,AKs:0.5,22")
        bad = pr.mismatches(pr.import_pio_folder(self.folder))
        self.assertEqual([(n["actor"], n["line"]) for n, _ in bad], [("BB", ["BTN R2.5"])])

    def test_seats(self):
        with self.assertRaises(pr.RangeSetError):
            pr.import_pio_folder(self.folder, seats=["BTN", "BB"])
        data = pr.import_pio_folder(self.folder, seats=["BTN", "SB", "BB"], stack=40, blinds=(1, 2), ante=0.25)
        self.assertEqual((data["stack"], data["blinds"], data["ante"]), (40, {"SB": 1, "BB": 2}, 0.25))
        # heads-up: the first seat is the small blind, which goes by BTN
        hu = os.path.join(self.tmp, "hu")
        os.makedirs(hu)
        for name, text in (("SB_Call.txt", "22+"), ("SB_Fold.txt", ""), ("SB_Call_BB_Check.txt", "22+")):
            with open(os.path.join(hu, name), "w") as f:
                f.write(text)
        data = pr.import_pio_folder(hu)
        self.assertEqual((data["seats"], data["blinds"]), (["BTN", "BB"], {"BTN": 0.5, "BB": 1.0}))
        self.assertEqual({(tuple(n["line"]), n["actor"]) for n in data["nodes"]}, {((), "BTN"), (("BTN C",), "BB")})

    def test_errors(self):
        with self.assertRaises(pr.RangeSetError):
            pr.import_pio_folder(os.path.join(self.tmp, "nowhere"))
        with open(os.path.join(self.folder, "BTN_2.5bb_SB.txt"), "w") as f:
            f.write("AA")
        with self.assertRaises(pr.RangeSetError):
            pr.import_pio_folder(self.folder)
        good = pr.import_pio_folder(os.path.join(self.folder, "BTN", "vs_3bet"), seats=["BTN", "SB", "BB"])
        for broken in ({**good, "kind": "x"}, {**good, "seats": ["BTN"]}, {**good, "weights": "x"},
                       {**good, "nodes": [{"line": ["BTN Z"], "actor": "BTN", "actions": {"F": ""}}]},
                       {**good, "nodes": [{"line": [], "actor": "UTG", "actions": {"F": ""}}]}):
            with self.assertRaises(pr.RangeSetError):
                pr.check_range_set(broken)

    def test_pot_folders(self):
        # heads-up ranges by pot type: BTN opens (IP), BB calls or 3-bets, BTN calls the 3-bet or 4-bets
        pots = os.path.join(self.tmp, "hu-pots")
        for pot, oop, ip in (("SRP", "KK,QQ,JJ", "AA,KK,QQ,JJ,TT,AKs"), ("3BP", "AA,AKs", "KK,QQ"),
                             ("4BP", "AA", "AKs:0.5")):
            os.makedirs(os.path.join(pots, pot))
            for side, text in (("OOP", oop), ("IP", ip)):
                with open(os.path.join(pots, pot, f"{side}.txt"), "w") as f:
                    f.write(text)
        with self.assertRaises(pr.RangeSetError):
            pr.import_pot_folder(pots, [2.5, 10])
        data = pr.check_range_set(pr.import_pot_folder(pots, [2.5, 10, 25], name="Heads-up/100bb/test"))
        self.assertEqual((data["seats"], data["weights"]), (["BTN", "BB"], "range"))
        nodes = {(tuple(n["line"]), n["actor"]): n["actions"] for n in data["nodes"]}
        self.assertEqual(nodes[((), "BTN")]["R2.5"], "AA,KK,QQ,JJ,TT,AKs")
        self.assertEqual(combos(nodes[((), "BTN")]["F"]), 1326 - combos("AA,KK,QQ,JJ,TT,AKs"))  # the rest folds
        self.assertEqual(nodes[(("BTN R2.5",), "BB")]["C"], "KK,QQ,JJ")
        self.assertEqual(nodes[(("BTN R2.5",), "BB")]["R10"], "AA,AKs")
        sb3 = nodes[(("BTN R2.5", "BB R10"), "BTN")]
        self.assertEqual((sb3["C"], sb3["R25"]), ("KK,QQ", "AKs:0.5"))
        self.assertEqual(sb3["F"], "AA,JJ,TT,AKs:0.5")  # the open range less the call and the 4-bet
        bb4 = nodes[(("BTN R2.5", "BB R10", "BTN R25"), "BB")]
        self.assertEqual((bb4["C"], bb4["F"]), ("AA", "AKs"))  # no 5-bet pot: call or fold
        self.assertEqual(len(data["nodes"]), 4)
        self.assertEqual(pr.mismatches(data), [])

    def test_pot_files_side_by_side(self):
        # "SRP OOP.txt" ... in one folder whose name gives the sizes; the last raise is all-in
        pots = os.path.join(self.tmp, "2.5_11_100")
        os.makedirs(pots)
        for pot, oop, ip in (("SRP", "KK,QQ", "AA,KK,QQ,JJ"), ("3BP", "AA", "KK"), ("4BP", "AA", "KK")):
            for side, text in (("OOP", oop), ("IP", ip)):
                with open(os.path.join(pots, f"{pot} {side}.txt"), "w") as f:
                    f.write(text)
        self.assertEqual(pr.sizes_from_name(pots), [2.5, 11, 100])
        self.assertEqual(pr.sizes_from_name(os.path.join(self.tmp, "GTOW_2.25_10.1_22.7_100")), [2.25, 10.1, 22.7, 100])
        data = pr.check_range_set(pr.import_pot_folder(pots))
        nodes = {(tuple(n["line"]), n["actor"]): n["actions"] for n in data["nodes"]}
        self.assertEqual(sorted(nodes[(("BTN R2.5", "BB R11"), "BTN")]), ["A", "C", "F"])  # the 4-bet is all-in
        self.assertEqual(sorted(nodes[(("BTN R2.5", "BB R11", "BTN A"), "BB")]), ["C", "F"])  # no raise over it
        with self.assertRaises(pr.RangeSetError):
            pr.import_pot_folder(self.folder)  # no sizes in the name

    def test_cli_and_library(self):
        lib_root = os.path.join(self.tmp, "library")
        pr.main(["import", self.folder, "--name", "Tests/3max", "--library", lib_root])
        lib = libm.Library(lib_root)
        self.assertEqual([e["name"] for e in lib.list("preflop")], ["Tests/3max"])
        data = lib.get("preflop", "Tests/3max")
        self.assertEqual(data["seats"], ["BTN", "SB", "BB"])
        lib.save("preflop", "Tests/copy", data)
        self.assertEqual(lib.get("preflop", "Tests/copy")["nodes"], data["nodes"])
        with self.assertRaises(libm.LibraryError):
            lib.save("preflop", "Tests/bad", {"kind": "preflop_ranges"})
        with open(os.path.join(lib_root, "preflop", "Tests", "broken.json"), "w") as f:
            f.write("{")
        with self.assertRaises(libm.LibraryError):
            lib.get("preflop", "Tests/broken")
        out = os.path.join(self.tmp, "set.json")
        pr.main(["import", self.folder, "--out", out])
        with open(out) as f:
            self.assertEqual(json.load(f)["kind"], "preflop_ranges")


if __name__ == "__main__":
    unittest.main()
