"""Compute-device benchmark and the Auto device (#569): which device solves each tree faster here.

Whether the GPU or the CPU is faster depends on the machine and on the tree: Metal beats an M5 Pro's
CPU cores, while an RX 9060 XT loses most trees to 32 Zen 5 threads (README, "GPU solving"), and a
tree too large for the GPU's memory solves on the CPU whatever is set. So the Settings page can time
both devices here on trees of several sizes, and the Auto device then picks, for each tree it builds,
the one this profile says is faster at that tree's size, or the CPU when the GPU cannot hold it.
Under Auto with no profile yet, the benchmark runs by itself in the background (watch) once nothing
has been solving for a few seconds, and steps aside the moment a solve starts, to run again later.

The benchmark runs in a solver process of its own, so the tree being browsed is left alone. Each tree
is built afresh for each device (the GPU algorithm changes the storage the build picks), with Smart
tree building on Medium. Each device solves to the same target with the Build tab's automatic reports.
The benchmark compares the solver's reported time to target. Measuring a fixed number of iterations
would miss the speedup from CPU pruning later in a solve. The GPU goes first. If it falls back to the
CPU, the benchmark records the reason and skips that time. Before the first timed GPU
solve a short one compiles the kernels, which a long-running viewer does only once. Each tree's size
is the solver's own estimate of its 32-bit storage, the same figure the Auto device reads before a
build. The profile is saved, so it outlives the viewer.

Where the solver can solve a flop tree on the CPU and GPU together (v4_hybrid, #582), each flop tree is
timed that way too, between the GPU and the CPU. Turn and river trees use the CPU alone then, so
the CPU's time stands for theirs there. Auto then picks the fastest of the three for each flop tree.
A profile from before they were timed sends every flop tree to them, as Auto did then.

Endpoints (server.py):
    GET  /api/device/benchmark          -> state()
    POST /api/device/benchmark          starts it; refused while the main tree solves
    POST /api/device/benchmark/cancel   stops it
"""

import json
import math
import os
import re
import threading
import time
from contextlib import contextmanager

import server as vsrv
from jobs_api import jobs

HERE = os.path.dirname(os.path.abspath(__file__))
CONFIGS = os.path.join(HERE, "defaults", "configs")

# (label, saved Build config, changes to it, target as a fraction of the starting pot).
# Keep the turn first for GPU warmup. The river measures trees below the first whole MB.
TREES = (
    ("Turn, 3-bet pot", "HUNL 3BP", {"turn_card": True}, 0.01),
    ("Flop, 4-bet pot", "HUNL 4BP", {}, 0.01),
    ("Flop, 3-bet pot", "HUNL 3BP", {}, 0.01),
    ("Flop, single-raised pot", "HUNL SRP",
     {"turn_bet": "75", "turn_bet_ip": "75", "turn_raise": "2e", "turn_raise_ip": "2e"}, 0.02),
    ("River, 3-bet pot", "HUNL 3BP", {"board": "AhKd3c7s2d"}, 0.003),
)
SMART = True          # Medium: the viewer's default
MAX_SECONDS = 90      # per solve: one that takes longer on a device counts as this long there
CLOSE_RATIO = 1.05    # within 5%: about the same
BUILD_GRACE = 0.020   # seconds to let a recent build finish (#906)
POLL_SECONDS = 0.25   # the longest interval between checks during a solve
IDLE_SECONDS = 10     # the background run waits for this long without a solve
DEVICE_NAMES = {"cpu": "CPU", "gpu": "GPU", "hybrid": "CPU and GPU together"}


class Yielded(Exception):
    """A solve started on the main tree: the benchmark stopped so as not to slow it down."""
ESTIMATE = re.compile(r"estimated tree size \(v4_large\):\s*([0-9.]+)\s*MB")


def tree_megabytes(estimate_text):
    """The 32-bit size in MB from estimate_schematic_tree's answer, or None."""
    m = ESTIMATE.search(estimate_text or "")
    return float(m.group(1)) if m else None


def is_flop(config):
    """A Build config whose board is a flop: the only trees the CPU and GPU solve together (#582)."""
    return len("".join(str(config.get("board") or "").split())) == 6


