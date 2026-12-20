"""
make_calls.py - turn recordings of indirect calls into recompiler/calls/<main build id>.txt.

    python tools/hot/make_calls.py RECORDING... --from DUMP/exefs [--exefs DUMP/exefs ...]

A recording comes from the app with LAA_RECORD_CALLS=file (env.txt): lines "site target count", the instruction
before the return address in X30 and the function recomp_call_addr called, counted (runtime/recomp_runtime.c).
Recordings are added up. Two kinds of calls show up:
- a BLR (an indirect call): the site is the BLR. Line "site target": recomp.py calls target directly there when it
  is the one (the lookup for any other).
- an indirect tail call (a BR to another function, in a function F that was called by BL; PLT stubs, thunks): the
  site is that BL, so F is the BL's target. Line "tail F target": F's indirect tail calls go to target directly.
A tail call keeps X30, so a site's counts also hold the tail calls of the function it called (F at 50%, the function
F tail-called at 50%): of the targets about as common as the most common one, a function that has a BR of its own
(so it made such tail calls) is taken. A site needs --min calls, its target --share of them.

The recordings are of the game version --from names. 1.0.0 and 1.0.1 (= 1.1.0) have the same functions in the same
order, so for another version (--exefs) a site is moved by its function's number and its offset in it, when the two
functions are the same size, and functions by their number.
"""
import argparse
import bisect
import os
import sys
from collections import defaultdict

REPO = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
sys.path.insert(0, os.path.join(REPO, "recompiler"))
from recomp import load  # noqa: E402
from discover import discover  # noqa: E402


def word(img, addr):
    try:
        return img.u32(addr)
    except Exception:
        return None


def is_blr(w):
    return w is not None and (w & 0xFFFFFC1F) == 0xD63F0000


def is_bl(w):
    return w is not None and w >> 26 == 0b100101


def bl_target(w, pc):
    off = w & 0x3FFFFFF
    return pc + ((off - (1 << 26) if off >> 25 else off) << 2)


class Game:
    def __init__(self, exefs):
        self.img = load(exefs, 0x8000000)
        fs = discover(self.img).funcs
        self.funcs = sorted(fs)
        self.size = {a: fs[a][1] for a in self.funcs}
        self.index = {a: i for i, a in enumerate(self.funcs)}
        self.main_id = next(m.build_id[:8].hex().upper() for m in self.img.modules if m.name == "main")
        self._br = {}

    def has_br(self, f):
        """Does function f have a BR (a jump through a register: tail calls, jump tables)?"""
        if f not in self._br:
            self._br[f] = any((word(self.img, a) or 0) & 0xFFFFFC1F == 0xD61F0000
                              for a in range(f, f + self.size.get(f, 0), 4))
        return self._br[f]

    def func_of(self, addr):
        k = bisect.bisect_right(self.funcs, addr) - 1
        return k if k >= 0 and self.funcs[k] <= addr < self.funcs[k] + self.size[self.funcs[k]] else None


def pick(game, targets, need_min, share):
    n = sum(targets.values())
    if n < need_min:
        return None, 0
    top = max(targets.values())
    near = [t for t, c in targets.items() if c >= 0.9 * top and t in game.index]
    if not near:
        return None, 0
    t = max(near, key=lambda t: (game.has_br(t), targets[t]))
    return (t, targets[t]) if targets[t] >= share * n else (None, 0)


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("recordings", nargs="+")
    ap.add_argument("--from", dest="src", required=True, help="the exefs of the version that was recorded")
    ap.add_argument("--exefs", action="append", default=[], help="another game version's exefs (repeatable)")
    ap.add_argument("--min", type=int, default=64, help="calls a site needs (default 64)")
    ap.add_argument("--share", type=float, default=0.4, help="share of them its target needs (default 0.4)")
    ap.add_argument("--out", default=os.path.join(REPO, "recompiler", "calls"))
    args = ap.parse_args()

    counts = defaultdict(lambda: defaultdict(int))
    for path in args.recordings:
        with open(path) as f:
            for line in f:
                w = line.split()
                if len(w) == 3:
                    counts[int(w[0], 16)][int(w[1], 16)] += int(w[2])
    total = sum(sum(v.values()) for v in counts.values())

    g = Game(args.src)
    calls, tails = {}, defaultdict(lambda: defaultdict(int))
    covered = 0
    for site, targets in counts.items():
        w = word(g.img, site)
        if is_blr(w):
            t, c = pick(g, targets, args.min, args.share)
            if t is not None:
                calls[site] = t
                covered += c
        elif is_bl(w):                               # (tail calls of the function that BL called)
            f = bl_target(w, site)
            if f in g.index:
                for t, c in targets.items():
                    tails[f][t] += c
    tail = {}
    for f, targets in tails.items():
        t, c = pick(g, targets, args.min, args.share)
        if t is not None and t != f and g.has_br(f):
            tail[f] = t
            covered += c
    print(f"{len(counts)} sites, {total} calls; {len(calls)} call sites and {len(tail)} functions' tail calls chosen, "
          f"~{covered / max(total, 1):.1%} of the calls")

    os.makedirs(args.out, exist_ok=True)

    def write(main_id, calls, tail, note):
        with open(os.path.join(args.out, main_id + ".txt"), "w") as f:
            f.write(f"# indirect calls and the function each nearly always calls: {len(calls)} call sites, {len(tail)} "
                    f"functions' tail calls ({note}; tools/hot/make_calls.py)\n")
            f.writelines(f"{s:x} {t:x}\n" for s, t in sorted(calls.items()))
            f.writelines(f"tail {s:x} {t:x}\n" for s, t in sorted(tail.items()))
        print(f"{main_id}.txt: {len(calls)} call sites, {len(tail)} tail")

    write(g.main_id, calls, tail, "recorded")
    for exefs in args.exefs:
        g2 = Game(exefs)
        if g2.main_id == g.main_id:
            continue
        if len(g2.funcs) != len(g.funcs):
            sys.exit(f"{exefs}: {len(g2.funcs)} functions, the recorded version {len(g.funcs)}: not the same layout")
        moved = lambda a: g2.funcs[g.index[a]]
        calls2, tail2 = {}, {}
        for site, t in calls.items():
            k = g.func_of(site)
            if k is None or g2.size[g2.funcs[k]] != g.size[g.funcs[k]]:
                continue
            site2 = g2.funcs[k] + (site - g.funcs[k])
            if is_blr(word(g2.img, site2)):
                calls2[site2] = moved(t)
        for f, t in tail.items():
            if g2.size[moved(f)] == g.size[f]:
                tail2[moved(f)] = moved(t)
        write(g2.main_id, calls2, tail2, f"moved from {g.main_id}")


if __name__ == "__main__":
    main()
