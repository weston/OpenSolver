#!/usr/bin/env python3
"""Tests for viewer/device_bench.py (#569: benchmark the CPU and GPU from the Settings page).

Usage: python3 viewer/test_device_bench.py [path-to-solver]

- the recommendation picks the device with the smaller total time, and keeps the current one when
  it is within 5%; the CPU and GPU together count where they were timed, with the CPU's time on a
  turn or river tree (which they solve on the CPU);
- the benchmark refuses to start without a GPU, or while the main tree is solving;
- with a GPU: a run over a small tree times both devices in its own solver, leaves the main
  solver's tree and device alone, recommends one, and Cancel stops a run;
- the HTTP routes answer;
- the Auto device's pick interpolates the measured speed-up by tree size, sends trees at least as
  large as one the GPU could not take to the CPU, and is made at /api/build from the tree's size;
- a finished profile is saved, and read back only for the same GPU;
- a tree larger than the GPU takes (the solver's show_gpu) goes to the CPU;
- the benchmark steps aside for a solve on the main tree: a manual run stops with a note, a background
  run waits, and under Auto with no profile it runs by itself once nothing solves;
- switching to Auto with a tree built picks a device for it;
- a flop tree goes to the CPU and GPU together, or to the GPU or CPU alone, by the profile's times, and
  to the two together when the profile has none for them;
- a drill hand's or a queued job's tree, in a solver of its own, takes the device set, and under Auto
  the pick for its own tree, whatever the Build tab's tree is (none: Auto took the CPU for them);
- the background run also waits for those solves, and steps aside for them.
"""
import threading
import json
import os
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "tools"))

import server as vsrv  # noqa: E402
import device_bench as vbench  # noqa: E402

SOLVER = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") \
    else os.path.join(REPO, "solver")

with open(os.path.join(HERE, "defaults", "configs", "HUNL 3BP.json"), encoding="utf-8") as fh:
    SMALL = dict(json.load(fh), range_oop="AA,KK,QQ,AKs", range_ip="JJ,TT,AQs,KQs", board="Ah3cQd")
SMALL_TREES = (("small", SMALL, {}, 0.05),)


def wait_done(bench, seconds=300):
    deadline = time.monotonic() + seconds
    while bench.state()["running"]:
        if time.monotonic() > deadline:
            raise AssertionError("the benchmark did not finish")
        time.sleep(0.05)
    return bench.state()


