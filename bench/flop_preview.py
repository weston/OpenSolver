#!/usr/bin/env python3
"""Grade `flop_preview` (#914): how much its flop strategy gives up, in % of the pot.

The spot is solved exactly once and saved. A candidate flop strategy then replaces one player's in that
solution, and the figure is what the other player's best response gains over what it gains against the solution
itself (`quick`; the later streets do not adapt, so it is an upper bound that one walk of the tree gives).
--locked solves the whole tree again around each locked flop strategy instead: the real loss, minutes each.

    python3 bench/flop_preview.py --spots srp_small --seconds 1,3
    python3 bench/flop_preview.py --spots srp_two_tone,srp_rainbow --iterations 200 --locked
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
BB = ("22,33,44:.73,53s,54s,55,64s:.57,65s,66:.67,75s:.23,76s,77,86s:.57,87s,88,97s:.59,98s,99,A3s:.47,A4s:.66,A5s,A7s,A8s,"
      "A9s,AJo:.57,AJs,AQo:.47,AQs:.61,ATo:.74,ATs,J9s,JTs:.65,K5s:.51,K7s:.54,K8s,K9s,KJo:.38,KJs,KQo:.41,KQs,KTs,Q9s:.74,"
      "QJo:.21,QJs,QTs,T8s:.28,T9s:.7,TT")
CO = ("44:.4,54s:.15,55,65s:.22,66,77,88,99,A2s,A3s,A4o:.42,A4s,A5o,A5s,A6s,A7o:.42,A7s,A8o:.87,A8s,A9o,A9s,AA,AJo,AJs,AKo,"
      "AKs,AQo,AQs,ATo,ATs,J8s:.49,J9s,JJ,JTo:.96,JTs,K2s:.47,K3s,K4s,K5s,K6s,K7s,K8s,K9s,KJo,KJs,KK,KQo,KQs,KTo,KTs,"
      "Q8s:.62,Q9s,QJo,QJs,QQ,QTo:.76,QTs,T9s:.54,TT")
THREE_BET = "88+,A2s-A5s,ATs+,K9s:.5,KTs+,QTs+,JTs,T9s:.5,98s:.3,AJo:.5,AQo+,KQo:.4"
CALLER = "55-TT,JJ:.6,A5s:.5,A9s:.5,ATs,AJs,AQs,KTs,KJs,KQs,QTs,QJs,JTs,T9s,98s,87s,76s,AQo,AJo:.5,KQo:.5"
NARROW = ("QQ+,AKs,AKo,A5s", "JJ,QQ,AQs,AKs,AKo,KQs")
# board, ranges, pot, stack, bets by street (% of pot), raises a street at most
SPOTS = {
    "srp_small": ("Ks7h2d", BB, CO, 650, 9700, ((33, 100), (75,), (75,)), 2),
    "srp_two_tone": ("Ts9s4h", BB, CO, 650, 9700, ((33, 100), (33, 100), (33, 100)), 3),
    "srp_rainbow": ("Ks7h2d", BB, CO, 650, 9700, ((33, 100), (33, 100), (33, 100)), 3),
    "srp_monotone": ("Jd8d3d", BB, CO, 650, 9700, ((33, 75), (75,), (75,)), 2),
    "srp_paired": ("8h8c3s", BB, CO, 650, 9700, ((33, 75), (75,), (75,)), 2),
    "3bp": ("Qh7h3c", CALLER, THREE_BET, 2100, 9000, ((33, 75), (66,), (66,)), 3),
    "flop_only": ("Ks7h2d", BB, CO, 650, 9700, ((33, 100), (), ()), 2),     # no betting later: no approximation
    "flop_turn": ("Ks7h2d", BB, CO, 650, 9700, ((33, 100), (75,), ()), 2),
    "4bp_narrow": ("Kd9c4s", *NARROW, 4500, 7800, ((33, 66), (66,), (66,)), 3),
}


def lines(stack, pot, bets, cap):
    """add_line lists (chips in since the start): each street's bets, raises of 70%, all-in once it is 1.5 pots or less."""
    out = []

    def street(i, base, commit, player, raises, line):
        other, behind = 1 - player, stack - base
        facing, size = commit[other] - commit[player], pot + 2 * base + sum(commit)

        def close(at):
            line2 = line + [at]
            if i < 2 and at < stack:
                street(i + 1, at, [0, 0], 0, 0, line2)
            else:
                out.append(line2)
        if facing:
            close(base + commit[other])
        elif player:
            close(base + commit[player])
        else:
            street(i, base, commit, 1, raises, line + [base + commit[0]])
        if commit[other] >= behind or raises >= cap:
            return
        to = [commit[other] + round(.7 * (size + facing))] if facing else [round(b * size / 100) for b in bets[i]]
        if behind - commit[player] <= 1.5 * size:
            to = [behind if t >= .75 * behind else t for t in to] + [behind]
        for t in sorted({t for t in to if t <= behind}):
            c = list(commit)
            c[player] = t
            street(i, base, c, other, raises + 1, line + [base + t])
    street(0, 0, [0, 0], 0, 0, [])
    return out