def device_seconds(row, device):
    """The CPU's time also counts for hybrid on turns, rivers and trees the GPU part could not take."""
    if device == "hybrid" and row.get("hybrid") is None and row.get("hybrid_note"):
        return row.get("cpu")
    return row.get(device)


def recommend(results, current):
    """{"device", "ratio", "verdict", "cpu", "gpu", "hybrid"} over all the timed trees: the device with the
    smaller total time. The CPU and GPU together count only when the benchmark timed them (rows with a
    "hybrid" key), and then over the same trees as the other two."""
    done = [r for r in results if r.get("cpu") is not None and r.get("gpu") is not None]
    if not done:
        # no tree ran on both: the GPU took none of them (too little memory), so the CPU it is
        if any(r.get("gpu_note") for r in results):
            return {"device": "cpu", "ratio": None, "verdict": "gpu_unfit", "cpu": None, "gpu": None, "hybrid": None}
        return None
    devices = ["cpu", "gpu"]
    if any("hybrid" in r for r in done) and all(device_seconds(r, "hybrid") is not None for r in done):
        devices.append("hybrid")
    totals = {d: sum(device_seconds(r, d) for r in done) for d in devices}
    ranked = sorted(devices, key=lambda d: totals[d])
    best = totals[ranked[0]]
    if best == 0:  # below the timer's resolution across all comparable trees
        return None
    tied = [d for d in ranked if totals[d] <= CLOSE_RATIO * best]
    out = {d: round(totals[d], 3) if d in totals else None for d in ("cpu", "gpu", "hybrid")}
    if len(tied) > 1:
        # about the same: keep the device in use, or the CPU (no setup, every tree) under Auto
        device = current if current in tied else "cpu" if "cpu" in tied else ranked[0]
        return dict(out, device=device, ratio=round(totals[tied[-1]] / best, 2), verdict="same", tied=tied)
    return dict(out, device=ranked[0], ratio=round(totals[ranked[1]] / best, 2), verdict="faster")


def _interpolate(rows, megabytes, device):
    """How many times faster than the CPU `device` should be on a tree of `megabytes`: between two
    measured sizes, interpolated on log scales; outside them, the nearest measurement holds."""
    x = math.log(max(megabytes, 1e-3))
    pts = [(math.log(r["megabytes"]), math.log(r["cpu"] / r[device])) for r in rows]
    if x <= pts[0][0]:
        return math.exp(pts[0][1])
    if x >= pts[-1][0]:
        return math.exp(pts[-1][1])
    for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
        if x0 <= x <= x1:
            return math.exp(y0 + (y1 - y0) * (x - x0) / (x1 - x0) if x1 > x0 else y0)
    return math.exp(pts[-1][1])


HYBRID_UNMEASURED = "on a flop tree the CPU and the GPU each solve some of the turn cards, at once"


def predict(results, megabytes, limit_mb=None, hybrid=False):
    """The Auto device's pick for a tree of `megabytes` (32-bit): {"device", "speedup", "why"}, where
    speedup is how many times faster than the CPU the device picked should be (for the CPU: the next
    fastest device's, below 1).

    The river measurement applies only to estimates of 0 MB (under 1 MB). For larger trees and
    older profiles, interpolate by size (_interpolate). A tree at least as large as one the GPU
    could not take goes to the CPU, as does any tree larger than `limit_mb` (the largest the GPU takes,
    from the solver's show_gpu) and any tree when nothing was timed on both. Ties (within 5%) go to the
    CPU, which needs no setup and takes every tree.

    hybrid: the tree is a flop tree and the solver can solve it on the CPU and GPU together (#582). They
    are then a third choice at the speed-up they measured on the benchmark's flop trees; with none
    measured (a profile from before they were benchmarked, or none), the tree goes to them, as their
    split of the turn cards follows the two devices' speeds."""
    gpu = _predict_gpu(results, megabytes, limit_mb)
    if not hybrid:
        return gpu
    timed = sorted((r for r in results if r.get("cpu") and r.get("hybrid") and r.get("megabytes")),
                   key=lambda r: r["megabytes"])
    if megabytes is None or not timed:
        return {"device": "hybrid", "speedup": None, "why": HYBRID_UNMEASURED}
    speedups = {"hybrid": _interpolate(timed, megabytes, "hybrid")}
    if gpu["speedup"] is not None:   # None: the GPU alone cannot take it, or was not measured
        speedups["gpu"] = gpu["speedup"]
    device = max(speedups, key=speedups.get)
    if speedups[device] > CLOSE_RATIO:
        if device == "gpu":
            return gpu
        return {"device": "hybrid", "speedup": round(speedups["hybrid"], 2),
                "why": "the CPU and GPU together are the fastest on trees this size here"}
    why = ("the CPU is the fastest on trees this size here" if speedups[device] < 1 / CLOSE_RATIO
           else "the CPU is about as fast on trees this size here, and needs no setup")
    return {"device": "cpu", "speedup": round(speedups[device], 2), "why": why}