class RecommendTest(unittest.TestCase):
    def test_faster_total_wins(self):
        rec = vbench.recommend([{"cpu": 1.0, "gpu": 2.0}, {"cpu": 10.0, "gpu": 8.0}], "cpu")
        self.assertEqual(rec["device"], "gpu")   # 11 s against 10 s
        self.assertEqual(rec["verdict"], "faster")
        self.assertEqual(rec["ratio"], 1.1)

    def test_close_keeps_current(self):
        rec = vbench.recommend([{"cpu": 10.0, "gpu": 10.4}], "gpu")
        self.assertEqual((rec["device"], rec["verdict"]), ("gpu", "same"))

    def test_gpu_took_none(self):
        rec = vbench.recommend([{"cpu": 5.0, "gpu": None, "gpu_note": "16-bit storage requires CPU"}], "gpu")
        self.assertEqual((rec["device"], rec["verdict"]), ("cpu", "gpu_unfit"))

    def test_river_below_one_mb(self):
        mb = vbench.tree_megabytes("estimated tree size (v4_large): 0 MB")
        self.assertEqual(mb, 0)
        old = [{"megabytes": 45, "cpu": 0.2, "gpu": 0.1},
               {"megabytes": 500, "cpu": 2.0, "gpu": 1.5, "hybrid": 1.0}]
        self.assertEqual(vbench.predict(old, mb)["device"], "gpu")
        river = {"megabytes": 0, "cpu": 0.01, "gpu": 0.02}
        rows = old + [river]
        pick = vbench.predict(rows, mb)
        self.assertEqual((pick["device"], pick["speedup"]), ("cpu", 0.5))
        for size in (None, 1, 45, 200, 1000):
            for hybrid in (False, True):
                self.assertEqual(vbench.predict(rows, size, hybrid=hybrid), vbench.predict(old, size, hybrid=hybrid))
        self.assertEqual(vbench.predict([dict(river, megabytes=None)] + old, mb), vbench.predict(old, mb))
        self.assertEqual(vbench.predict([dict(river, cpu=0.04)], mb)["device"], "gpu")
        self.assertEqual(vbench.predict([dict(river, cpu=0.0205)], mb)["device"], "cpu")
        refused = old + [{"megabytes": 0, "gpu_note": "unsupported"}]
        self.assertEqual(vbench.predict(refused, mb)["device"], "cpu")
        self.assertEqual(vbench.predict(refused, 1), vbench.predict(old, 1))

    def test_river_below_timer_resolution(self):
        rec = vbench.recommend([{"megabytes": 0, "cpu": 0.004, "gpu": 0.023}], "auto")
        self.assertEqual((rec["cpu"], rec["gpu"]), (0.004, 0.023))
        for cpu, gpu, device in ((0, 0.01, "cpu"), (0.01, 0, "gpu"), (0, 0, "cpu")):
            rows = [{"megabytes": 0, "cpu": cpu, "gpu": gpu}]
            pick = vbench.predict(rows, 0)
            self.assertEqual((pick["device"], pick["speedup"]), (device, None))
            self.assertIsNone(vbench.recommend(rows, "auto"))

    def test_unfit_trees_left_out(self):
        rec = vbench.recommend([{"cpu": 2.0, "gpu": 1.0}, {"cpu": 50.0, "gpu": None, "gpu_note": "too large"}], "cpu")
        self.assertEqual((rec["device"], rec["ratio"]), ("gpu", 2.0))

    def test_predict_by_size(self):
        results = [{"megabytes": 50, "cpu": 1.0, "gpu": 2.0},     # small: the CPU 2x faster
                   {"megabytes": 5000, "cpu": 4.0, "gpu": 2.0},   # large: the GPU 2x faster
                   {"megabytes": 20000, "cpu": None, "gpu": None, "gpu_note": "too large"}]
        self.assertEqual(vbench.predict(results, 10)["device"], "cpu")       # below: the nearest holds
        self.assertEqual(vbench.predict(results, 500)["speedup"], 1.0)       # halfway on log scales
        self.assertEqual(vbench.predict(results, 500)["device"], "cpu")      # a tie goes to the CPU
        self.assertEqual(vbench.predict(results, 3000)["device"], "gpu")
        self.assertEqual(vbench.predict(results, 9000)["device"], "gpu")     # above: the nearest holds
        self.assertEqual(vbench.predict(results, 20000)["device"], "cpu")    # did not fit
        self.assertEqual(vbench.predict([], 500)["device"], "cpu")           # nothing measured
        self.assertEqual(vbench.predict(results, 6000, limit_mb=5500)["device"], "cpu")   # over the GPU's memory
        self.assertIn("too large", vbench.predict(results, 6000, limit_mb=5500)["why"])
        self.assertEqual(vbench.predict(results, 5000, limit_mb=5500)["device"], "gpu")
        self.assertEqual(vbench.tree_megabytes("estimated tree size (v4_large): 2580 MB"), 2580)

    def test_hybrid_total(self):
        # the turn tree solves on the CPU alone when both are set: the CPU's time is theirs there
        rows = [{"cpu": 1.0, "gpu": 2.0, "hybrid": None, "hybrid_note": "only flop trees solve on both"},
                {"cpu": 10.0, "gpu": 8.0, "hybrid": 6.0, "hybrid_note": None}]
        rec = vbench.recommend(rows, "cpu")
        self.assertEqual((rec["device"], rec["verdict"]), ("hybrid", "faster"))
        self.assertEqual((rec["cpu"], rec["gpu"], rec["hybrid"]), (11.0, 10.0, 7.0))
        self.assertEqual(rec["ratio"], round(10 / 7, 2))   # over the next fastest
        rows[1]["hybrid"] = 7.8   # 8.8 s against the GPU's 10: still the fastest
        self.assertEqual(vbench.recommend(rows, "cpu")["device"], "hybrid")
        rows[1]["hybrid"] = 9.2   # 10.2 s: within 5% of the GPU, which is in use
        rec = vbench.recommend(rows, "gpu")
        self.assertEqual((rec["device"], rec["verdict"]), ("gpu", "same"))
        self.assertEqual(rec["tied"], ["gpu", "hybrid"])
        self.assertIsNone(vbench.recommend([{"cpu": 1.0, "gpu": 2.0}], "cpu")["hybrid"], "an older profile")

    def test_predict_hybrid(self):
        results = [{"megabytes": 50, "cpu": 1.0, "gpu": 2.0, "hybrid": None, "hybrid_note": "only flop trees solve on both"},
                   {"megabytes": 500, "cpu": 2.0, "gpu": 2.0, "hybrid": 1.0},     # both together 2x the CPU
                   {"megabytes": 5000, "cpu": 8.0, "gpu": 2.0, "hybrid": 4.0}]    # the GPU 4x, together 2x
        self.assertEqual(vbench.predict(results, 500, hybrid=True)["device"], "hybrid")
        self.assertEqual(vbench.predict(results, 500, hybrid=True)["speedup"], 2.0)
        self.assertEqual(vbench.predict(results, 5000, hybrid=True)["device"], "gpu")
        self.assertEqual(vbench.predict(results, 5000)["device"], "gpu", "not a flop tree")
        slow = [dict(r, hybrid=r["cpu"] * 1.5) if r.get("hybrid") else r for r in results]
        self.assertEqual(vbench.predict(slow, 500, hybrid=True)["device"], "cpu")
        # nothing measured together (a profile from before, or none): a flop tree goes to both, as before
        old = [{k: v for k, v in r.items() if not k.startswith("hybrid")} for r in results]
        self.assertEqual(vbench.predict(old, 500, hybrid=True)["device"], "hybrid")
        self.assertEqual(vbench.predict([], 500, hybrid=True)["device"], "hybrid")
        # too large for the GPU alone: the CPU or both together, by their times
        self.assertEqual(vbench.predict(results, 5000, limit_mb=1000, hybrid=True)["device"], "hybrid")
        self.assertTrue(vbench.is_flop({"board": "Ah 3c Qd"}))
        self.assertFalse(vbench.is_flop({"board": "Ah3cQd7s"}))

    def test_nothing_timed(self):
        self.assertIsNone(vbench.recommend([{"cpu": 1.0, "gpu": None}], "cpu"))


