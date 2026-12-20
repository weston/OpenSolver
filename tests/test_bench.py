#!/usr/bin/env python3
"""Tests for bench/run.py, the time-to-accuracy harness: it measures the solve the viewer runs (#635).
usage: python3 tests/test_bench.py [./solver]"""

import math
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, "bench"))
import run as bench  # noqa: E402

FAILS = []


def check(cond, msg):
    print(("  ok: " if cond else "  FAIL: ") + msg)
    if not cond:
        FAILS.append(msg)


def main():
    exe = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, "solver"))
    print("[bench scripts]")
    plain = bench.build_script("river", 2, 0.002, 5, 300).splitlines()
    timed = bench.build_script("river", 2, 0.002, 5, 300, timed=True).splitlines()
    check([l for l in plain if l.startswith("go")] == ["go"] and plain[-len(bench.TAIL):] == list(bench.TAIL),
          "the solve is a plain go, the accuracy solve the viewer runs (a timed go is not one)")
    check([l for l in timed if l.startswith("go")] == ["go 300 seconds"] and
          [l for l in plain if not l.startswith("go")] == [l for l in timed if not l.startswith("go")],
          "--timed sends go <max-seconds> seconds, as before, and nothing else changes")

    updated = bench.build_script("river", 2, 0.002, 5, 300, pre=("set_pot 0 0 40", "set_pot 5 10.5"))
    check(bench.starting_pot(updated) == 55, "a partial pot override keeps the previous dead money")
    empty = bench.build_script("river", 2, 0.002, 5, 300, pre=("set_pot 0 0 0",))
    check(bench.starting_pot(empty) == 0, "an empty root pot gives a zero-chip target")
    full = bench.build_script("preflop_full", 2, 0.002, 5, 300)
    check(bench.starting_pot(full) == 15, "schematic postflop pots leave the preflop target alone")

    print("[bench reports]")
    # A stop can fall before the first report or between two reports. The
    # following calc_results gives the final value but no time to target.
    stopped = "SOLVER: stopped (requested)\nstop ok!\nwait_for_solver ok!\n"
    result = "EV OOP: 50.000\nExploitable for: 0.125\n"
    report = "SOLVER:\nrunning time: 0.500\nExploitable for: 1.250\nEND\n"
    check(bench.parse_results(stopped + result) == ([], 0.125),
          "the final value is read even if there was no periodic report")
    check(bench.parse_results(report + stopped + result) == ([(0.5, 1.25)], 0.125),
          "the last timed report and the final value can differ")
    check(bench.parse_results("running time: 0.500\n" + stopped + result) == ([], 0.125),
          "a missing report value cannot give calc_results a time")
    check(bench.parse_results(report + stopped) == ([(0.5, 1.25)], 1.25),
          "a timed value is still available without calc_results")
    check(bench.parse_results(report + result) == ([(0.5, 1.25)], 0.125),
          "the last value is available even without a stop marker")
    progress, final = bench.parse_results(stopped)
    check(not progress and math.isnan(final), "no value leaves the final result unknown")

    print("[bench accuracy stops]")
    def times(out, *goals):
        progress, _ = bench.parse_results(out)
        return bench.target_times(out, progress, goals, 100)

    met = "SOLVER: stopped (required accuracy reached)\n"
    later = "SOLVER:\nrunning time: 0.700\nExploitable for: 1.240\nEND\n"
    check(times(report + later + met + result, 0.0125, 0.02) == {"0.02": 0.5, "0.0125": 0.7},
          "a rounded tie before the accuracy stop only counts for the looser milestone")
    check(times(report + met, 0.012499, 0.012498) == {"0.012499": 0.5, "0.012498": 0.5},
          "the last check can meet both targets even when the printed score rounds up")
    for cap in (stopped, "SOLVER: stopped (timeout reached)\n", "SOLVER: stopped (out of memory)\n",
                "SOLVER: stopped (error: aborted)\n"):
        check(times(report + cap + result, 0.02, 0.0125) == {"0.02": 0.5, "0.0125": None},
              f"a rounded tie alone leaves the tightest target unmet ({cap.splitlines()[0]})")
    check(times(met + result, 0.0125) == {"0.0125": None},
          "the accuracy stop needs a timed report")
    check(times(report + later + result, 0.0125) == {"0.0125": 0.5} and
          times(report + later + "SOLVER: stopped (done)\n", 0.0125) == {"0.0125": 0.5},
          "a missing or unrecognised stop reason keeps the first printed crossing")
    zero = "running time: 0.000\nExploitable for: 0.000\n"
    check(times(zero + stopped, 0.0) == {"0.0": 0.0} and times(zero + met, 0.01) == {"0.01": 0.0},
          "zero elapsed time is valid and an accuracy of zero disables the stop test")

    print("[bench runs]")
    # the river reaches 0.2% of the pot: a plain go stops by itself, the answers after it are read
    done = bench.run_one(exe, "river", 2, (0.01, 0.002), 5, 300)
    check(done["error"] is None and done["reached"]["0.002"] is not None and done["iterations"] > 0 and
          done["wall_seconds"] < 60,
          f"a plain go solves to the target and stops ({done['iterations']} iterations, {done['wall_seconds']} s)")
    # The file sets 100 chips. With 200, the 0.2% threshold moves from 0.2 to 0.4 chips.
    changed = bench.run_one(exe, "river", 2, (0.002,), 5, 300, pre=("set_algorithm auto", "set_pot 0 0 200"))
    check(changed["error"] is None and changed["reached"]["0.002"] is not None and
          changed["final_exploitability"] <= 0.4,
          "a river solve reaches its target with an overridden starting pot")
    # deep to a target it cannot reach in a second: the cap is a stop, after which show_iters still answers
    start = time.monotonic()
    capped = bench.run_one(exe, "deep", 2, (1e-6,), 5, 1)
    took = time.monotonic() - start
    check(capped["error"] is None and capped["reached"]["1e-06"] is None and capped["iterations"] > 0 and
          math.isfinite(capped["final_exploitability"]) and took < 30,
          f"--max-seconds stops a plain go, and its iterations and final result are read "
          f"({capped['iterations']} iterations, {took:.1f} s)")
    # a build that fails: go never starts, and the run ends at once with the error, not at the cap
    start = time.monotonic()
    failed = bench.run_one(exe, "river", 2, (0.002,), 5, 300, pre=("clear_lines",))
    took = time.monotonic() - start
    check(failed["error"] is not None and took < 30,
          f"a solve that never starts ends the run at once ({failed['error']}, {took:.1f} s)")

    if FAILS:
        print(f"{len(FAILS)} FAILED")
        return 1
    print("ALL PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
