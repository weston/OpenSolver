#!/usr/bin/env python3
"""The instant flop preview (#914, viewer/flop_preview.py): what the browse endpoints answer before the solve has a
strategy worth showing, and that it is gone, and the solve untouched, afterwards.

    python3 viewer/test_flop_preview.py [./solver]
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

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import flop_preview as vflop  # noqa: E402
import library as vlib  # noqa: E402
import refine as vrefine  # noqa: E402
import server as vsrv  # noqa: E402

SOLVER = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "solver"))
CFG = {"range_oop": "AA,KK,AKs,AQs,KQs,JTs,76s", "range_ip": "QQ,JJ,AKs,AJs,KJs,QJs,T9s", "board": "Ks7h2d", "pot": 60,
       "stack": 200, "flop_bet": "50", "turn_bet": "75", "river_bet": "75", "raise_all": "", "flop_preview": True}
IP = "r:0:c"


class FlopPreviewTest(unittest.TestCase):
    def setUp(self):
        self.main = vsrv.Solver(SOLVER)
        self.flop = vflop.FlopPreview(self.main, vsrv.Solver, SOLVER)
        vsrv.set_flop_preview(self.flop)
        vsrv.set_refiner(vrefine.RefineManager(self.main, vsrv.Solver, SOLVER))
        self.http = ThreadingHTTPServer(("127.0.0.1", 0), vsrv.Handler)
        self.http.solver = self.main
        self.tmp = tempfile.TemporaryDirectory()
        self.http.library = vlib.Library(self.tmp.name)
        self.http.daemon_threads = True
        threading.Thread(target=self.http.serve_forever, daemon=True).start()
        self.addCleanup(self.close)

    def close(self):
        self.http.shutdown()
        self.http.server_close()
        self.flop.close()
        for s in (self.main, vsrv._refiner.rsolver):
            vflop.jobs.close_solver(s)
        vsrv.set_flop_preview(None)
        vsrv.set_refiner(None)
        self.tmp.cleanup()

    def req(self, path, body=None, want=200):
        r = urllib.request.Request(f"http://127.0.0.1:{self.http.server_port}{path}",
                                   data=None if body is None else json.dumps(body).encode(),
                                   headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(r, timeout=120) as f:
                status, data = f.status, json.loads(f.read())
        except urllib.error.HTTPError as e:
            status, data = e.code, json.loads(e.read())
        self.assertEqual(status, want, data)
        return data

    def build(self, **changes):
        self.req("/api/generate", {**CFG, **changes})
        self.req("/api/build", {})

    def ready(self):
        deadline = time.monotonic() + 60
        while self.flop.status()["state"] == "running" and time.monotonic() < deadline:
            time.sleep(.02)
        st = self.flop.status()
        self.assertEqual(st["state"], "ready", st)
        return st

    def solve(self, **body):
        self.req("/api/solve", {"accuracy": .12, **body})
        self.main.cmd("wait_for_solver")

    def test_serves_the_flop_until_the_solve_is_better(self):
        self.build()
        self.assertGreaterEqual(self.ready()["iterations"], vflop.ENOUGH)
        d = self.req("/api/strategy?id=" + IP)
        self.assertIn("flop_preview", d)
        self.assertEqual([c["id"] for c in d["children"]], ["r:0:c:b30", "r:0:c:c"])
        held = [i for i, w in enumerate(d["reach"]) if w]
        self.assertTrue(held)
        for i in held:
            self.assertAlmostEqual(sum(row[i] for row in d["freq"]), 1, places=3)
        self.assertGreater(max(abs(d["freq"][0][i] - .5) for i in held), .3, "a strategy, not the unsolved even split")
        # no EVs of its own anywhere
        self.assertEqual(set(d["ev"]["ev"]), {None})
        self.assertEqual(set(self.req(f"/api/ev?id={IP}&player=OOP")["ev"]), {None})
        g = self.req("/api/graphs?id=" + IP)
        self.assertEqual(set(g["ip"]["ev"]), {None})
        self.assertTrue(any(g["ip"]["eq"]), "equities are exact: they stay")
        for path in ("range", "categories", "blockers"):
            self.assertIn("flop_preview", self.req(f"/api/{path}?id={IP}"), path)
        # the turn is the main tree's
        self.assertNotIn("flop_preview", self.req("/api/strategy?id=r:0:c:c:Ac"))
        quick = d["freq"]
        self.solve(preview=True, preview_at=.9)
        d = self.req("/api/strategy?id=" + IP)
        self.assertNotIn("flop_preview", d)
        self.assertTrue(any(x is not None for x in d["ev"]["ev"]))
        self.assertEqual(self.flop.status()["state"], "off")
        self.assertIsNone(self.flop.side)
        # and it was close: each player's mix within a few points over the range
        w = d["reach"]
        mix = [sum(f * r for f, r in zip(rows[0], w)) / sum(w) for rows in (quick, d["freq"])]
        self.assertAlmostEqual(*mix, delta=.08)

    def test_the_exact_solve_is_the_same_with_and_without(self):
        out = []
        for on in (True, False):
            self.build(flop_preview=on)
            self.assertEqual(self.flop.status()["state"] == "off", not on)
            if on:
                self.ready()
            self.solve()
            out.append((self.main.cmd("show_iters"), self.main.cmd("show_strategy " + IP), self.main.cmd("calc_results")))
        self.assertEqual(*out)

    def test_progress_says_when_it_is_up(self):
        self.build()
        self.ready()
        self.req("/api/solve", {"accuracy": 1e-7, "preview": True, "preview_at": 1e-6})
        st = self.req("/api/progress")["preview"]
        self.assertEqual((st["flop"]["showing"], st["early"]), (True, False))
        self.req("/api/stop", {})
        self.assertIn("flop_preview", self.req("/api/strategy?id=" + IP), "still better than a solve stopped early")

    def test_dropped_with_its_tree(self):
        self.build()
        self.ready()
        rows = self.req("/api/strategy?id=" + IP)["freq"]
        self.req("/api/lock", {"id": IP, "mode": "node", "freq": rows})
        self.assertEqual(self.flop.status()["state"], "off", "a lock makes it another game")
        self.build()
        side = None
        while side is None:
            side = self.flop.side
        self.build(board="As8d3c", flop_preview=False)
        self.assertEqual(self.flop.status()["state"], "off")
        side.proc.wait(timeout=30)
        self.build(board="Ks7h2dAc")
        self.assertEqual(self.flop.status()["state"], "off", "a turn tree has no flop")

    def test_a_failed_preview_is_silent(self):
        self.flop.exe = os.path.join(HERE, "no-such-solver")
        self.build()
        deadline = time.monotonic() + 30
        while self.flop.status()["state"] == "running" and time.monotonic() < deadline:
            time.sleep(.02)
        self.assertEqual(self.flop.status()["state"], "failed")
        self.assertNotIn("flop_preview", self.req("/api/strategy?id=" + IP))


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