class _FakeMain:
    def __init__(self, device, cpu_algorithm="auto"):
        self.device, self.cpu_algorithm = device, cpu_algorithm
        self.state_lock = threading.Lock()
        self.gpu_tree_limit_mb = None
        self.auto_choice = None   # no tree built on the Build tab


class _FakeSide:
    """A drill or job solver session: what side_algorithm reads of it."""
    def __init__(self, megabytes=500.0, gpu=True, hybrid=True):
        self.devices = (["cpu", "gpu", "hybrid", "auto"] if hybrid else ["cpu", "gpu", "auto"]) if gpu else ["cpu"]
        self.hybrid, self.gpu_algorithm = hybrid, "v4_gpu" if gpu else None
        self.megabytes, self.sent = megabytes, []

    def cmd(self, line, timeout=600):
        self.sent.append(line)
        return f"estimated tree size (v4_large): {self.megabytes} MB"


class _FakeBench:
    def __init__(self, results):
        self.results = results

    def choose(self, megabytes, hybrid=False):
        return vbench.predict(self.results, megabytes, None, hybrid)


class SideAlgorithmTest(unittest.TestCase):
    """server.side_algorithm: the device for a tree solved in a session of its own (drill, job queue)."""

    def tearDown(self):
        vsrv.set_bench(None)

    def test_the_device_set(self):
        self.assertIsNone(vsrv.side_algorithm(_FakeMain("auto"), _FakeSide(gpu=False), "Qs8d7s", True))
        self.assertEqual(vsrv.side_algorithm(_FakeMain("cpu", "v4_large"), _FakeSide(), "Qs8d7s", True), "v4_large")
        self.assertEqual(vsrv.side_algorithm(_FakeMain("gpu"), _FakeSide(), "Qs8d7s", True), "v4_gpu")
        self.assertEqual(vsrv.side_algorithm(_FakeMain("hybrid"), _FakeSide(), "Qs8d7s", True), "v4_hybrid")
        side = _FakeSide()
        vsrv.side_algorithm(_FakeMain("gpu"), side, "Qs8d7s", True)
        self.assertEqual(side.sent, [], "only Auto needs the tree's size")

    def test_auto_picks_for_this_tree(self):
        # the profile: the two together 1.5x faster than the CPU on flop trees, the GPU alone no faster
        vsrv.set_bench(_FakeBench([{"megabytes": 400, "cpu": 6.0, "gpu": 6.0, "hybrid": 4.0},
                                   {"megabytes": 6500, "cpu": 12.0, "gpu": 12.7, "hybrid": 8.2}]))
        main = _FakeMain("auto")
        side = _FakeSide(2500)
        # a flop: both devices, though the Build tab has no tree (its pick was the CPU for every drill)
        self.assertEqual(vsrv.side_algorithm(main, side, "Qs8d7s", True), "v4_hybrid")
        self.assertEqual(side.sent, [vsrv.tree_build_command("estimate_schematic_tree", True)])
        # a turn tree: the two do not share one, and the GPU alone is no faster here: the CPU
        self.assertEqual(vsrv.side_algorithm(main, _FakeSide(2500), "Qs8d7s2c", True), "auto")
        # Auto's pick for the Build tab's tree is not the drill's
        main.auto_choice = {"device": "cpu"}
        self.assertEqual(vsrv.side_algorithm(main, _FakeSide(2500), "Qs8d7s", True), "v4_hybrid")

    def test_auto_without_a_profile(self):
        # flop trees go to both devices, as auto_decide sends them (their split follows the speeds)
        self.assertEqual(vsrv.side_algorithm(_FakeMain("auto"), _FakeSide(), "Qs8d7s", True), "v4_hybrid")
        self.assertEqual(vsrv.side_algorithm(_FakeMain("auto"), _FakeSide(hybrid=False), "Qs8d7s", True), "auto")

    def test_river_by_size_under_auto_only(self):
        vsrv.set_bench(_FakeBench([{"megabytes": 45, "cpu": 0.2, "gpu": 0.1},
                                   {"megabytes": 0, "cpu": 0.01, "gpu": 0.02}]))
        for device, algorithm in (("auto", "auto"), ("cpu", "auto"), ("gpu", "v4_gpu")):
            side = _FakeSide(0)
            self.assertEqual(vsrv.side_algorithm(_FakeMain(device), side, "Qs8d7s2c9s", True), algorithm)
            self.assertEqual(len(side.sent), int(device == "auto"))


