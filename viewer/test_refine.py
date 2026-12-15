#!/usr/bin/env python3
"""Tests for viewer/refine.py (fast preview: street refines while the main solve runs).

Usage: python3 viewer/test_refine.py [path-to-solver]

Unit tests for the id helpers, then integration tests against the real solver on the small
tree of viewer/test_resolve.py:
- a refine pauses the running main solve, re-solves the turn subtree, and resumes the main
  solve;
- browse requests inside the refined subtree come from it, with ids in main-tree terms;
- requests above it come from the main tree;
- Stop during a refine keeps the main solve stopped;
- a refine rebuilds with the sizes the tree was built with, not the client's current form;
- a rebuild drops the refined subtree;
- once the main solve meets its target, the overlay is off;
- a fresh solve with fast preview reports the progress line's numbers.
"""
import json
import os
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
from http.server import ThreadingHTTPServer
from unittest.mock import patch

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "tools"))

import server as vsrv  # noqa: E402
import library as vlib  # noqa: E402
import refine as vrefine  # noqa: E402
from test_resolve import CFG, kill_solver  # noqa: E402

SOLVER = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") \
    else os.path.join(REPO, "solver")
TURN = "r:0:c:c:Kd"   # first decision after a turn card, below flop check-check


class IdHelpersTest(unittest.TestCase):
    def test_street_root(self):
        self.assertEqual(vrefine.street_root("r:0"), (None, None))
        self.assertEqual(vrefine.street_root("r:0:c:b30"), (None, None))
        self.assertEqual(vrefine.street_root("r:0:c:c:Kd"), ("r:0:c:c:Kd", []))
        self.assertEqual(vrefine.street_root("r:0:b30:c:Kd:c:b60:c:7s"),
                         ("r:0:b30:c:Kd", ["c", "b60", "c", "7s"]))

    def test_rewrite_ids(self):
        d = {"node": {"id": "r:0:c", "type": "IP_DEC"},
             "children": [{"id": "r:0:c:b60"}, {"id": "r:0:c:c"}], "other": "r:0:x"}
        vrefine._rewrite_ids(d, "r:0", "r:0:c:c:Kd")
        self.assertEqual(d["node"]["id"], "r:0:c:c:Kd:c")
        self.assertEqual([k["id"] for k in d["children"]], ["r:0:c:c:Kd:c:b60", "r:0:c:c:Kd:c:c"])
        self.assertEqual(d["other"], "r:0:x")   # only "id" fields


class RefineIntegrationTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.main = vsrv.Solver(SOLVER)
        cls.mgr = vrefine.RefineManager(cls.main, vsrv.Solver, SOLVER)
        vsrv.set_refiner(cls.mgr)
        cls.http = ThreadingHTTPServer(("127.0.0.1", 0), vsrv.Handler)
        cls.http.solver = cls.main
        cls.http.library = vlib.Library(tempfile.mkdtemp(prefix="wsolver-test-library-"))
        cls.http.daemon_threads = True
        threading.Thread(target=cls.http.serve_forever, daemon=True).start()
        cls.base = f"http://127.0.0.1:{cls.http.server_port}"
        st, d = cls.req("/api/generate", "POST", CFG)
        assert st == 200, d

    @classmethod
    def tearDownClass(cls):
        vsrv.set_refiner(None)
        cls.http.shutdown()
        cls.http.server_close()
        for s in (cls.main, cls.mgr.rsolver):
            kill_solver(s)

    @classmethod
    def req(cls, path, method="GET", body=None):
        data = json.dumps(body if body is not None else {}).encode() if method == "POST" else None
        r = urllib.request.Request(cls.base + path, data=data, method=method,
                                   headers={"Content-Type": "application/json"} if data else {})
        try:
            with urllib.request.urlopen(r, timeout=300) as f:
                return f.status, json.loads(f.read())
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read())

    def test_preview_during_an_open_solve(self):
        self.assertEqual(self.req("/api/build", "POST")[0], 200)
        st, d = self.req("/api/solve", "POST", {"accuracy": 0, "preview": True})
        self.assertEqual(st, 200, d)
        try:
            # No target means no progress line. Attach one just for this check so the
            # solver keeps running past the hand-off, even if the first poll is late.
            self.assertNotIn("preview", d)
            st, p = self.req("/api/progress")
            self.assertEqual(st, 200, p)
            self.assertNotIn("preview", p)
            with patch.object(vsrv, "_preview", (0.2, None, None)):
                deadline = time.monotonic() + 120
                while True:
                    # The browse lease needs polls at two different solver reports.
                    with self.main.progress_cv:
                        seen = len(self.main.series)
                        ready = self.main.progress_cv.wait_for(
                            lambda: len(self.main.series) > seen or self.main.dead,
                            timeout=deadline - time.monotonic())
                    self.assertTrue(ready, "no new progress report")
                    st, p = self.req("/api/progress")
                    self.assertEqual(st, 200, p)
                    self.assertTrue(p["solving"])
                    pg = p["preview"]
                    self.assertEqual(pg["target"], 0.2)
                    self.assertAlmostEqual(pg["preview_at"], vrefine.PREVIEW_FACTOR * 0.2)
                    self.assertIsNotNone(pg["explo"])
                    self.assertEqual(pg["early"], pg["explo"] <= pg["preview_at"])
                    if pg["early"] and self.main.iter_seconds is not None:
                        break
                self.assertGreater(self.main.iter_seconds, 0)
        finally:
            self.req("/api/stop", "POST")
            self.main.cmd("wait_for_solver")

    def test_preview_follows_the_main_solve(self):
        self.assertEqual(self.req("/api/build", "POST")[0], 200)
        st, d = self.req("/api/solve", "POST", {"accuracy": 0.2, "preview": True})
        self.assertEqual(st, 200, d)
        self.assertTrue(d["preview"])
        # A client can miss every intermediate report on a fast solve (#763).
        self.main.cmd("wait_for_solver", timeout=600)
        st, p = self.req("/api/progress")
        self.assertEqual(st, 200, p)
        self.assertFalse(p["solving"])
        pg = p["preview"]
        self.assertFalse(pg["starting"])
        self.assertEqual(pg["target"], 0.2)
        self.assertAlmostEqual(pg["preview_at"], vrefine.PREVIEW_FACTOR * 0.2)
        self.assertLessEqual(pg["explo"], 0.2)
        self.assertTrue(pg["early"])
        self.assertEqual(pg["first"], self.main.series[0]["explo"])
        self.assertEqual(pg["explo"], self.main.series[-1]["explo"])
        self.assertGreaterEqual(pg["first"], pg["explo"])
        # Resume on a solved tree: no progress line again
        st, d = self.req("/api/solve", "POST", {"accuracy": 0.1, "preview": True})
        self.assertNotIn("preview", d)
        self.main.cmd("wait_for_solver", timeout=600)
        # a rebuild forgets the progress line's target
        self.assertEqual(self.req("/api/build", "POST")[0], 200)
        self.assertNotIn("preview", self.req("/api/progress")[1])

    def test_preview_at_a_point_of_its_own(self):
        """Auto trees: Browse opens at the client's preview_at (1.5% of the pot), whatever the target,
        and never below the target (which ends the solve)."""
        for at, target, goal in ((3.0, 0.2, 3.0), (0.1, 0.2, 0.2), (True, 0.2, vrefine.PREVIEW_FACTOR * 0.2),
                                 (-1, 0.2, vrefine.PREVIEW_FACTOR * 0.2), ("2", 0.2, vrefine.PREVIEW_FACTOR * 0.2)):
            with self.subTest(preview_at=at):
                self.assertEqual(self.req("/api/build", "POST")[0], 200)
                st, d = self.req("/api/solve", "POST", {"accuracy": target, "preview": True, "preview_at": at})
                self.assertEqual(st, 200, d)
                self.assertTrue(d["preview"])
                pg = self.req("/api/progress")[1]["preview"]
                self.assertEqual(pg["target"], target)
                self.assertAlmostEqual(pg["preview_at"], goal)
                self.req("/api/stop", "POST")
                self.main.cmd("wait_for_solver", timeout=600)
        # unit: the point is the larger of the two; without one, the factor
        self.main.series = [{"explo": 5.0}, {"explo": 2.0}]
        try:
            self.assertEqual(vrefine.preview_status(self.main, 0.2, 3.0)["preview_at"], 3.0)
            self.assertTrue(vrefine.preview_status(self.main, 0.2, 3.0)["early"])
            self.assertFalse(vrefine.preview_status(self.main, 0.2, 1.0)["early"])
            self.assertEqual(vrefine.preview_status(self.main, 0.2)["preview_at"], vrefine.PREVIEW_FACTOR * 0.2)
            # sent and not yet started (a Smart tree's first pass): starting, so the wait goes on;
            # once the solver has started or stopped since, not
            now = (self.main.starts, self.main.stops)
            self.assertTrue(vrefine.preview_status(self.main, 0.2, 3.0, now)["starting"])
            self.assertFalse(vrefine.preview_status(self.main, 0.2, 3.0, (now[0] - 1, now[1]))["starting"])
            self.assertFalse(vrefine.preview_status(self.main, 0.2, 3.0, (now[0], now[1] - 1))["starting"])
            self.assertFalse(vrefine.preview_status(self.main, 0.2, 3.0)["starting"])
        finally:
            self.main.series = []
        # a whole solve moves both counts: the progress line is not "starting" once it has begun
        self.assertEqual(self.req("/api/build", "POST")[0], 200)
        st, d = self.req("/api/solve", "POST", {"accuracy": 1e9, "preview": True, "preview_at": 3.0})
        self.main.cmd("wait_for_solver", timeout=600)
        time.sleep(0.2)
        pg = self.req("/api/progress")[1]["preview"]
        self.assertFalse(pg["starting"], pg)

    def build_and_run_forever(self):
        """A fresh tree and a solve that does not stop by itself (accuracy 0)."""
        self.assertEqual(self.req("/api/build", "POST")[0], 200)
        self.assertEqual(self.req("/api/solve", "POST", {"accuracy": 0})[0], 200)
        deadline = time.time() + 30
        while time.time() < deadline:   # past the first iterations, so ranges are not uniform
            st, d = self.req("/api/progress")
            if (d.get("iters") or 0) >= 20:
                return d["iters"]
            time.sleep(0.05)
        self.fail("main solve did not start")

    def view_and_wait(self, node_id):
        body = dict(CFG, id=node_id, accuracy_pct=0.3)
        st, d = self.req("/api/refine/view", "POST", body)
        self.assertEqual(st, 200, d)
        self.assertIn(d["state"], ("running", "ready"))
        deadline = time.time() + 120
        while time.time() < deadline:
            st, s = self.req("/api/refine/status")
            if not s["busy"]:
                return s
            time.sleep(0.05)
        self.fail("refine did not finish")

    def test_refine_pauses_and_resumes_and_overlays(self):
        it0 = self.build_and_run_forever()
        s = self.view_and_wait(TURN + ":c")
        self.assertIsNone(s["error"])
        self.assertEqual(s["ready"]["root"], TURN)
        self.assertEqual(s["ready"]["sub_root"], "r:0")
        self.assertTrue(s["ready"]["main_paused"])
        # the main solve came back by itself and keeps iterating
        st, p = self.req("/api/progress")
        self.assertTrue(p["solving"])
        self.assertFalse(p["suspended"])
        time.sleep(0.3)
        self.assertGreater(self.req("/api/progress")[1]["iters"], it0)
        # inside the refined subtree: refined payload, main-tree ids
        st, d = self.req("/api/strategy?id=" + TURN + ":c")
        self.assertEqual(st, 200, d)
        self.assertEqual(d["refined"]["root"], TURN)
        self.assertEqual(d["node"]["id"], TURN + ":c")
        self.assertTrue(all(k["id"].startswith(TURN + ":c:") for k in d["children"]))
        self.assertEqual(len(d["freq"]), len(d["children"]))
        # the refined strategy is a strategy: rows sum to 1 for reached combos
        for h, r in enumerate(d["reach"]):
            if r and r > 0:
                self.assertAlmostEqual(sum(row[h] for row in d["freq"]), 1.0, places=3)
                break
        st, d = self.req("/api/range?id=" + TURN)
        self.assertIn("refined", d)
        # above the street root: the main tree
        st, d = self.req("/api/strategy?id=r:0:c")
        self.assertEqual(st, 200, d)
        self.assertNotIn("refined", d)
        # same street again, main stopped (so its exploitability cannot halve meanwhile, which
        # would make the refine stale and start a fresh one): ready, no new job
        self.req("/api/stop", "POST")
        self.main.cmd("wait_for_solver")
        st, d = self.req("/api/refine/view", "POST", dict(CFG, id=TURN, accuracy_pct=0.3))
        # ready; or, if it went stale between the refine and the stop, none: with the main solve
        # stopped no new refine starts (#369)
        self.assertIn(d["state"], ("ready", "none"))
        # another street of the stopped tree: nothing new starts, the main tree is shown
        kids = [k["id"] for k in self.req("/api/node?id=r:0:c:c")[1]["children"]]
        other = next(k for k in kids if k != TURN)
        st, d = self.req("/api/refine/view", "POST", dict(CFG, id=other, accuracy_pct=0.3))
        self.assertEqual(d["state"], "none", f"a stopped solve starts no refine at {other} (#369)")
        self.assertFalse(self.req("/api/refine/status")[1].get("busy"), "and no job runs")

    def test_refine_uses_the_built_sizes(self):
        # The client sends the Build form as it is now; edited after the build (turn and river
        # sizes changed, no rebuild), it must not reshape the refined street: the refine has
        # the main tree's actions, so every action shown can be followed in the main tree.
        self.build_and_run_forever()
        body = dict(CFG, id=TURN, accuracy_pct=0.3, turn_bet="20", turn_raise="", river_bet="20")
        st, d = self.req("/api/refine/view", "POST", body)
        self.assertEqual(st, 200, d)
        deadline = time.time() + 120
        while time.time() < deadline and self.req("/api/refine/status")[1]["busy"]:
            time.sleep(0.05)
        st, d = self.req("/api/strategy?id=" + TURN)
        self.assertEqual(st, 200, d)
        self.assertEqual(d.get("refined", {}).get("root"), TURN, d.get("refined"))
        main_kids = vsrv.parse_children(self.main.cmd("show_children " + TURN))
        self.assertEqual([k["id"] for k in d["children"]], [k["id"] for k in main_kids])
        self.req("/api/stop", "POST")
        self.main.cmd("wait_for_solver")

    def test_stop_during_refine_keeps_main_stopped(self):
        self.build_and_run_forever()
        body = dict(CFG, id=TURN, accuracy_pct=0.01)  # tight: the job runs a little while
        self.assertEqual(self.req("/api/refine/view", "POST", body)[0], 200)
        deadline = time.time() + 30
        while time.time() < deadline and not self.req("/api/progress")[1]["suspended"]:
            time.sleep(0.01)
        self.req("/api/stop", "POST")
        deadline = time.time() + 120
        while time.time() < deadline and self.req("/api/refine/status")[1]["busy"]:
            time.sleep(0.05)
        time.sleep(0.3)
        st, p = self.req("/api/progress")
        self.assertFalse(p["solving"])
        self.assertFalse(p["suspended"])

    def test_rebuild_drops_refine_and_target_turns_overlay_off(self):
        self.build_and_run_forever()
        self.view_and_wait(TURN)
        self.assertIn("refined", self.req("/api/strategy?id=" + TURN)[1])
        self.req("/api/stop", "POST")
        self.main.cmd("wait_for_solver")
        self.assertEqual(self.req("/api/build", "POST")[0], 200)
        self.assertIsNone(self.req("/api/refine/status")[1]["ready"])
        self.assertNotIn("refined", self.req("/api/strategy?id=" + TURN)[1])
        # a solve that meets its target: refines are no longer offered or served
        self.main.cmds(["set_accuracy 0.5", "set_info_freq auto", "go", "wait_for_solver"], timeout=600)
        time.sleep(0.2)
        st, d = self.req("/api/refine/view", "POST", dict(CFG, id=TURN, accuracy_pct=0.3))
        self.assertEqual(d["state"], "none")

    def test_smart_turn_updates_in_place_on_the_selected_device_and_after_reload(self):
        cfg = dict(CFG, stack=400, turn_bet="50,100", river_bet="25,75,150,300",
                   river_bet_ip="25,75,150", smart_tree=True, allin_threshold=100)
        river = TURN + ":c:c:3s"
        with tempfile.TemporaryDirectory() as tmp:
            try:
                for device in self.main.devices:
                    with self.subTest(device=device):
                        self.req("/api/device", "POST", {"device": device})
                        self.assertEqual(self.req("/api/generate", "POST", cfg)[0], 200)
                        self.assertEqual(self.req("/api/build", "POST")[0], 200)
                        self.main.cmds(["set_accuracy 1 fraction", "go", "wait_for_solver"])
                        expected = self.main.cmd("show_children " + river)
                        name = os.path.join(tmp, device + ".cfr")
                        self.main.cmd(f'dump_tree "{name}" no_rivers')
                        for reopen in (False, True):
                            if reopen:
                                self.assertEqual(self.req("/api/load", "POST", {"path": name})[0], 200)
                            flop = self.main.cmd("show_strategy r:0:c")
                            initial = self.req("/api/strategy?id=" + TURN)[1]
                            self.assertIn("SMART_TURN", initial["node"]["flags"])
                            self.assertNotIn("refined", initial)
                            ready = self.view_and_wait(TURN)
                            self.assertIsNone(ready["error"])
                            self.assertTrue(ready["ready"]["smart_turn"])
                            # the device it solves on: Auto's pick for the tree; a turn re-solve on both
                            # devices is a turn tree, which solves on the CPU (#582)
                            picked = device
                            if device == "auto":
                                picked = (self.main.auto_choice or {}).get("device", "cpu")
                            self.assertEqual(self.mgr.rsolver.state()["active_device"],
                                             "cpu" if picked == "hybrid" else picked)
                            live = self.req("/api/strategy?id=" + TURN)[1]
                            self.assertTrue(live["refined"]["smart_turn"])
                            self.assertNotEqual(live["freq"], initial["freq"])
                            self.assertEqual(self.main.cmd("show_strategy r:0:c"), flop)
                            self.assertEqual(self.mgr.rsolver.cmd("show_range IP r:0"),
                                             self.main.cmd("show_range IP " + TURN))
                            kids = self.req("/api/node?id=" + river)[1]["children"]
                            self.assertEqual([k["id"] for k in kids],
                                             [k["id"] for k in vsrv.parse_children(expected)])
                            self.assertTrue(self.req("/api/strategy?id=" + kids[0]["id"])[1]["refined"]["smart_turn"])
                            trail = self.req("/api/path?id=" + river)[1]["nodes"]
                            self.assertEqual([n["id"] for n in trail],
                                             [":".join(river.split(":")[:i]) for i in range(2, len(river.split(":")) + 1)])
                            other = TURN.replace("Kd", "Jd")
                            self.assertNotIn("refined", self.req("/api/strategy?id=" + other)[1])
                            self.assertEqual(self.req("/api/refine/view", "POST", {"id": TURN})[1]["state"], "ready")
            finally:
                self.req("/api/generate", "POST", CFG)
                self.req("/api/build", "POST")
                self.req("/api/device", "POST", {"device": "cpu"})

    def test_strong_turn_trains_one_size_and_opens_with_all(self):
        # Strong (#650): the flop solve's turn keeps one bet; opening the turn solves it with every size
        cfg = dict(CFG, stack=400, turn_bet="25,50,100", river_bet="25,75,150,300", smart_tree="single",
                   allin_threshold=100)
        try:
            self.assertEqual(self.req("/api/generate", "POST", cfg)[0], 200)
            self.assertEqual(self.req("/api/build", "POST")[0], 200)
            self.main.cmds(["set_accuracy 0", "go 8 steps", "wait_for_solver"])
            trained = [k["id"] for k in vsrv.parse_children(self.main.cmd("show_children " + TURN))]
            self.assertEqual(sum(":b" in k for k in trained), 1, trained)
            initial = self.req("/api/strategy?id=" + TURN)[1]
            self.assertIn("SMART_TURN", initial["node"]["flags"])
            ready = self.view_and_wait(TURN)
            self.assertIsNone(ready["error"])
            live = self.req("/api/strategy?id=" + TURN)[1]
            self.assertTrue(live["refined"]["smart_turn"])
            self.assertEqual(len(live["freq"]), 4, "check and the three configured bets")
        finally:
            self.req("/api/generate", "POST", CFG)
            self.req("/api/build", "POST")

    def test_smart_saved_turn_keeps_locks_and_switches_to_latest_card(self):
        cfg = dict(CFG, smart_tree=True, stack=400, river_bet="25,75,150,300", allin_threshold=100)
        try:
            self.req("/api/generate", "POST", cfg)
            self.req("/api/build", "POST")
            self.main.cmds(["set_accuracy 0", "go 8 steps", "wait_for_solver"])
            locked = TURN + ":c"
            actions = vsrv.parse_children(self.main.cmd("show_children " + locked))
            self.assertGreater(len(actions), 1)
            weights = " ".join(["1"] * 1326 + ["0"] * (1326 * (len(actions) - 1)))
            self.main.cmds(["set_strategy " + locked + " " + weights, "lock_node " + locked])
            with tempfile.TemporaryDirectory() as tmp:
                save = os.path.join(tmp, "locked.cfr")
                self.main.cmd(f'dump_tree "{save}" no_rivers')
                self.req("/api/load", "POST", {"path": save})
                for card in ("5s", "As"):
                    st, response = self.req("/api/refine/view", "POST", {"id": TURN.replace("Kd", card)})
                    self.assertEqual(st, 200, response)
                status = self.view_and_wait(TURN)
                self.assertEqual(status["ready"]["root"], TURN, status)
                after = self.req("/api/strategy?id=" + locked)[1]
                self.assertTrue(after["refined"]["smart_turn"])
                self.assertIn("LOCKED", after["node"]["flags"].split())
                self.assertTrue(any(after["reach"]))
                for h, w in enumerate(after["reach"]):
                    if w:
                        self.assertAlmostEqual(after["freq"][0][h], 1.0)
        finally:
            self.req("/api/generate", "POST", CFG)
            self.req("/api/build", "POST")

    def test_z_loaded_file_is_never_refined(self):
        # #369: a saved tree is the answer itself, never re-solved over (it has no built sizes either)
        import tempfile
        self.build_and_run_forever()
        self.req("/api/stop", "POST")
        self.main.cmd("wait_for_solver")
        path = os.path.join(tempfile.mkdtemp(prefix="wsolver-refine-"), "t.cfr")
        self.assertEqual(self.req("/api/save", "POST", {"path": path})[0], 200)
        self.assertEqual(self.req("/api/load", "POST", {"path": path})[0], 200)
        # even with a solve running on the loaded tree
        self.main.cmds(["set_accuracy 0", "go"])
        time.sleep(0.3)
        st, d = self.req("/api/refine/view", "POST", dict(CFG, id=TURN, accuracy_pct=0.3))
        self.assertEqual(d["state"], "none", d)
        self.assertNotIn("refined", self.req("/api/strategy?id=" + TURN)[1])
        self.req("/api/stop", "POST")
        self.main.cmd("wait_for_solver")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]] + [a for a in sys.argv[1:] if a.startswith("-")])