def _predict_gpu(results, megabytes, limit_mb):
    """predict() between the CPU and the GPU alone."""
    if limit_mb and megabytes and megabytes > limit_mb:
        return {"device": "cpu", "speedup": None,
                "why": f"it is too large for the GPU's memory (up to {limit_mb / 1000:.1f} GB)"}
    # The solver rounds down to whole MB. Keep the river out of the log scale,
    # including its fallback if the GPU could not solve it.
    if megabytes == 0:
        for r in results:
            if r.get("megabytes") != 0:
                continue
            if r.get("gpu_note"):
                return {"device": "cpu", "speedup": None, "why": "the GPU could not solve the benchmark river"}
            cpu, gpu = r.get("cpu"), r.get("gpu")
            if cpu is not None and gpu is not None:
                if cpu == 0 or gpu == 0:
                    device = "cpu" if cpu <= gpu else "gpu"
                    return {"device": device, "speedup": None, "why": f"the {device.upper()} took under 1 ms here"}
                return _gpu_choice(cpu / gpu)
    timed = sorted((r for r in results if r.get("cpu") and r.get("gpu") and r.get("megabytes")),
                   key=lambda r: r["megabytes"])
    unfit = [r["megabytes"] for r in results if r.get("gpu_note") and r.get("megabytes")]
    if megabytes is None or not timed:
        return {"device": "cpu", "speedup": None, "why": "the CPU and GPU have not been measured here yet"}
    if unfit and megabytes >= min(unfit):
        return {"device": "cpu", "speedup": None, "why": "it is too large for the GPU's memory"}
    return _gpu_choice(_interpolate(timed, megabytes, "gpu"))


def _gpu_choice(speedup):
    if speedup > CLOSE_RATIO:
        return {"device": "gpu", "speedup": round(speedup, 2), "why": "the GPU is faster on trees this size here"}
    if speedup < 1 / CLOSE_RATIO:
        why = "the CPU is faster on trees this size here"
    else:
        why = "the two are about as fast on trees this size here, and the CPU needs no setup"
    return {"device": "cpu", "speedup": round(speedup, 2), "why": why}