class TimingTest(unittest.TestCase):
    """Drive the benchmark's UPI commands on hosts with or without a GPU."""

    def solve(self, algorithm, *, steps=None, device=None, stopped=True, report=True, busy=False, error=False):
        main = Mock()
        main.state.return_value = {"solving": busy}
        benchmark = vbench.DeviceBenchmark(main, None, SOLVER)
        side = Mock(dead=False, progress=["running time: 1.250"] if report else [])
        side.state_lock = threading.Lock()
        side.progress_cv = threading.Condition(side.state_lock)
        self.commands = []
        side.cmds.side_effect = self.commands.extend

        def send(line, timeout=600):
            self.commands.append(line)
            if line == "wait_for_solver" and error:
                side.solver_status = "stopped (error: failed to start)"
            if line.startswith("go"):
                self.assertEqual(line, f"go {steps} steps" if steps else "go")
                side.device_message = device
                side.solver_status = "stopped (required accuracy reached)" if stopped else "started"
                if not stopped:
                    clock.monotonic.return_value += vbench.MAX_SECONDS

        side.cmd.side_effect = send
        with patch.object(vbench, "time") as clock:
            clock.monotonic.return_value = 10
            return benchmark._solve(side, [], algorithm, 0.01, steps=steps)

    def test_accuracy_solve(self):
        for algorithm in ("auto", "v4_gpu", "v4_hybrid"):
            with self.subTest(algorithm=algorithm):
                self.assertEqual(self.solve(algorithm), (1.25, None))
                self.assertIn("set_accuracy 0.01 fraction", self.commands)
                self.assertIn("set_info_freq auto", self.commands)
                self.assertEqual(self.commands[-2:], ["go", "wait_for_solver"])
        self.solve("v4_gpu", steps=1)
        self.assertEqual(self.commands[-2:], ["go 1 steps", "wait_for_solver"])

    def test_missing_report_after_completion(self):
        with self.assertRaisesRegex(vsrv.SolverError, "no report"):
            self.solve("auto", report=False)

    def test_failed_solve_with_a_stale_report(self):
        for stopped in (True, False):
            with self.assertRaisesRegex(vsrv.SolverError, "failed to start"):
                self.solve("auto", stopped=stopped, error=True)

    def test_cap_counts_the_whole_limit(self):
        for algorithm, device in (("auto", None), ("v4_gpu", None), ("v4_hybrid", "device hybrid")):
            for report in (False, True):
                with self.subTest(algorithm=algorithm, report=report):
                    result = self.solve(algorithm, stopped=False, device=device, report=report)
                    self.assertEqual(result, (vbench.MAX_SECONDS, None))
                    self.assertEqual(self.commands[-2:], ["stop", "wait_for_solver"])

    def test_fallback_and_yield_take_priority_over_timeout(self):
        note = "device cpu (tree too large)"
        self.assertEqual(self.solve("v4_gpu", device=note, stopped=False, report=False), (None, "tree too large"))
        self.assertEqual(self.commands[-2:], ["stop", "wait_for_solver"])
        self.assertEqual(self.solve("v4_hybrid", device=note, report=False), (None, "tree too large"))
        with self.assertRaises(vbench.Yielded):
            self.solve("auto", stopped=False, busy=True)
        self.assertEqual(self.commands[-2:], ["stop", "wait_for_solver"])


