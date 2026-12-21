#!/usr/bin/env python3
"""Tests for tools/jobs.py, the solve queue (#196).  usage: python3 tests/test_jobs.py [./solver]"""

import csv
import io
import json
import os
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager, redirect_stdout
from unittest.mock import patch

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, "tools"))
import jobs  # noqa: E402

FAILS = []


def check(cond, msg):
    print(("  ok: " if cond else "  FAIL: ") + msg)
    if not cond:
        FAILS.append(msg)


def raises(fn, *a):
    try:
        fn(*a)
    except jobs.JobError:
        return True
    return False


TREE = """# a small flop tree
set_range OOP AA,KK,QQ,AK,AQs
set_range IP JJ,TT,AQ,KQ
set_board Kh9h4h
set_pot 0 0 100
set_eff_stack 100
add_line 50
add_line 0 50
add_line 50 100
build_tree
go
"""


def unit():
    print("[parsing]")
    fl = jobs.parse_flops("Ks5h2s:15.76\r\nTs7h2s:13.3\n\n# comment\nqs jh 4D\n")
    check(fl == [("Ks5h2s", 15.76), ("Ts7h2s", 13.3), ("QsJh4d", 1.0)], f"flop file lines {fl}")
    check(jobs.parse_flops("Kh9h4h, As7d2c:2") == [("Kh9h4h", 1.0), ("As7d2c", 2.0)], "comma list")
    check(jobs.parse_flops("# two flops, both rainbow; mine\nKh9s4d:60 # dry, high\nAs7d2c:40\n") == [("Kh9s4d", 60.0), ("As7d2c", 40.0)],
          "a comment with commas or semicolons in it is still a comment")
    check(raises(jobs.parse_flops, "Kh9h4h,Kh9h4h"), "a board listed twice")
    check(raises(jobs.parse_flops, "KhKh4h"), "a repeated card")
    check(raises(jobs.parse_flops, "Kh9h"), "too few cards")
    check(raises(jobs.parse_flops, "Kh9x4h"), "a bad card")
    check(raises(jobs.parse_flops, ""), "no boards")
    setup, dropped = jobs.tree_setup(TREE)
    check(not any(l.split()[0] in ("set_board", "build_tree", "go") for l in setup), "run commands dropped")
    check(sorted(d.split()[0] for d in dropped) == ["build_tree", "go", "set_board"], f"dropped {dropped}")
    check(sum(l.startswith("add_line") for l in setup) == 3, "add_lines kept")
    check(raises(jobs.tree_setup, "set_pot 0 0 100\n"), "a tree without lines")
    with open(os.path.join(REPO, "tests", "data", "pio_25bbHU_2sizes.txt")) as f:
        cfg_text = "\n".join(l for l in f.read().splitlines() if l.startswith("#"))  # headers only
    setup, _ = jobs.tree_setup(cfg_text)
    check(sum(l.startswith("add_line") for l in setup) > 100 and any(l.startswith("set_range OOP") for l in setup),
          f"PioViewer config expanded ({sum(l.startswith('add_line') for l in setup)} lines)")
    check(jobs.start_pot(["set_pot 10 20 30"]) == 60, "start pot")
    check(jobs.parse_results("EV OOP: 1.5\nEV IP: -2\nOOP's MES: 3\nIP's MES: 4\nExploitable for: 0.25") ==
          {"ev_oop": 1.5, "ev_ip": -2.0, "mes_oop": 3.0, "mes_ip": 4.0, "exploitability": 0.25}, "calc_results parse")

    print("[queue]")
    with tempfile.TemporaryDirectory() as td:
        q = jobs.Queue(td)
        setup, _ = jobs.tree_setup(TREE)
        a = q.add_batch("b1", setup, [("Kh9h4h", 1), ("As7d2c", 2)], 0.5, None, None, "no_rivers", None)
        b = q.add_batch("b2", setup, [("Qs8c3d", 1)], 1.0, 20, None, "full", None)
        check([j["id"] for j in a + b] == ["00001", "00002", "00003"], "ids in sequence")
        check(raises(q.add_batch, "b1", setup, [("Kh9h4h", 1)], 0.5, None, None, "no_rivers", None), "duplicate batch")
        check(raises(q.add_batch, "../x", setup, [("Kh9h4h", 1)], 0.5, None, None, "no_rivers", None), "bad name")
        check(a[0]["out"] == os.path.join(td, "saves", "b1", "Kh9h4h.cfr"), "default save path")
        q.move("00003", 1)
        check([j["id"] for j in q.jobs()] == ["00003", "00001", "00002"], "move to the front")
        q.move("00003", 3)
        check([j["id"] for j in q.jobs()] == ["00001", "00002", "00003"], "move to the back")
        check([j["id"] for j in q.jobs("b1")] == ["00001", "00002"], "filter by batch")
        q.remove(q.jobs("b2"))
        check(len(q.jobs()) == 2 and raises(q.batch, "b2"), "remove a batch (and its config)")
        j = q.job("00001")
        j.update(status="running", runner_pid=999999999)
        q.save(j)
        q.recover()
        check(q.job("00001")["status"] == "queued", "a dead runner's job goes back to the queue")
        q.lock()
        check(raises(q.lock), "one runner at a time")
        q.unlock()
        with open(q.lock_file, "w") as f:
            f.write("999999999")
        q.lock()
        check(open(q.lock_file).read().split()[0] == str(os.getpid()), "a stale lock is taken over")
        q.unlock()
        # #398: a pid that is alive but belongs to another process than the lock's (as after a reboot)
        if jobs._proc_start(os.getppid()) is not None:
            with open(q.lock_file, "w") as f:
                f.write(f"{os.getppid()} not-its-start")
            check(q.runner() == 0, "a lock whose pid was reused is not a live runner")
            q.lock()
            check(q.runner() == os.getpid(), "and is taken over")
            q.unlock()
            j = q.job("00001")
            j.update(status="running", runner_pid=os.getppid(), runner_start="not-its-start")
            q.save(j)
            q.recover()
            check(q.job("00001")["status"] == "queued", "a running job whose runner pid was reused goes back to the queue")
        # a lock from before #398 (pid only) still holds while that pid lives
        with open(q.lock_file, "w") as f:
            f.write(str(os.getppid()))
        check(q.runner() == os.getppid() and raises(q.lock), "a pid-only lock of a live process still holds")
        os.remove(q.lock_file)
        check(raises(q.job, "../../etc"), "job ids are numbers")

    print("[queue robustness (#362)]")
    with tempfile.TemporaryDirectory() as td:
        # four processes released together race for the runner lock: exactly one may hold it
        prog = ("import sys, time; sys.path.insert(0, sys.argv[1]); import jobs\n"
                "q = jobs.Queue(sys.argv[2]); t = float(sys.argv[3])\n"
                "time.sleep(max(0, t - time.time()))\n"
                "try:\n    q.lock(); b = time.time(); time.sleep(1.5); e = time.time(); q.unlock(); print('HELD', b, e)\n"
                "except jobs.JobError:\n    print('REFUSED')\n")
        wins = []
        for trial in range(5):
            go = time.time() + 1.0
            ps = [subprocess.Popen([sys.executable, "-c", prog, os.path.join(REPO, "tools"), td, str(go)],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for _ in range(4)]
            outs = [p.communicate(timeout=60) for p in ps]
            # no two holds overlap; on Windows a contender may take the lock after the holder let go,
            # since msvcrt lock waits retry once a second (#400), so this counts overlaps, not holders
            holds = sorted((float(o.split()[1]), float(o.split()[2])) for o, _ in outs if o.startswith("HELD"))
            overlap = any(b < e for (_, e), (b, _) in zip(holds, holds[1:]))
            wins.append(1 if holds and not overlap else f"{len(holds)} holders, overlap={overlap}")
            if any(e.strip() for _, e in outs):
                wins.append(f"stderr: {[e[-200:] for _, e in outs if e.strip()]}")
        check(wins == [1] * 5, f"of four simultaneous runners, one holds the lock at a time ({wins})")
        q = jobs.Queue(td)
        check(not os.path.exists(q.lock_file), "the holder released the lock")
        setup, _ = jobs.tree_setup(TREE)
        q.add_batch("a", setup, [("Kh9h4h", 1), ("As7d2c", 1)], 0.5, None, None, "no_rivers", None)
        with open(os.path.join(q.jobs_dir, "00002.json"), "w") as f:
            f.write("")  # cut short by a crash
        js = q.jobs()
        check([j["id"] for j in js] == ["00001"], f"a damaged job file is left out, the rest still list ({js})")
        check(raises(q.job, "00002"), "reading the damaged job itself is a JobError")
        os.remove(os.path.join(q.jobs_dir, "00002.json"))
        for bad in ("x.", "x ", "a b."):
            check(raises(q.add_batch, bad, setup, [("Kh9h4h", 1)], 0.5, None, None, "no_rivers", None),
                  f"batch name {bad!r} refused (Windows maps it onto another folder)")
        with open(os.path.join(q.batches_dir, "orph.json"), "w") as f:
            json.dump({"name": "orph"}, f)  # a batch file whose jobs were never written
        added = q.add_batch("orph", setup, [("Kh9h4h", 1)], 0.5, None, None, "no_rivers", None)
        check(len(added) == 1, "a batch file with no jobs doesn't hold its name")
    check(jobs.parse_flops("Ks5h2s Td7h2c") == [("Ks5h2s", 1.0), ("Td7h2c", 1.0)]
          and jobs.parse_flops("Ks5h2s:2 Td7h2c:0.5") == [("Ks5h2s", 2.0), ("Td7h2c", 0.5)]
          and jobs.parse_flops("Ks 5h 2s") == [("Ks5h2s", 1.0)],
          "boards separated by spaces (and a board with spaced cards)")

    print("[queue edits racing the runner]")
    with tempfile.TemporaryDirectory() as td:
        q = jobs.Queue(td)
        setup, _ = jobs.tree_setup(TREE)
        check(raises(q.add_batch, "z", setup, [("Kh9h4h", 1)], 0.5, None, 0, "no_rivers", None)
              and raises(q.add_batch, "z", setup, [("Kh9h4h", 1)], 0.5, -5, None, "no_rivers", None),
              "a limit of 0 or less is refused, not taken as no limit")
        q.add_batch("b1", setup, [("Kh9h4h", 1), ("As7d2c", 2), ("Qs8c3d", 1)], 0.5, None, None, "no_rivers", None)
        listed = q.jobs()
        q.update("00001", status="running", runner_pid=os.getpid())  # the runner starts it after the listing
        check(raises(q.remove, listed[:1]), "remove re-reads: a job that started since it was listed is refused")
        check(raises(q.move, "00001", 3), "only a queued job can be moved")
        q.update("00001", status="done", runner_pid=None)
        q.move("00003", 1)
        check(q.job("00001")["status"] == "done", "move keeps a finished job's status")
        check([j["id"] for j in q.jobs() if j["status"] == "queued"] == ["00003", "00002"], "move among queued jobs")
        q.remove([q.job("00002"), q.job("00002")])  # the same job twice: removed once, no error (API fuzz)
        check(q.update("00002", status="done") is None and raises(q.job, "00002"),
              "a status change of a removed job doesn't bring it back")
        check(jobs.run_job(q, listed[1], "/nonexistent", 1, log=lambda m: None) == "skipped",
              "the runner skips a job removed since it listed it")
        check(jobs.run_job(q, q.job("00001"), "/nonexistent", 1, log=lambda m: None) == "skipped",
              "the runner skips a job that is no longer queued")
        os.remove(os.path.join(q.batches_dir, "b1.json"))
        check(jobs.run_job(q, q.job("00003"), "/nonexistent", 1, log=lambda m: None) == "failed"
              and q.job("00003")["status"] == "failed", "a job whose batch is gone fails instead of looping")
        real = os.listdir
        os.listdir = lambda d: real(d) + ["99999.json"]  # listed, then removed before it was read
        try:
            ids = [j["id"] for j in q.jobs()]
        finally:
            os.listdir = real
        check(ids == ["00003", "00001"], f"a job removed between listing and reading is left out ({ids})")
        check(q.retry(None) == 1 and q.job("00003")["status"] == "queued", "retry --failed")
        q.update("00001", status="running", runner_pid=os.getpid())
        check(raises(q.retry, ["00001"]), "retry refuses a running job")

    print("[concurrent adds]")
    with tempfile.TemporaryDirectory() as td:
        import threading
        setup, _ = jobs.tree_setup(TREE)
        errs = []

        def add(k):
            try:
                jobs.Queue(td).add_batch(f"t{k}", setup, [("Kh9h4h", 1), ("As7d2c", 1)], 0.5, None, None,
                                          "no_rivers", None)
            except Exception as e:  # noqa: BLE001
                errs.append(e)
        ts = [threading.Thread(target=add, args=(k,)) for k in range(8)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        js = jobs.Queue(td).jobs()
        check(not errs and len(js) == 16 and len({j["id"] for j in js}) == 16,
              f"8 batches added at once get 16 distinct jobs ({len(js)} jobs, {len({j['id'] for j in js})} ids)")
        tree = os.path.join(td, "tree.txt")
        with open(tree, "w") as f:
            f.write(TREE)
        cmd = [sys.executable, os.path.join(REPO, "tools", "jobs.py"), "--queue", td]
        procs = [subprocess.Popen(cmd + ["add", f"p{k}", tree, "--flops", "Kh9h4h,As7d2c", "--no-check"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) for k in range(4)]
        outs = [p.communicate()[1] for p in procs]
        js = jobs.Queue(td).jobs()
        check(len(js) == 16 + 8 and len({j["id"] for j in js}) == 24,
              f"4 processes adding at once: distinct ids ({len(js)} jobs; {[o[-200:] for o in outs if o]})")


@contextmanager
def solver_commands(readers=None):
    """Record the commands sent by all jobs or readers started in this block."""
    import server as vserver
    commands = []

    class RecordingSolver(vserver.Solver):
        def start(self):
            super().start()
            if readers is not None:
                readers.append(self)

        def send_raw(self, line):
            commands.append(line.partition(" ")[0])
            return super().send_raw(line)

    with patch.object(vserver, "Solver", RecordingSolver):
        yield commands


def check_reader(commands, report):
    reads = [c for c in commands if c in ("set_end_string", "load_tree", "free_tree")]
    check(reads == ["set_end_string"] + ["load_tree", "free_tree"] * 3 and "list_algorithms" not in commands,
          f"{report} reuses one reader and releases each tree without device discovery")


def interrupted_reports(q, solver, prefix):
    import server as vserver
    readers = []

    def stop(done, total, board):
        if done == 1:
            check(readers[0].cmd("is_tree_present") == "false", "the callback sees the previous tree freed")
            raise jobs.JobError("cancelled")

    with solver_commands(readers):
        check(raises(jobs.write_full, q, "srp", "", solver, prefix, stop), "cancellation reaches the caller")
    check(len(readers) == 1 and readers[0].proc.poll() is not None, "a cancelled export closes its reader")

    readers.clear()

    def exit_between_boards(done, total, board):
        if done == 1:
            jobs.close_solver(readers[0])

    with solver_commands(readers):
        res = jobs.write_full(q, "srp", "", solver, prefix, exit_between_boards)
    check(res["flops"] == 3 and not res["skipped"] and len(readers) == 2
          and all(s.proc.poll() is not None for s in readers), "an exited reader is replaced before the next board")

    readers.clear()
    cmd = vserver.Solver.cmd

    def refuse_free(s, line, **kw):
        if line == "free_tree":
            raise vserver.SolverError("free_tree unsupported")
        return cmd(s, line, **kw)

    with patch.object(vserver.Solver, "cmd", refuse_free), solver_commands(readers):
        fallback = jobs.write_full(q, "srp", "", solver, prefix)
    check(fallback == res and len(readers) == 3 and all(s.proc.poll() is not None for s in readers),
          "a failed free_tree keeps the rows and falls back to a fresh reader")


def integration(solver):
    print("[run]")
    with tempfile.TemporaryDirectory() as td:
        qdir = os.path.join(td, "q")
        tree = os.path.join(td, "tree.txt")
        with open(tree, "w") as f:
            f.write(TREE)

        def cli(*a):
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = jobs.main(["--queue", qdir] + list(a))
            return rc, buf.getvalue()

        with solver_commands() as commands:
            rc, out = cli("add", "srp", tree, "--flops", "Kh9h4h,As7d2c,Qs8c3d", "--max-iters", "30",
                          "--solver", solver)
        check("estimate_schematic_tree" in commands and "list_algorithms" not in commands,
              "batch validation skips device discovery")
        check(rc == 0 and "queued 3 jobs" in out and "ignoring 3 run command" in out and "tree OK on Kh9h4h" in out,
              out.strip())
        badtree = os.path.join(td, "bad.txt")
        with open(badtree, "w") as f:
            f.write(TREE + "add_line 30 20\n")
        rc, out = cli("add", "nope", badtree, "--flops", "Kh9h4h", "--solver", solver)
        check(rc == 2 and not os.path.exists(os.path.join(qdir, "batches", "nope.json")),
              "add rejects a tree that does not build")
        with solver_commands() as commands:
            rc, out = cli("run", "00002", "--solver", solver, "--threads", "2")
        check("list_algorithms" in commands and "go" in commands, "actual solves still discover devices")
        check(rc == 0 and "1 done" in out, "run one job by id")
        q = jobs.Queue(qdir)
        st = [j["status"] for j in q.jobs()]
        check(st == ["queued", "done", "queued"], f"only that job ran {st}")
        j = q.job("00002")
        r = j["result"]
        check(os.path.getsize(j["out"]) > 0 and 0 < r["iterations"] <= 30 and r["exploitability"] >= 0,
              f"result recorded and saved ({r})")
        # the save opens and is the job's tree
        p = subprocess.run([solver], input=f'set_end_string END\nload_tree "{j["out"]}"\nshow_node r\nexit\n',
                           capture_output=True, text=True, timeout=120)
        check("load_tree ok!" in p.stdout and "As 7d 2c" in p.stdout and "INCOMPLETE_TREE" in p.stdout,
              "the save loads: right board, no_rivers")
        rc, out = cli("run", "00002", "--solver", solver)
        check(rc == 2, "a finished job is not re-run without retry")
        with open(q.stop_file, "w") as f:
            f.write("after")
        rc, out = cli("run", "--solver", solver, "--limit", "1", "--threads", "2")
        check(rc == 0 and "1 done" in out, "a stale stop request from before the run is ignored")
        rc, out = cli("run", "--solver", solver, "--threads", "2")
        check(rc == 0 and "1 done" in out and all(j["status"] == "done" for j in q.jobs()), "run the rest")
        rc, out = cli("add", "bad", tree, "--flops", "Kh9h4h", "--max-iters", "5", "--no-check")
        bad = q.jobs("bad")[0]
        b = q.batch("bad")
        b["setup"].append("add_line 30 20")  # an illegal amount: build_tree fails
        jobs._write_json(os.path.join(q.batches_dir, "bad.json"), b)
        rc, out = cli("run", "--solver", solver)
        check(rc == 1 and q.job(bad["id"])["status"] == "failed" and q.job(bad["id"])["error"],
              "a failing job is marked failed with its error")
        rc, out = cli("retry", "--failed")
        check(q.job(bad["id"])["status"] == "queued", "retry --failed")
        rc, out = cli("export", "srp")
        rows = out.strip().splitlines()
        check(len(rows) == 4 and rows[0].startswith("id,board,weight") and "Kh9h4h" in out, "export CSV")
        check(rows[0].endswith("freq_b50,freq_c"), f"export has the root action columns ({rows[0]})")

        print("[report]")
        with solver_commands() as commands:
            rep = jobs.report(q, "srp", solver)
        check(not commands, "a cached root report starts no reader")
        check(rep["actions"] == ["b50", "c"] and rep["labels"] == ["bet 50 (50%)", "check"] and rep["player"] == "OOP",
              f"root actions {rep['labels']}")
        check(len(rep["rows"]) == 3 and all(abs(sum(x["freqs"]) - 1) < 1e-4 for x in rep["rows"]),
              "each flop's root frequencies sum to 1")
        w = [x["weight"] * x["mass"] for x in rep["rows"]]
        want = sum(wi * x["freqs"][0] for wi, x in zip(w, rep["rows"])) / sum(w)
        check(abs(rep["total"]["freqs"][0] - want) < 1e-9 and rep["total"]["flops"] == 3 and
              rep["total"]["weight"] == sum(x["weight"] for x in rep["rows"]),
              "the average weights each flop by weight x matchup mass (#323)")
        want_ev = sum(wi * x["ev_oop"] for wi, x in zip(w, rep["rows"])) / sum(w)
        check(abs(rep["total"]["ev_oop"] - want_ev) < 1e-9, "EVs are averaged with the same weights")
        check(len({round(x["mass"], 3) for x in rep["rows"]}) > 1, "boards block different numbers of matchups")
        # independently: freqs = sum over hands of reach x (opponent reach over unblocked combos) x strategy
        import server as vserver
        s = vserver.Solver(solver)
        try:
            j = q.job("00001")
            s.cmd(f'load_tree "{j["out"]}"')
            order = s.cmd("show_hand_order").split()
            ro = [float(x) for x in s.cmd("show_range OOP r:0").split()]
            ri = [float(x) for x in s.cmd("show_range IP r:0").split()]
            st = [[float(x) for x in l.split()] for l in s.cmd("show_strategy r:0").splitlines() if l.strip()]
            got = jobs.root_summary(s)  # from the save, as the checks below read it
        finally:
            jobs.close_solver(s)
        card_mass = {}
        for h, r in zip(order, ri):
            for c in (h[:2], h[2:]):
                card_mass[c] = card_mass.get(c, 0.0) + r
        tot_ip = sum(ri)
        num, den = [0.0] * len(st), 0.0
        for i, h in enumerate(order):
            if ro[i] <= 0:
                continue
            # opponent mass not sharing a card: total - each card's mass + the identical combo (counted twice)
            m = ro[i] * (tot_ip - card_mass.get(h[:2], 0) - card_mass.get(h[2:], 0) + ri[i])
            den += m
            for a in range(len(st)):
                num[a] += m * st[a][i]
        check(abs(got["mass"] - den) < 1e-3 * den and max(abs(num[a] / den - got["freqs"][a]) for a in range(len(st))) < 1e-5,
              f"root freqs are reach x matchups weighted ({got['freqs']} vs {[n / den for n in num]})")
        # a summary from before #323 (no mass, reach-weighted freqs) is re-read from the save
        j = q.job("00003")
        j["result"]["root"].pop("mass")
        q.save(j)
        jobs.report(q, "srp", solver)
        check("mass" in q.job("00003")["result"]["root"], "a summary without a matchup mass is re-read")
        # jobs finished before root summaries existed: the report reads their saves
        before = q.job("00001")["result"]["root"]
        for j in q.jobs("srp"):
            j["result"].pop("root")
            q.save(j)
        with solver_commands() as commands:
            rep2 = jobs.report(q, "srp", solver)
        check_reader(commands, "root report")
        got = q.job("00001")["result"].get("root")
        check(got and got["actions"] == before["actions"] and
              max(abs(a - b) for a, b in zip(got["freqs"], before["freqs"])) < 1e-3,
              f"root summary recomputed from the save ({before['freqs']} vs {got and got['freqs']})")
        # a save that can't be read: the failure is kept, so the next report doesn't load it again
        for j in q.jobs("srp"):
            j["result"].pop("root")
            q.save(j)
        j = q.job("00002")
        good_out, j["out"] = j["out"], os.path.join(td, "broken.cfr")
        with open(j["out"], "w") as f:
            f.write("not a save")
        q.save(j)
        with solver_commands() as commands:
            partial = jobs.report(q, "srp", solver)
        check(commands.count("set_end_string") == 2 and commands.count("free_tree") == 2
              and partial["rows"][::2] == rep2["rows"][::2], "a bad middle save leaves both good boards intact")
        err = q.job("00002")["result"].get("root_error")
        check(bool(err) and "root" not in q.job("00002")["result"], f"a failed read is recorded ({err!r})")
        os.remove(j["out"])
        with open(j["out"], "w") as f:
            f.write("still not a save")
        os.chmod(j["out"], 0)  # a second load attempt would now fail differently
        jobs.report(q, "srp", solver)
        check(q.job("00002")["result"].get("root_error") == err, "a recorded failure isn't retried")
        os.chmod(j["out"], 0o644)
        j = q.job("00002")
        j["out"] = good_out
        j["result"].pop("root_error")
        q.save(j)
        # retried while the report reads its save: the report must not write the old result back
        done = q.job("00002")
        done["result"].pop("root", None)
        q.save(done)
        real = jobs.root_summary

        def retried_meanwhile(s):
            q.retry(["00002"])
            return real(s)
        jobs.root_summary = retried_meanwhile
        try:
            jobs.report(q, "srp", solver)
        finally:
            jobs.root_summary = real
        j = q.job("00002")
        check(j["status"] == "queued" and j["result"] is None, f"a job retried during the read stays queued ({j['status']})")
        q.save(done)  # done again, for the checks below (they re-read its root from the save)
        rc, out = cli("report", "srp", "--solver", solver, "--csv", os.path.join(td, "r.csv"))
        check(rc == 0 and "weighted" in out and "bet 50 (50%)" in out, "report CLI")
        with open(os.path.join(td, "r.csv")) as f:
            lines = f.read().strip().splitlines()
        check(len(lines) == 5 and lines[-1].startswith("weighted"), "report CSV")
        check(lines[0].endswith("high,suits,pairing,straight"), f"report CSV has the texture columns ({lines[0]})")

        print("[report at a line (#325)]")
        check(jobs.parse_line("r:0:b50:c:2d") == ["b50", "c", "*"] and jobs.parse_line("B50, c *") == ["b50", "c", "*"]
              and jobs.parse_line("") == [] and jobs.parse_line("r:0") == [] and raises(jobs.parse_line, "b50 x7"),
              "line parsing: node ids, spaces/commas, a card means every card")
        root = jobs.report(q, "srp", solver)
        check(raises(jobs.line_report, q, "srp", "b50", None), "a line report needs the solver (it reads the saves)")
        with solver_commands() as commands:
            lr = jobs.line_report(q, "srp", "r:0:b50", solver)
        check_reader(commands, "line report")
        check(lr["player"] == "IP" and lr["facing"] == 50 and lr["labels"] == ["raise 100 (25%)", "call", "fold"], f"facing a bet: fold, call, raise ({lr['labels']})")
        check(len(lr["rows"]) == 3 and all(abs(sum(x["freqs"]) - 1) < 1e-4 and x["cards"] is None for x in lr["rows"]),
              "one row per flop, frequencies sum to 1")
        bi = root["actions"].index("b50")
        by_board = {x["board"]: x for x in root["rows"]}
        # the node right after OOP's bet: its Global % is the matchup-weighted bet frequency at the root
        check(all(abs(x["global"] - by_board[x["board"]]["freqs"][bi]) < 2e-3 for x in lr["rows"]),
              f"Global % after the first action = its root frequency "
              f"({[(x['global'], by_board[x['board']]['freqs'][bi]) for x in lr['rows']]})")
        w = [x["weight"] * x["mass"] for x in lr["rows"]]
        check(abs(lr["total"]["freqs"][1] - sum(wi * x["freqs"][1] for wi, x in zip(w, lr["rows"])) / sum(w)) < 1e-9,
              "the line's total weights flops by weight x the line's mass")
        rm = [x["weight"] * x["root_mass"] for x in lr["rows"]]
        check(abs(lr["total"]["global"] - sum(r * x["global"] for r, x in zip(rm, lr["rows"])) / sum(rm)) < 1e-9,
              "the total Global % weights flops by their root mass")
        check(all(abs(x["global"] * x["root_mass"] - x["mass"]) < 1e-3 * x["root_mass"] for x in lr["rows"]),
              "Global % = the line's matchups over the root's")
        check(all("r:0" not in k and "b50" in k for k in q.job("00001")["result"]["lines"]), "the result is cached in the job")
        lr2 = jobs.line_report(q, "srp", "b50", None)  # cached: no solver needed
        check(lr2["rows"] == lr["rows"], "a second report at the line reads the cache")

        tl = jobs.line_report(q, "srp", "c c 2d", solver)
        x = tl["rows"][0]
        check(tl["line"] == "c:c:*" and tl["player"] == "OOP" and all(len(r["cards"]) == 49 for r in tl["rows"]),
              f"a turn line: one row per turn card ({[len(r['cards'] or []) for r in tl['rows']]})")
        m = sum(c["mass"] for c in x["cards"])
        check(abs(x["global"] - sum(c["global"] for c in x["cards"]) / 49) < 1e-9 and
              all(abs(x["freqs"][a] - sum(c["mass"] * c["freqs"][a] for c in x["cards"]) / m) < 1e-9
                  for a in range(len(tl["actions"]))) and
              abs(x["ev_oop"] - sum(c["mass"] * c["ev_oop"] for c in x["cards"]) / m) < 1e-6,
              "a flop's row: cards weighted by their mass, Global % their plain mean (PioViewer's turn report)")
        check(len({c["cards"][0] for c in x["cards"]}) == 49 and not set(x["board"][i:i + 2] for i in (0, 2, 4))
              & {c["cards"][0] for c in x["cards"]}, "the turn cards are the 49 cards off the flop")
        calls = []
        check(len(jobs.line_uncached(q, "srp", "c")) == 3 and len(jobs.line_uncached(q, "srp", "")) == 3,
              "line_uncached: the done jobs without this line cached")
        with solver_commands() as commands:
            jobs.line_report(q, "srp", "c", solver, skip={j["id"]: "skip" for j in q.jobs("srp")})
        check(not commands, "skipping every uncached line starts no reader")
        jobs.line_report(q, "srp", "c", solver, progress=lambda d, t, b: calls.append((d, t, b)))
        check([c[:2] for c in calls] == [(0, 3), (1, 3), (2, 3), (3, 3)] and calls[-1][2] is None
              and all(c[2] for c in calls[:-1]) and jobs.line_uncached(q, "srp", "c") == [],
              f"progress: before each save read, then once at the end ({calls})")
        calls.clear()
        with solver_commands() as commands:
            jobs.line_report(q, "srp", "c", solver, progress=lambda d, t, b: calls.append((d, t, b)))
        check(not commands and calls == [(0, 0, None)], f"a cached line starts no reader ({calls})")
        print("[report: per hand (#336)]")
        hr = jobs.line_report(q, "srp", "", solver, root=True)
        check(hr["line"] == "" and len(hr["rows"]) == 3 and hr["hands"]["OOP"] and hr["hands"]["IP"],
              "the root through the line path, with hands")
        check({x["hand"] for x in hr["hands"]["OOP"]} <= {"AA", "KK", "QQ", "AKs", "AKo", "AQs"}
              and {x["hand"] for x in hr["hands"]["IP"]} <= {"JJ", "TT", "AQs", "AQo", "KQs", "KQo"},
              f"classes from the ranges ({[x['hand'] for x in hr['hands']['OOP']]})")
        # one job's sums, independently: per combo from show_hand_order, calc_ev and calc_eq_node
        s = vserver.Solver(solver)
        try:
            s.cmd(f'load_tree "{q.job("00001")["out"]}"')
            order = s.cmd("show_hand_order").split()
            ev = [l.split() for l in s.cmd("calc_ev OOP r:0").splitlines()]
            eq = s.cmd("calc_eq_node OOP r:0").splitlines()[0].split()
        finally:
            jobs.close_solver(s)
        want = {}
        for i, h in enumerate(order):
            m, v, e = float(ev[1][i]), float(ev[0][i]), float(eq[i])
            if m > 0:
                a = want.setdefault(vserver.combo_class(h), [0.0, 0.0, 0.0])
                a[0] += m
                a[1] += m * v
                a[2] += m * e
        got = q.job("00001")["result"]["lines"][""]["hands"]["OOP"]
        check(set(got) == set(want) and all(abs(got[c][k] - want[c][k]) <= 1e-5 * max(1, abs(want[c][k]))
                                            for c in want for k in range(3)),
              f"per-class sums of matchups, matchups x EV, matchups x equity ({list(want)[:3]})")
        # over the batch: weight x matchups, EQR = EV / (equity x pot)
        cache = [(j["weight"], j["result"]["lines"][""]["hands"]["OOP"]) for j in q.jobs("srp")]
        x = hr["hands"]["OOP"][0]
        m = sum(w * hs[x["hand"]][0] for w, hs in cache if x["hand"] in hs)
        mev = sum(w * hs[x["hand"]][1] for w, hs in cache if x["hand"] in hs)
        check(abs(x["ev"] - mev / m) < 1e-3 and abs(x["matchups"] - m) < 1e-3 * m
              and abs(x["eqr"] - x["ev"] / (x["equity"] * hr["pot"])) < 1e-5
              and abs(x["ev_pct"] - 100 * x["ev"] / hr["pot"]) < 1e-3,
              f"class figures over the batch ({x})")
        check([y["ev"] for y in hr["hands"]["OOP"]] == sorted((y["ev"] for y in hr["hands"]["OOP"]), reverse=True),
              "best EV first")
        tl2 = jobs.line_report(q, "srp", "c c *", solver)
        check(tl2["hands"]["OOP"] and tl2["hands"]["IP"], "a turn line has hands too")
        rc, out = cli("report", "srp", "--hands", os.path.join(td, "h.csv"), "--solver", solver)
        with open(os.path.join(td, "h.csv")) as f:
            hl = f.read().splitlines()
        check(rc == 0 and "at the root" in out and "Preflop Hands OOP" in hl and "Preflop Hands IP" in hl
              and hl[hl.index("Preflop Hands OOP") + 1].startswith("Hand,EV,Equity,Equity Realization,Matchups"),
              f"--hands writes PioViewer's handsEV layout ({rc}, {hl[:3]})")
        print("[report: per-combo Full files (#346)]")
        pre = os.path.join(td, "rep")
        interrupted_reports(q, solver, pre)
        with solver_commands() as commands:
            rc, out = cli("report", "srp", "--full", pre, "--solver", solver)
        check_reader(commands, "full export")
        with open(pre + "_OOP_Full.csv") as f:
            fo = list(csv.reader(f))
        with open(pre + "_IP_Full.csv") as f:
            fi = list(csv.reader(f))
        check(rc == 0 and fo[0] == ["Flop", "Hand", "Weight OOP", "OOP EV", "bet 50 (50%) freq", "check freq", "EV chips"]
              and fi[0] == ["Flop", "Hand", "Weight IP", "IP EV", "EV chips"], f"Full headers ({fo[0]}, {fi[0]})")
        check(all(abs(float(r[4]) + float(r[5]) - 100) < 0.05 for r in fo[1:]), "the actor's frequencies sum to 100")
        # independently: the combos with weight on Kh9h4h, from show_range of the save
        s = vserver.Solver(solver)
        try:
            s.cmd(f'load_tree "{q.job("00001")["out"]}"')
            order = s.cmd("show_hand_order").split()
            ro = [float(x) for x in s.cmd("show_range OOP r:0").split()]
        finally:
            jobs.close_solver(s)
        board = {"Kh", "9h", "4h"}
        want = {h: w for h, w in zip(order, ro) if w > 0 and h[:2] not in board and h[2:] not in board}
        got = {r[1]: float(r[2]) for r in fo[1:] if r[0] == "Kh 9h 4h"}
        check(set(got) == set(want) and all(abs(got[h] - want[h]) < 1e-3 for h in want),
              f"one row per combo in range, weight = show_range ({len(got)} vs {len(want)})")
        check(len({r[0] for r in fo[1:]}) == 3 and "full: " in out, "every flop")
        rc, out = cli("report", "srp", "--line", "c c *", "--full", pre + "t", "--solver", solver)
        with open(pre + "t_OOP_Full.csv") as f:
            ft = list(csv.reader(f))
        check(rc == 0 and ft[0][:3] == ["Flop", "Turn", "Hand"] and all(len(r[1]) == 2 for r in ft[1:])
              and len({(r[0], r[1]) for r in ft[1:]}) == 3 * 49, f"a turn line: one block per flop and turn ({ft[0]})")
        print("[report: review fixes (#352)]")
        # re-reading an old root summary keeps line results cached meanwhile
        j = q.job("00002")
        j["result"]["root"].pop("mass")
        q.save(j)
        real = jobs.root_summary

        def cache_meanwhile(s):
            x = q.job("00002")
            x["result"]["lines"]["meanwhile"] = {"error": "cached during the read"}
            q.save(x)
            return real(s)
        jobs.root_summary = cache_meanwhile
        try:
            jobs.report(q, "srp", solver)
        finally:
            jobs.root_summary = real
        r2 = q.job("00002")["result"]
        check("mass" in r2["root"] and "meanwhile" in r2["lines"], "the root re-read doesn't drop lines cached meanwhile")
        r2["lines"].pop("meanwhile")
        x = q.job("00002")
        x["result"] = r2
        q.save(x)
        # Full files: every save failing still gives headers, and the CLI says so
        with tempfile.TemporaryDirectory() as td2:
            q2 = jobs.Queue(td2)
            setup, _ = jobs.tree_setup(TREE)
            q2.add_batch("gone", setup, [("Kh9h4h", 1)], 0.5, None, None, "no_rivers", None)
            q2.update("00001", status="done", finished=1.0, out=os.path.join(td2, "missing.cfr"), result={})
            res = jobs.write_full(q2, "gone", "", solver, os.path.join(td2, "g"))
            with open(os.path.join(td2, "g_OOP_Full.csv")) as f:
                hdr = f.read().splitlines()
            check(res["flops"] == 0 and res["skipped"] and hdr == ["Flop,Hand,Weight OOP,OOP EV,EV chips"],
                  f"no flop read: headers only ({hdr}, {res})")
        bad = jobs.line_report(q, "srp", "b77", solver)
        check(all(r["freqs"] is None and "no action b77" in r["error"] for r in bad["rows"]) and not bad["total"],
              f"an action not in the tree is reported per flop ({bad['rows'][0]['error']})")
        check(jobs.line_report(q, "srp", "", solver)["rows"] == root["rows"], "the empty line is the root report")
        rc, out = cli("report", "srp", "--line", "r:0:c:c:Ts", "--solver", solver, "--cards",
                      "--csv", os.path.join(td, "l.csv"))
        with open(os.path.join(td, "l.csv")) as f:
            lines = f.read().strip().splitlines()
        check(rc == 0 and "OOP at r:0:c:c:*" in out and lines[0].startswith("Flop,Turn,Weight,Global %,OOP EV,IP EV")
              and len(lines) == 1 + 3 * 50 + 1 and lines[-1].startswith(","),
              f"line report CLI and PioViewer-shaped CSV ({rc}, {len(lines)} lines)")

        print("[report: flop textures]")
        T = jobs.TEXTURES
        cases = {"Kh9h4h": ("K", "monotone", "unpaired", "no straight"),
                 "As2d3c": ("A", "rainbow", "unpaired", "straight possible"),       # the ace plays low
                 "QsJsTd": ("Q", "two-tone", "unpaired", "straight possible"),
                 "8c8d2h": ("9 or lower", "rainbow", "paired", "paired (no 3-card straight)"),
                 "7h7d7c": ("9 or lower", "rainbow", "trips", "paired (no 3-card straight)"),
                 "Ah9c5d": ("A", "rainbow", "unpaired", "no straight"),
                 "Td7c6s": ("T", "rainbow", "unpaired", "straight possible")}
        for b, want in cases.items():
            got = tuple(T[k][1](b) for k in ("high", "suits", "pairing", "straight"))
            check(got == want, f"{b}: {got}")
        g = rep["groups"]["suits"]
        check(sum(x["flops"] for x in g) == 3 and abs(sum(x["weight"] for x in g) - rep["total"]["weight"]) < 1e-9,
              "the texture groups cover every flop once")
        for x in g:
            mine = [r for r in rep["rows"] if jobs.texture_suits(r["board"]) == x["key"]]
            want = sum(r["weight"] * r["mass"] * r["freqs"][0] for r in mine) / sum(r["weight"] * r["mass"] for r in mine)
            check(abs(x["freqs"][0] - want) < 1e-9, f"group {x['key']}: weight x mass average of its {len(mine)} flops")
        rows = [{"board": "Kh9h4h", "weight": 1, "freqs": [1, 0], "ev_oop": 1, "ev_ip": 0},
                {"board": "Qh8h3h", "weight": 1, "freqs": None, "ev_oop": None, "ev_ip": None}]
        g1 = jobs.group_rows(rows, "suits", 2)
        check(g1 == [{"key": "monotone", "freqs": [1.0, 0.0], "weight": 1, "flops": 1, "ev_oop": 1.0, "ev_ip": 0.0,
                      "boards": ["Kh9h4h"]}], f"a group lists only the flops in its average ({g1})")
        rc, out = cli("report", "srp", "--solver", solver, "--by", "suits")
        check(rc == 0 and "by suits:" in out, "report --by suits")
        rc, out = cli("list")
        check(rc == 0 and "3 done" in out and "1 queued" in out, out.strip().splitlines()[-1])
        rc, out = cli("show", "00001")
        check(json.loads(out)["board"] == "Kh9h4h", "show")


# A stand-in solver whose build_tree takes a minute (UPI framing only: every command answers ok).
SLOW_BUILD = """#!/usr/bin/env python3
import sys, time
end = "END"
for line in sys.stdin:
    cmd = line.split()[0] if line.split() else ""
    if cmd == "set_end_string":
        end = line.split()[1]
    if cmd == "build_tree":
        time.sleep(60)
    print(cmd + " ok!" if cmd != "show_version" else "slow-build 0", flush=True)
    print(end, flush=True)
"""


def stop_during_build():
    """stop --now while build_tree runs ends the solver at once and re-queues the job (#256)."""
    print("[stop --now during the tree build]")
    if os.name == "nt":
        print("  skip: the stand-in solver is a script")
        return
    import threading
    import time
    with tempfile.TemporaryDirectory() as td:
        fake = os.path.join(td, "slow_solver")
        with open(fake, "w") as f:
            f.write(SLOW_BUILD)
        os.chmod(fake, 0o755)
        q = jobs.Queue(os.path.join(td, "q"))
        setup, _ = jobs.tree_setup(TREE)
        (job,) = q.add_batch("b", setup, [("Kh9h4h", 1)], 0.5, 10, None, "no_rivers", None)
        got = {}
        # a daemon: if the stop does not land, the job would wait on the stand-in forever
        t = threading.Thread(target=lambda: got.update(status=jobs.run_job(q, job, fake, 1, log=lambda m: None)),
                             daemon=True)
        t0 = time.time()
        t.start()
        time.sleep(1.5)  # well into the minute-long build
        with open(q.stop_file, "w") as f:
            f.write("after")  # after this job: the build goes on
        time.sleep(1.0)
        check(t.is_alive() and q.job(job["id"])["status"] == "running", "a stop after this job leaves the build running")
        with open(q.stop_file, "w") as f:
            f.write("now")
        t.join(30)
        took = time.time() - t0
        check(not t.is_alive() and got.get("status") == "queued", f"run_job returns queued ({got}, {took:.1f} s)")
        check(took < 15, f"without waiting for the build ({took:.1f} s of its 60)")
        # the whole run: the stop is used up, so the Jobs tab does not keep saying "stopping"
        q.retry([job["id"]])
        got.clear()
        t = threading.Thread(target=lambda: got.update(counts=jobs.run(q, None, None, None, fake, 1, log=lambda m: None)),
                             daemon=True)
        t.start()
        time.sleep(1.5)
        with open(q.stop_file, "w") as f:
            f.write("now")
        t.join(30)
        check(not t.is_alive() and not os.path.exists(q.stop_file),
              f"after a stop --now mid-build, run() ends and removes the stop request ({got})")
        j = q.job(job["id"])
        check(j["status"] == "queued" and not j.get("error") and j.get("runner_pid") is None,
              f"the job is back in the queue, not failed ({j['status']}, {j.get('error')})")


def main():
    solver = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, "solver"))
    unit()
    stop_during_build()
    integration(solver)
    if FAILS:
        print(f"{len(FAILS)} FAILED")
        return 1
    print("ALL PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