class Upi:
    def __init__(self, exe, threads):
        self.p = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
        self("set_end_string END")
        self(f"set_threads {threads}")

    def __call__(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        out, block = [], False
        for row in self.p.stdout:
            row = row.rstrip("\n")
            if row.startswith("SOLVER:"):
                block = row == "SOLVER:"
            elif row == "END":
                if not block:
                    break
                block = False
            elif not block:
                out.append(row)
        if out and out[0].startswith("ERROR"):
            raise SystemExit(f"{line[:80]}: {out[0]}")
        return out

    def setup(self, spot):
        self("ignore_mem_check on")   # a cloud machine may show its memory only as it is used
        board, oop, ip, pot, stack, bets, cap = SPOTS[spot]
        for line in (f"set_range OOP {oop}", f"set_range IP {ip}", f"set_board {board}", f"set_pot 0 0 {pot}",
                     f"set_eff_stack {stack}", "clear_lines"):
            self(line)
        for l in lines(stack, pot, bets, cap):
            self("add_line " + " ".join(map(str, l)))

    def results(self):
        return [float(l.split(": ")[1]) for l in self("calc_results")[:5]]

    def close(self):
        self.p.kill()
        self.p.wait()


def preview(u, args):
    """{node: (player, rows as text)} and the header lines of one flop_preview."""
    out = u("flop_preview " + " ".join(map(str, args)))
    head, nodes, i = {}, {}, 0
    while i < len(out) and ": " in out[i]:
        k, v = out[i].split(": ")
        head[k], i = v, i + 1
    while i < len(out):
        node, player, n = out[i].split()
        nodes[node] = (int(player == "IP"), out[i + 1:i + 1 + int(n)])
        i += 1 + int(n)
    return nodes, head


def fill(rows):
    """Hands that are in no range get an even mix: set_strategy wants rows that add up."""
    rows = [list(map(float, r.split())) for r in rows]
    for h in range(1326):
        s = sum(r[h] for r in rows)
        for r in rows:
            r[h] = r[h] / s if s > 1e-6 else 1 / len(rows)
    return [" ".join(f"{x:.6g}" for x in r) for r in rows]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--solver", default=str(ROOT / "solver"))
    p.add_argument("--spots", default="srp_small")
    p.add_argument("--seconds", default="", help="time budgets, e.g. 1,3")
    p.add_argument("--iterations", default="", help="or iteration counts (the same result on every run)")
    p.add_argument("--deal", default="", help="turns,rivers dealt an iteration, for experiments; several: 12,4:6,8")
    p.add_argument("--threads", type=int, default=8)
    p.add_argument("--accuracy", type=float, default=.1, help="of the exact solve, %% of pot")
    p.add_argument("--locked", action="store_true")
    p.add_argument("--cache", default=os.path.join(tempfile.gettempdir(), "flop-preview-ref"))
    a = p.parse_args()
    os.makedirs(a.cache, exist_ok=True)
    budgets = [(float(s), 0) for s in a.seconds.split(",") if s] + [(600, int(i)) for i in a.iterations.split(",") if i]
    deals = [d.split(",") for d in a.deal.split(":") if d] or [[]]
    for spot in a.spots.split(","):
        pot = SPOTS[spot][3]
        ref = Upi(a.solver, 0)
        saved = Path(a.cache) / f"{spot}.cfr"
        t = time.time()
        if saved.exists():
            ref(f'load_tree "{saved}" full')
        else:
            ref.setup(spot)
            ref("build_tree")
            ref(f"set_accuracy {a.accuracy * pot / 100}")
            ref("go")
            ref("wait_for_solver")
            ref(f'dump_tree "{saved}"')
        base = ref.results()
        print(f"{spot}: exact to {100 * base[4] / pot:.2f}% of pot, EV {base[0]:.1f} / {base[1]:.1f} ({time.time() - t:.0f} s)", flush=True)
        quick = Upi(a.solver, a.threads)
        quick.setup(spot)
        for deal in deals:
            for seconds, its in budgets:
                nodes, head = preview(quick, [seconds, its, *(f"{k}={v}" for k, v in zip(("turns", "rivers"), deal))])
                loss = []
                for q in (0, 1):
                    mine = {n: fill(r) for n, (pl, r) in nodes.items() if pl == q}
                    if a.locked:
                        u = Upi(a.solver, 0)
                        u.setup(spot)
                        u("build_tree")
                        for n, r in mine.items():
                            u(f"set_strategy {n} " + " ".join(r))
                            u(f"lock_node {n}")
                        u(f"set_accuracy {a.accuracy * pot / 100}")
                        u("go")
                        u("wait_for_solver")
                        loss.append(100 * (base[q] - u.results()[q]) / pot)
                        u.close()
                        continue
                    kept = {n: ref("show_strategy " + n) for n in mine}
                    for n, r in mine.items():
                        ref(f"set_strategy {n} " + " ".join(r))
                    loss.append(100 * (ref.results()[2 + 1 - q] - base[2 + 1 - q]) / pot)
                    for n, r in kept.items():
                        ref(f"set_strategy {n} " + " ".join(fill([x for x in r if x.strip()])))
                print(f"  {'locked' if a.locked else 'quick'} {seconds if not its else ''}{'s' if not its else f'{its} it'} "
                      f"{','.join(deal):6} loses OOP {loss[0]:6.2f} IP {loss[1]:6.2f} sum {sum(loss):6.2f} % of pot | "
                      + ", ".join(f"{k} {v}" for k, v in head.items()), flush=True)
        quick.close()
        ref.close()


if __name__ == "__main__":
    main()