class InterruptionTest(unittest.TestCase):
    """A real benchmark worker with a controllable build, also on CPU-only hosts."""

    def setUp(self):
        self.main = Mock(devices=["cpu", "gpu"], hybrid=False, device="auto", gpu_name="Test",
                         gpu_algorithm="v4_gpu", starts=0, solving=False, progress_cv=threading.Condition())
        self.main.state.return_value = {"solving": False}
        self.building = threading.Event()
        self.stopped = threading.Event()
        self.side = Mock()
        self.side.proc.kill.side_effect = self.stopped.set
        self.closing = []
        self.side.proc.wait.side_effect = lambda **kw: self.closing.append(self.b.state()["running"])
        self.side.cmd.side_effect = self.command
        self.b = vbench.DeviceBenchmark(self.main, lambda exe: self.side, SOLVER, SMALL_TREES)
        self.b.on_profile = Mock()
        self.b._save = Mock()
        self.addCleanup(self.stopped.set)

    def command(self, line, **kw):
        if line.startswith("estimate_schematic_tree"):
            return "estimated tree size (v4_large): 17 MB"
        if line.startswith("build_tree"):
            self.building.set()
            if not self.stopped.wait(5):
                raise AssertionError("the blocked build did not stop")
            raise vsrv.SolverError("solver exited")

    def run_to_build(self, automatic):
        self.b.start(automatic=automatic)
        self.assertTrue(self.building.wait(5))

    def short_solve(self):
        # Main's started and stopped messages both arrive before the monitor can take its lock.
        with self.main.progress_cv:
            self.main.starts += 1
            self.main.progress_cv.notify_all()

    def finish(self):
        self.b.thread.join(5)
        self.assertFalse(self.b.thread.is_alive())
        self.assertIsNone(self.b.bench)
        self.side.proc.wait.assert_called_once()
        self.assertEqual(self.closing, [True])
        self.side.proc.stdin.close.assert_called_once()
        self.side.proc.stdout.close.assert_called_once()
        return self.b.state()

    def test_short_solve_during_a_build_retries_automatic(self):
        self.run_to_build(True)
        self.short_solve()
        st = self.finish()
        self.assertTrue(st["waiting"])
        self.assertIsNone(st["error"])
        self.assertFalse(st["profiled"])
        self.assertEqual(st["results"], [])
        self.b._save.assert_not_called()
        self.b.on_profile.assert_not_called()

        # The next idle run must be able to publish, even with the same benchmark object.
        self.closing.clear()
        self.side.reset_mock()
        self.b._measure = lambda bench: []
        self.b.start(automatic=True)
        st = self.finish()
        self.assertFalse(st["waiting"])
        self.assertTrue(st["profiled"])
        self.b._save.assert_called_once()
        self.b.on_profile.assert_called_once_with()

    def test_long_build_stops_waiting_when_the_foreground_finishes(self):
        self.run_to_build(True)
        with self.b.mu:
            self.b._build_start -= vbench.POLL_SECONDS
        seen = []

        def end_solve(predicate, timeout):
            # Evaluate the condition on either side of the last foreground event, without a timer.
            seen.append((timeout, predicate()))
            self.main.solving = False
            seen.append(predicate())
            return seen[-1]

        cv = self.main.progress_cv
        with patch.object(cv, "wait_for", end_solve):
            with cv:
                self.main.solving = True
                self.main.starts += 1
                cv.notify_all()
            st = self.finish()
        self.assertEqual(seen, [(vbench.POLL_SECONDS, False), True])
        self.assertTrue(st["waiting"])
        self.b._save.assert_not_called()

    def test_other_solve_during_a_manual_build_keeps_the_old_profile(self):
        busy = threading.Event()
        self.b.others.append(busy.is_set)
        previous = {"results": [], "gpu_name": "Test", "finished": 1}
        self.b.profile = previous
        self.run_to_build(False)
        busy.set()  # no notification on the main solver
        st = self.finish()
        self.assertIn("a solve started", st["error"])
        self.assertFalse(st["waiting"])
        self.assertIs(self.b.profile, previous)
        self.b._save.assert_not_called()

    def test_last_result_races_with_a_short_solve(self):
        def final_result(bench):
            self.short_solve()
            return []

        self.b._measure = final_result
        self.b.start(automatic=True)
        st = self.finish()
        self.assertTrue(st["waiting"])
        self.b._save.assert_not_called()
        self.b.on_profile.assert_not_called()

    def test_queued_solve_at_the_last_result(self):
        busy = threading.Event()
        self.b.others.append(busy.is_set)

        def final_result(bench):
            busy.set()  # a queued job does not notify main.progress_cv
            return []

        self.b._measure = final_result
        self.b.start(automatic=True)
        st = self.finish()
        self.assertTrue(st["waiting"])
        self.assertFalse(st["profiled"])
        self.b._save.assert_not_called()
        self.b.on_profile.assert_not_called()

    def test_build_returning_after_interruption_never_launches_a_solve(self):
        def finish_soon(line, **kw):
            if not line.startswith("build_tree"):
                return self.command(line, **kw)
            self.short_solve()
            if not self.b._interrupted.wait(5):
                raise AssertionError("the short solve was missed")
            return "build_tree ok!"

        self.side.cmd.side_effect = finish_soon
        self.b.start(automatic=True)
        st = self.finish()
        self.assertTrue(st["waiting"])
        self.assertFalse(any(call.args[0].startswith("go") for call in self.side.cmd.call_args_list))

    def test_cancel_during_build_is_not_an_automatic_retry(self):
        self.run_to_build(True)
        self.b.cancel()
        st = self.finish()
        self.assertEqual(st["error"], "cancelled")
        self.assertFalse(st["waiting"])
        self.b._save.assert_not_called()

    def test_benchmark_error_still_reported_and_worker_closed(self):
        self.side.cmd.side_effect = vsrv.SolverError("could not estimate")
        self.b.start(automatic=True)
        st = self.finish()
        self.assertEqual(st["error"], "could not estimate")
        self.assertFalse(st["waiting"])
        self.b._save.assert_not_called()


class BenchmarkTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.main = vsrv.Solver(SOLVER)

    @classmethod
    def tearDownClass(cls):
        vbench.jobs.close_solver(cls.main)

    def bench(self, trees=SMALL_TREES, profile_path=None):
        return vbench.DeviceBenchmark(self.main, vsrv.Solver, SOLVER, trees, profile_path)

    def test_http_route(self):
        b = self.bench()
        vsrv.set_bench(b)
        try:
            status, st = vsrv.api(self.main, None, "GET", "/api/device/benchmark", {}, None)
            self.assertEqual(status, 200)
            self.assertFalse(st["running"])
            self.assertEqual(st["available"], "gpu" in self.main.devices)
        finally:
            vsrv.set_bench(None)

    def test_without_gpu_refused(self):
        if "gpu" in self.main.devices:
            self.skipTest("this machine has a GPU")
        with self.assertRaises(vsrv.SolverError):
            self.bench().start({})

    def test_refused_while_solving(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        b = self.bench()
        self.main.cmds(vsrv.setup_from_body(SMALL)[0])
        self.main.cmd("build_tree")
        self.main.cmds(["set_accuracy 0", "set_info_freq 1000", "go"])
        try:
            deadline = time.monotonic() + 10
            while not self.main.state()["solving"] and time.monotonic() < deadline:
                time.sleep(0.01)
            with self.assertRaises(vsrv.SolverError):
                b.start({})
        finally:
            self.main.cmd("stop")
            self.main.cmd("wait_for_solver")

    def test_run_and_recommend(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        self.main.cmds(vsrv.setup_from_body(SMALL)[0])
        self.main.cmd("build_tree")
        nodes = self.main.cmd("node_count")
        device = self.main.device
        b = self.bench()
        b.start({"smart_tree": True})
        st = wait_done(b)
        self.assertIsNone(st["error"], st)
        row = st["results"][0]
        self.assertIsNone(row["gpu_note"], "the small tree fits the GPU")
        self.assertGreater(row["cpu"], 0)
        self.assertGreater(row["gpu"], 0)
        self.assertEqual(st["done"], st["total"])
        if self.main.hybrid:   # a flop tree: timed on both together too
            self.assertGreater(row["hybrid"], 0)
            self.assertIsNone(row["hybrid_note"])
        self.assertIn(st["recommendation"]["device"], ("cpu", "gpu", "hybrid") if self.main.hybrid else ("cpu", "gpu"))
        self.assertEqual(st["recommendation"]["cpu"], row["cpu"])
        self.assertEqual(self.main.cmd("node_count"), nodes, "the main tree is untouched")
        self.assertEqual(self.main.device, device, "the benchmark does not switch the device itself")
        self.assertIsNone(b.bench, "its solver is gone")
        self.assertGreater(row["megabytes"], 0)

    def test_benchmark_river(self):
        rivers = [t for t in vbench.TREES if len(t[2].get("board", "")) == 10]
        self.assertEqual(len(rivers), 1)
        _, name, changes, _ = rivers[0]
        config = vbench.DeviceBenchmark._config(name, changes)
        self.main.cmds(vsrv.setup_from_body(config)[0])
        estimate = self.main.cmd(vsrv.tree_build_command("estimate_schematic_tree", vbench.SMART))
        self.assertEqual(vbench.tree_megabytes(estimate), 0)
        if "gpu" not in self.main.devices:
            return
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "profile.json")
            b = self.bench(rivers, path)
            b.start({})
            st = wait_done(b)
            self.assertIsNone(st["error"], st)
            self.assertEqual((st["done"], st["total"]), (2, 2))
            row, = st["results"]
            self.assertEqual(row["megabytes"], 0)
            self.assertIsNone(row.get("hybrid"))
            self.assertIsNone(row["gpu_note"])
            self.assertIsNotNone(row["cpu"])
            self.assertIsNotNone(row["gpu"])
            again = self.bench(rivers, path)
            self.assertEqual(again.state()["results"], [row])
            self.assertEqual(again.choose(0), vbench.predict([row], 0))

    def test_profile_saved_and_read(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "profile.json")
            b = self.bench(profile_path=path)
            b.start({})
            self.assertIsNone(wait_done(b)["error"])
            self.assertTrue(os.path.exists(path))
            again = self.bench(profile_path=path)
            st = again.state()
            self.assertTrue(st["profiled"])
            self.assertEqual(st["results"][0]["tree"], "small")
            with open(path, encoding="utf-8") as fh:
                profile = json.load(fh)
            profile["gpu_name"] = "another GPU"
            with open(path, "w", encoding="utf-8") as fh:
                json.dump(profile, fh)
            self.assertFalse(self.bench(profile_path=path).state()["profiled"], "another GPU's profile is ignored")

    def test_auto_build_picks_by_size(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        b = self.bench()
        vsrv.set_bench(b)
        saved = (self.main.device, self.main.auto_choice)
        try:
            self.main.device = "auto"
            self.main.cmds(vsrv.setup_from_body(SMALL)[0])
            mb = vbench.tree_megabytes(self.main.cmd(vsrv.tree_build_command("estimate_schematic_tree", None)))
            # a made-up profile: the GPU 3x faster on trees of this size
            b.profile = {"results": [{"megabytes": mb, "cpu": 3.0, "gpu": 1.0}], "gpu_name": self.main.gpu_name}
            vsrv.api(self.main, None, "POST", "/api/build", {}, b"{}")
            self.assertEqual(self.main.auto_choice["device"], "gpu")
            self.assertEqual(self.main.auto_choice["megabytes"], mb)
            self.assertIn("algorithm:" + self.main.gpu_algorithm, self.main.cmd("show_settings"))
            b.profile = {"results": [{"megabytes": mb, "cpu": 1.0, "gpu": 3.0}], "gpu_name": self.main.gpu_name}
            vsrv.api(self.main, None, "POST", "/api/build", {}, b"{}")
            self.assertEqual(self.main.auto_choice["device"], "cpu")
            self.assertIn("algorithm:" + self.main.cpu_algorithm, self.main.cmd("show_settings"))
        finally:
            self.main.device, self.main.auto_choice = saved
            self.main.cmd("set_algorithm " + self.main.device_algorithm())
            vsrv.set_bench(None)

    def test_auto_flop_by_profile(self):
        if not self.main.hybrid:
            self.skipTest("no CPU and GPU together here")
        b = self.bench()
        vsrv.set_bench(b)
        saved = (self.main.device, self.main.auto_choice, self.main.built_sizes)
        try:
            self.main.device = "auto"
            self.main.cmds(vsrv.setup_from_body(SMALL)[0])
            self.main.built_sizes = {"board": SMALL["board"], "smart_tree": None}
            mb = vbench.tree_megabytes(self.main.cmd(vsrv.tree_build_command("estimate_schematic_tree", None)))
            b.profile = {"results": [{"megabytes": mb, "cpu": 3.0, "gpu": 1.0, "hybrid": 2.0}], "gpu_name": self.main.gpu_name}
            self.assertEqual(vsrv.auto_decide(self.main)["device"], "gpu", "the GPU alone measured faster")
            self.assertIn("algorithm:" + self.main.gpu_algorithm, self.main.cmd("show_settings"))
            b.profile["results"][0]["hybrid"] = 0.5
            self.assertEqual(vsrv.auto_decide(self.main)["device"], "hybrid")
            self.assertIn("algorithm:v4_hybrid", self.main.cmd("show_settings"))
            b.profile = {"results": [{"megabytes": mb, "cpu": 3.0, "gpu": 1.0}], "gpu_name": self.main.gpu_name}
            self.assertEqual(vsrv.auto_decide(self.main)["device"], "hybrid", "not measured together: as before")
        finally:
            self.main.device, self.main.auto_choice, self.main.built_sizes = saved
            self.main.cmd("set_algorithm " + self.main.device_algorithm())
            vsrv.set_bench(None)

    def test_gpu_limit_reported(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        text = self.main.cmd("show_gpu")
        self.assertIn("gpu: " + self.main.gpu_name, text)
        self.assertTrue(self.main.gpu_tree_limit_mb is None or self.main.gpu_tree_limit_mb > 0)

    def long_solve_on_main(self):
        self.main.cmds(vsrv.setup_from_body(SMALL)[0])
        self.main.cmd("build_tree")
        self.main.cmds(["set_accuracy 0", "set_info_freq 1000", "go"])
        deadline = time.monotonic() + 10
        while not self.main.state()["solving"] and time.monotonic() < deadline:
            time.sleep(0.01)

    def run_until_solving(self, b):
        deadline = time.monotonic() + 60
        while b.state()["step"] in (None, "Starting a solver", "Preparing the GPU") and time.monotonic() < deadline:
            time.sleep(0.02)

    def test_steps_aside_for_a_solve(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        for automatic in (False, True):
            with self.subTest(automatic=automatic):
                b = self.bench((("small", SMALL, {}, 0),))   # a target never reached
                b.start({}, automatic=automatic)
                self.run_until_solving(b)
                try:
                    self.long_solve_on_main()
                    st = wait_done(b, 30)
                finally:
                    self.main.cmd("stop")
                    self.main.cmd("wait_for_solver")
                if automatic:
                    self.assertIsNone(st["error"])
                    self.assertTrue(st["waiting"])
                else:
                    self.assertIn("a solve started", st["error"])
                self.assertFalse(st["profiled"])

    def test_measures_by_itself_under_auto(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        saved_idle, saved_device = vbench.IDLE_SECONDS, self.main.device
        vbench.IDLE_SECONDS = 0.5
        b = self.bench()
        try:
            self.main.device = "auto"
            b.watch()
            deadline = time.monotonic() + 120
            while not b.state()["profiled"] and time.monotonic() < deadline:
                time.sleep(0.1)
            self.assertTrue(b.state()["profiled"], "the background run made a profile")
        finally:
            b.close()
            vbench.IDLE_SECONDS = saved_idle
            self.main.device = saved_device

    def test_waits_for_other_solves(self):
        """A drill's or the job queue's solve, in a solver of its own, counts as solving: the background
        run waits for it, as for the main tree's."""
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        saved_idle, saved_device = vbench.IDLE_SECONDS, self.main.device
        vbench.IDLE_SECONDS = 0.2
        b = self.bench()
        drill_solving = [True]
        b.others.append(lambda: drill_solving[0])
        try:
            self.main.device = "auto"
            self.assertTrue(b._busy())
            b.watch()
            time.sleep(2)
            self.assertFalse(b.state()["running"] or b.state()["profiled"], "no run while the drill solves")
            drill_solving[0] = False
            deadline = time.monotonic() + 30
            while not b.state()["running"] and not b.state()["profiled"] and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(b.state()["running"] or b.state()["profiled"], "it runs once the drill is done")
        finally:
            b.close()
            vbench.IDLE_SECONDS = saved_idle
            self.main.device = saved_device

    def test_switch_to_auto_picks_for_the_tree(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        b = self.bench()
        vsrv.set_bench(b)
        saved = (self.main.device, self.main.auto_choice, self.main.tree_present, self.main.loaded_file)
        try:
            self.main.device, self.main.auto_choice = "cpu", None
            self.main.cmds(vsrv.setup_from_body(SMALL)[0])
            vsrv.api(self.main, None, "POST", "/api/build", {}, b"{}")
            self.assertIsNone(self.main.auto_choice, "no pick on the CPU")
            mb = vbench.tree_megabytes(self.main.cmd(vsrv.tree_build_command("estimate_schematic_tree", None)))
            b.profile = {"results": [{"megabytes": mb, "cpu": 3.0, "gpu": 1.0}], "gpu_name": self.main.gpu_name}
            vsrv.api(self.main, None, "POST", "/api/device", {}, {"device": "auto"})
            self.assertEqual(self.main.auto_choice["device"], "gpu")
            self.assertIn("algorithm:" + self.main.gpu_algorithm, self.main.cmd("show_settings"))
        finally:
            self.main.device, self.main.auto_choice, self.main.tree_present, self.main.loaded_file = saved
            self.main.cmd("set_algorithm " + self.main.device_algorithm())
            vsrv.set_bench(None)

    def test_cancel(self):
        if "gpu" not in self.main.devices:
            self.skipTest("no GPU here")
        b = self.bench((("small", SMALL, {}, 0),))   # a target never reached
        b.start({})
        deadline = time.monotonic() + 60
        while b.state()["step"] in (None, "Starting a solver", "Preparing the GPU") and time.monotonic() < deadline:
            time.sleep(0.05)
        b.cancel()
        st = wait_done(b, 60)
        self.assertEqual(st["error"], "cancelled")
        self.assertIsNone(st["recommendation"])


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]] + [a for a in sys.argv[1:] if a.startswith("-")])