class DeviceBenchmark:
    def __init__(self, main_solver, solver_cls, exe, trees=TREES, profile_path=None):
        self.trees = trees
        self.main = main_solver
        self.solver_cls = solver_cls
        self.exe = exe
        self.profile_path = profile_path
        self.mu = threading.Lock()
        self.bench = None        # the benchmark's own solver, while it runs
        self.thread = None
        self.cancelled = False
        self._interrupted = threading.Event()
        self._build_start = None
        self.closed = False
        self.on_profile = None   # called after a run saves a profile (main(): Auto's pick for the open tree)
        # other solves in solvers of their own (a drill's next hands, the job queue's runs): functions, true
        # while one runs. The benchmark waits for them and steps aside for them as for the main tree's,
        # which it would otherwise slow down, and be slowed by, with no sign of either
        self.others = []
        self.st = {"running": False, "step": None, "done": 0, "total": 0, "results": [], "error": None,
                   "recommendation": None, "finished": None, "automatic": False, "waiting": False}
        self.profile = self._load()   # the last finished benchmark: {"results", "finished", "gpu_name"}

    # ---- the saved profile ----

    def _load(self):
        if not self.profile_path:
            return None
        try:
            with open(os.path.expanduser(self.profile_path), encoding="utf-8") as fh:
                profile = json.load(fh)
        except (OSError, ValueError):
            return None
        if not isinstance(profile, dict) or not isinstance(profile.get("results"), list):
            return None
        if profile.get("gpu_name") != self.main.gpu_name:
            return None   # measured with another GPU (or none): it says nothing of this one
        return profile

    def _save(self, profile):
        if not self.profile_path:
            return
        path = os.path.expanduser(self.profile_path)
        try:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path + ".tmp", "w", encoding="utf-8") as fh:
                json.dump(profile, fh, indent=1)
            os.replace(path + ".tmp", path)
        except OSError:
            pass   # kept in memory for this session

    def choose(self, megabytes, hybrid=False):
        """The Auto device's pick for a tree of this size (see predict)."""
        with self.mu:
            results = list(self.profile["results"]) if self.profile else []
        return predict(results, megabytes, self.main.gpu_tree_limit_mb, hybrid)

    def _busy(self):
        """A solve runs on the main tree or in one of `others`."""
        return self.main.state()["solving"] or any(busy() for busy in self.others)

    # ---- measuring by itself ----

    def watch(self):
        """Under Auto with no profile, run the benchmark in the background once nothing has solved for
        IDLE_SECONDS; it steps aside for any solve (Yielded) and tries again later."""
        threading.Thread(target=self._watch, daemon=True).start()

    def _watch(self):
        idle_since = None
        while not self.closed:
            time.sleep(1)
            with self.mu:
                done, running = self.profile is not None, self.st["running"]
            if done:
                return
            st = self.main.state()
            if self.main.device != "auto" or "gpu" not in self.main.devices or running or st["dead"] or self._busy():
                idle_since = None
                continue
            idle_since = idle_since or time.monotonic()
            if time.monotonic() - idle_since >= IDLE_SECONDS:
                idle_since = None
                try:
                    self.start({}, automatic=True)
                except vsrv.SolverError:
                    pass

    # ---- state ----

    def state(self):
        with self.mu:
            st = json.loads(json.dumps(self.st))
            profile = json.loads(json.dumps(self.profile)) if self.profile else None
        if not st["running"] and not st["results"] and not st["error"] and profile:
            st.update(results=profile["results"], finished=profile.get("finished"),
                      recommendation=recommend(profile["results"], self.main.device))
        st["available"] = "gpu" in self.main.devices
        st["hybrid"] = bool(getattr(self.main, "hybrid", False))
        st["profiled"] = bool(profile)
        return st

    def _set(self, **kw):
        with self.mu:
            self.st.update(kw)

    # ---- running ----

    def start(self, body=None, automatic=False):
        if "gpu" not in self.main.devices:
            raise vsrv.SolverError("no GPU to compare with the CPU")
        with self.main.progress_cv:
            if self.main.solving:
                raise vsrv.SolverError("stop the solve first: it would slow down both devices")
            starts = self.main.starts
        with self.mu:
            if self.st["running"]:
                raise vsrv.SolverError("the benchmark is already running")
            self.cancelled = False
            self._interrupted.clear()
            runs = 3 if self.main.hybrid else 2   # the CPU and GPU together on flop trees (_run takes off the others)
            self.st = {"running": True, "step": "Starting a solver", "done": 0, "total": runs * len(self.trees),
                       "results": [], "error": None, "recommendation": None, "finished": None,
                       "automatic": automatic, "waiting": False}
            self.thread = threading.Thread(target=self._run, args=(starts,), daemon=True)
            self.thread.start()
        return self.state()

    def cancel(self):
        with self.mu:
            self.cancelled = True
            bench = self.bench
        if bench is not None:
            try:
                bench.proc.kill()   # the quickest way out of a solve; the thread then finishes
            except Exception:
                pass
        return self.state()

    def close(self):
        self.closed = True
        self.cancel()

    @staticmethod
    def _config(name, changes):
        """A Build config: a saved default by name (with changes), or the config itself (tests)."""
        if isinstance(name, dict):
            return dict(name, **changes)
        with open(os.path.join(CONFIGS, name + ".json"), encoding="utf-8") as fh:
            config = json.load(fh)
        changes = dict(changes)
        if changes.pop("turn_card", False):   # the same spot one card later: a turn tree
            board = config["board"]
            config["board"] = board + next(c for c in ("7s", "2d", "9h", "4c") if c not in board)
        return dict(config, **changes)

    def _solve(self, bench, setup, algorithm, target, steps=None):
        """Build a fresh tree and return the solve's reported seconds and a fallback reason.
        A run stopped at the limit counts as MAX_SECONDS. If the GPU falls back to
        the CPU, stop the solve and return the reason with no time."""
        bench.cmd("set_algorithm " + algorithm)
        bench.cmds(setup)   # clear_lines and the lines again: a fresh tree each time
        with self.mu:
            if self._interrupted.is_set():
                raise Yielded()
            self._build_start = time.monotonic()
        try:
            bench.cmd(vsrv.tree_build_command("build_tree", SMART), timeout=600)
        finally:
            with self.mu:
                self._build_start = None
        if self._interrupted.is_set():
            raise Yielded()
        bench.cmds([f"set_accuracy {target:g} fraction", "set_info_freq auto"])
        with bench.state_lock:
            bench.device_message = None
            bench.solver_status = ""
        # A timed go disables sampled averaging on Smart trees. Keep the cap here
        # so measured runs use the same accuracy solve as the Build tab.
        deadline = None if steps else time.monotonic() + MAX_SECONDS
        bench.cmd(f"go {steps} steps" if steps else "go")

        def cpu_fallback():
            return algorithm != "auto" and (bench.device_message or "").startswith("device cpu")

        # Watch for a fallback and a foreground solve even while the device starts.
        yielding = False
        while True:
            with bench.progress_cv:
                wait = POLL_SECONDS if deadline is None else max(0, min(POLL_SECONDS, deadline - time.monotonic()))
                bench.progress_cv.wait_for(lambda: bench.dead or bench.solver_status.startswith("stopped")
                                           or cpu_fallback(), timeout=wait)
                if bench.dead:
                    raise vsrv.SolverError("the benchmark's solver stopped working")
                stopped = bench.solver_status.startswith("stopped")
                if stopped or cpu_fallback():
                    break
            yielding = self._busy()
            if yielding or (deadline is not None and time.monotonic() >= deadline):
                break
        if not stopped:
            bench.cmd("stop")
        bench.cmd("wait_for_solver", timeout=600)
        if yielding:
            raise Yielded()
        with bench.state_lock:
            if cpu_fallback():
                reason = bench.device_message[len("device cpu"):].strip(" ()")
                return None, reason or "the GPU could not take this tree"
            if bench.solver_status.startswith("stopped (error:"):
                raise vsrv.SolverError(bench.solver_status)
            if not stopped:
                # After a stop the last report can be stale or missing.
                return MAX_SECONDS, None
            block = list(bench.progress)
        seconds = next((float(line.split(":", 1)[1]) for line in block if line.startswith("running time:")), None)
        if seconds is None:
            raise vsrv.SolverError("the solve gave no report")
        return min(seconds, MAX_SECONDS), None

    @contextmanager
    def _while_idle(self, bench, starts):
        """Interrupt even a blocking build. A short solve can end before the worker wakes (#906)."""
        finished = threading.Event()
        cv = self.main.progress_cv

        def watch():
            while True:
                # Drills and queued jobs have no condition to notify. Never call them under the main lock.
                busy = any(check() for check in self.others)
                with cv:
                    if finished.is_set():
                        return
                    if busy or self.main.starts != starts:
                        self._interrupted.set()
                        break
                    cv.wait(timeout=0.02 if self.others else None)
            # Tearing down a GPU process mid-build can delay the foreground solve.
            # A long build gets up to one poll interval to return. A solve gets none.
            with self.mu:
                started = self._build_start
            if started is not None:
                if time.monotonic() - started >= POLL_SECONDS:
                    with cv:
                        cv.wait_for(lambda: finished.is_set() or not self.main.solving, timeout=POLL_SECONDS)
                else:
                    finished.wait(BUILD_GRACE)
                if finished.is_set():
                    return
            try:
                bench.proc.kill()
            except OSError:
                pass  # already gone

        watcher = threading.Thread(target=watch, daemon=True)
        watcher.start()
        try:
            yield
        except (vsrv.SolverError, OSError):
            # Interrupting a command can end either its write or its read.
            if not self._interrupted.is_set():
                raise
        finally:
            with cv:
                finished.set()
                overlap = self.main.starts != starts  # the last answer can beat the watcher
                cv.notify_all()
            watcher.join()
        # A job or drill starting at the last answer may be between polls.
        if self._interrupted.is_set() or overlap or self._busy():
            raise Yielded()

    def _measure(self, bench):
        gpu_algorithm = self.main.gpu_algorithm or "v4_gpu"
        results = []
        for i, (label, name, changes, target) in enumerate(self.trees):
            config = self._config(name, changes)
            setup = vsrv.setup_from_body(config)[0]
            bench.cmds(setup)
            megabytes = tree_megabytes(bench.cmd(vsrv.tree_build_command("estimate_schematic_tree", SMART)))
            row = {"tree": label, "megabytes": megabytes, "target": target, "cpu": None, "gpu": None,
                   "gpu_note": None}
            runs = [("gpu", gpu_algorithm), ("cpu", "auto")]
            if self.main.hybrid:
                row.update(hybrid=None, hybrid_note=None)
                if is_flop(config):
                    runs.insert(1, ("hybrid", "v4_hybrid"))
                else:   # the solver would solve it on the CPU alone: the CPU's time is theirs
                    row["hybrid_note"] = "only flop trees solve on both"
                    with self.mu:
                        self.st["total"] -= 1
            results.append(row)
            if i == 0:
                self._set(step="Preparing the GPU")
                self._solve(bench, setup, gpu_algorithm, target, steps=1)
            for device, algorithm in runs:
                if self.cancelled:
                    return
                if device == "cpu" and row["gpu_note"] and row.get("hybrid") is None:
                    # neither the GPU nor the two together can take it: nothing to compare
                    with self.mu:
                        self.st["done"] += 1
                    continue
                if self._busy():
                    raise Yielded()
                self._set(step=f"{label} on the {DEVICE_NAMES[device]}")
                seconds, note = self._solve(bench, setup, algorithm, target)
                row[device] = None if seconds is None else round(seconds, 3)
                if device != "cpu":
                    row[device + "_note"] = note
                with self.mu:
                    self.st["done"] += 1
                    self.st["results"] = json.loads(json.dumps(results))
        return results

    def _run(self, starts):
        bench = None
        try:
            if self._busy():
                raise Yielded()
            bench = self.solver_cls(self.exe)
            with self.mu:
                self.bench = bench
                if self.cancelled:
                    return
            with self._while_idle(bench, starts):
                results = self._measure(bench)
            profile = {"results": results, "finished": time.time(), "gpu_name": self.main.gpu_name}
            with self.mu:
                if self.cancelled:
                    return
                self.profile = profile
            self._save(profile)
            self._set(recommendation=recommend(results, self.main.device))
            if self.on_profile is not None:
                try:
                    self.on_profile()
                except Exception:  # noqa: BLE001 - the pick is made again at the next build
                    pass
        except Yielded:
            with self.mu:
                if self.cancelled:
                    return
                if self.st["automatic"]:   # it runs again once the solve is over
                    self.st.update(waiting=True, results=[], done=0)
                else:
                    self.st["error"] = "a solve started, and the benchmark stopped so as not to slow it down"
        except Exception as e:  # noqa: BLE001 - reported on the page
            if not self.cancelled:
                self._set(error=str(e) or e.__class__.__name__)
        finally:
            if bench is not None:
                jobs.close_solver(bench)
            with self.mu:
                self.bench = None
                self.st["running"] = False
                self.st["step"] = None
                self.st["finished"] = time.time()
                if self.cancelled and not self.st["error"]:
                    self.st["error"] = "cancelled"

    # ---- HTTP ----

    def api(self, method, path, body):
        if path == "/api/device/benchmark" and method == "GET":
            return 200, self.state()
        if path == "/api/device/benchmark" and method == "POST":
            return 200, self.start(vsrv.need_body(body))
        if path == "/api/device/benchmark/cancel" and method == "POST":
            return 200, self.cancel()
        raise vsrv.SolverError("unknown benchmark request")
