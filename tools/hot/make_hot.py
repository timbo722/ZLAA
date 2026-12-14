"""
make_hot.py - turn recordings of play into recompiler/hot/<main build id>.txt, the functions that run in play.

    python tools/hot/make_hot.py RECORDING... --exefs DUMP/exefs [--exefs OTHER/exefs ...]

A recording comes from a game library built with --record (tools/pc/zlaa_build.py --record, or recomp.py --record):
while the game runs it marks each function the first time it runs and saves the marks every 20 s to the file
LAA_RECORD_FILE names (env.txt), adding to what earlier sessions saved there. Recordings are merged. The marks are
one per function in address order, and 1.0.0 and 1.0.1 (= 1.1.0) have the same functions in the same order (two of
148,460 differ in content), so a recording of either version makes the list for both: give each version's exefs.

recomp.py puts the functions not on the list into cold_*.c, which Build Game compiles without optimizing: faster
to build, slower to run (so only for code that play doesn't reach).
"""
import argparse
import os
import struct
import sys

REPO = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
sys.path.insert(0, os.path.join(REPO, "recompiler"))
from recomp import load  # noqa: E402
from discover import discover  # noqa: E402


def read_recording(path):
    data = open(path, "rb").read()
    if data[:8] != b"ZLAAREC1" or len(data) < 28:
        sys.exit(f"{path}: not a ZLAA recording")
    n, = struct.unpack_from("<I", data, 24)
    if len(data) != 28 + n:
        sys.exit(f"{path}: cut short")
    return data[8:24].decode(), data[28:]


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("recordings", nargs="+")
    ap.add_argument("--exefs", action="append", required=True, help="a game version's exefs (repeatable)")
    ap.add_argument("--out", default=os.path.join(REPO, "recompiler", "hot"))
    args = ap.parse_args()

    marks = None
    for path in args.recordings:
        rid, m = read_recording(path)
        if marks is not None and len(m) != len(marks):
            sys.exit(f"{path}: {len(m)} functions, the others {len(marks)}")
        marks = m if marks is None else bytes(a | b for a, b in zip(marks, m))
        print(f"{path}: main {rid}, {sum(1 for b in m if b)} of {len(m)} functions ran")
    print(f"together: {sum(1 for b in marks if b)} of {len(marks)}")

    os.makedirs(args.out, exist_ok=True)
    for exefs in args.exefs:
        img = load(exefs, 0x8000000)
        funcs = sorted(discover(img).funcs)
        main_id = next(m.build_id[:8].hex().upper() for m in img.modules if m.name == "main")
        if len(funcs) != len(marks):
            sys.exit(f"{exefs}: {len(funcs)} functions, the recording {len(marks)}: not the same layout")
        hot = [a for a, m in zip(funcs, marks) if m]
        with open(os.path.join(args.out, main_id + ".txt"), "w") as f:
            f.write(f"# functions that ran in recorded play: {len(hot)} of {len(funcs)} (tools/hot/make_hot.py)\n")
            f.writelines(f"{a:x}\n" for a in hot)
        print(f"{exefs}: {main_id}.txt, {len(hot)} functions")


if __name__ == "__main__":
    main()
