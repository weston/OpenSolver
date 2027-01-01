#!/usr/bin/env python3
"""Instant flop preview (#914): the flop's strategy within seconds, while the exact solve builds and runs.

Setting "Instant flop preview" (on by default). /api/generate with flop_preview: true starts a solver process
of its own beside the build, which runs the engine's `flop_preview <seconds> tree` (src/flop_preview.hpp): a
small approximate solve that leaves the flop's decisions in that process with its strategies in them, under the
main tree's node ids. Until the main solve's exploitability is within `goal` (1.5% of the pot), the browse
endpoints answer from it for nodes on the flop and mark the payload "flop_preview".

It has no EVs (its later streets are approximations, and the process's own EVs are those of checking down), so
they are blanked. The turn and river come from the main tree, as ever. The main solve never sees any of it:
its result is the same with the setting on or off. What it costs is the processor's time: until ENOUGH
iterations (about a second on a medium tree), or SECONDS.

Dropped for good once the main solve is good enough, and whenever the main tree is another one or has locks.
"""

import math
import os
import re
import sys
import threading

import server as vsrv

sys.path.insert(0, os.path.join(vsrv.REPO, "tools"))
import jobs  # noqa: E402

SECONDS = 2.5
ENOUGH = 600          # iterations: bench/flop_preview.py's spots gain nothing from more
GOAL = 0.015          # of the pot: the whole tree's exploitability from which the main solve is shown instead
CARD = re.compile(r"^[2-9TJQKA][cdhs]$")
OVERLAY = ("/api/strategy", "/api/range", "/api/ev", "/api/categories", "/api/blockers", "/api/graphs")
# POSTs after which the main tree is another one, or no longer plays freely
ENDERS = ("/api/load", "/api/restart", "/api/solve_node", "/api/lock", "/api/unlock", "/api/lock/revert",
          "/api/best_response", "/api/preflop/build")


def blank_evs(data):
    """No EV in a preview's answer: null, which the page shows as a dash."""
    if isinstance(data, dict):
        for k, v in data.items():
            if k == "ev":
                if isinstance(v, list):
                    data[k] = [None] * len(v)
                elif isinstance(v, dict):
                    blank_evs(v)
                else:
                    data[k] = None
            else:
                blank_evs(v)
    elif isinstance(data, list):
        for v in data:
            blank_evs(v)


class FlopPreview:
    def __init__(self, main, solver_cls, exe, seconds=SECONDS):
        self.main, self.solver_cls, self.exe, self.seconds = main, solver_cls, exe, seconds
        self.mu = threading.RLock()
        self.gen = 0
        self.side = None        # its solver process, from the start of a preview until it is dropped
        self.state = "off"      # off | running | ready | failed
        self.info = None        # ready: {"iterations", "seconds"}
        self.error = None
        self.goal = None        # chips

    def start(self, cmds, pot):
        """Begin for the tree these setup commands describe (vsrv.setup_from_body); any earlier one is dropped."""
        with self.mu:
            self.drop()
            gen = self.gen
            self.state, self.goal = "running", GOAL * pot
        threading.Thread(target=self._run, args=(gen, list(cmds)), daemon=True).start()

    def _run(self, gen, cmds):
        side = None
        try:
            side = self.solver_cls(self.exe, discover_devices=False)
            with self.mu:
                if gen != self.gen:
                    return
                self.side = side
            side.cmds(cmds)
            head = dict(line.split(": ", 1) for line in side.cmd(f"flop_preview {self.seconds} {ENOUGH} tree").splitlines()
                        if ": " in line)
            with self.mu:
                if gen == self.gen:
                    self.info = {"iterations": int(head["iterations"]), "seconds": round(float(head["seconds"]), 1)}
                    self.state = "ready"
                    side = None     # kept for browsing
        except Exception as e:  # noqa: BLE001 - without a preview the page waits for the solve, as it did
            with self.mu:
                if gen == self.gen:
                    self.state, self.error, self.side = "failed", str(e), None
        finally:
            if side is not None:
                jobs.close_solver(side)

    def drop(self):
        with self.mu:
            self.gen += 1
            side, self.side = self.side, None
            self.state, self.info, self.error, self.goal = "off", None, None, None
        if side is not None:
            jobs.close_solver(side)   # ends a preview that is running, too

    close = drop

    def set_goal(self, at, target):
        """The solve's own point for showing its strategy (chips), and its target, which ends it."""
        with self.mu:
            if self.state != "off" and isinstance(at, (int, float)) and math.isfinite(at) and at > 0:
                self.goal = max(at, target)

    def showing(self):
        """Ready, and still better than the main solve. Drops it for good once it is not."""
        with self.mu:
            if self.state not in ("running", "ready"):
                return False
            with self.main.state_lock:
                explo = self.main.series[-1]["explo"] if self.main.series else None
                done = self.main.solver_status in ("stopped (required accuracy reached)", "stopped (flop strategy stable)")
            if explo is not None and (explo <= self.goal or done):
                self.drop()
                return False
            return self.state == "ready"

    def status(self):
        showing = self.showing()
        with self.mu:
            return {"state": self.state, "showing": showing, "error": self.error, **(self.info or {})}

    def overlay(self, path, query):
        """A browse request answered from the preview, or None for the main tree."""
        if path not in OVERLAY or "id" not in query or not self.showing():
            return None
        if any(CARD.match(t) for t in query["id"][0].split(":")):
            return None
        with self.mu:
            side, info, gen = self.side, self.info, self.gen
        try:
            status, data = vsrv._api_main(side, None, "GET", path, query, None)
        except Exception:  # noqa: BLE001 - dropped meanwhile, or a node it does not have
            return None
        if status != 200 or gen != self.gen:
            return None
        blank_evs(data)
        data["flop_preview"] = dict(info)
        return status, data
