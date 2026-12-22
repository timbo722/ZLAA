"""test_bc.py - check runtime/render/bc.c against Pillow's BC decoder.

    pip install pillow
    python tests/test_bc.py [--blocks N]

Random blocks reach every mode and split of the formats, and must match exactly. Only the signed format may differ by
2 (of 255): Pillow rounds negative values the other way, and doesn't treat -128 as -127 (both mean -1.0).
"""
import argparse
import ctypes
import os
import random
import subprocess
import sys
import tempfile

from PIL import Image

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
# name: (our number in bc.h, bytes per block, bytes per decoded pixel, Pillow's mode, Pillow's decoder arguments)
FORMATS = {
    "BC1": (1, 8, 4, "RGBA", (1,)), "BC2": (2, 16, 4, "RGBA", (2,)), "BC3": (3, 16, 4, "RGBA", (3,)),
    "BC7": (4, 16, 4, "RGBA", (7,)), "BC4": (5, 8, 1, "L", (4,)), "BC5": (7, 16, 2, "RGB", (5,)),
    "BC5 signed": (8, 16, 2, "RGB", (5, "BC5S")),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--blocks", type=int, default=40000)
    n = ap.parse_args().blocks // 100 * 100
    rnd = random.Random(1)
    bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        lib = os.path.join(tmp, "libbc.so")
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", lib, os.path.join(ROOT, "runtime/render/bc.c")], check=True)
        so = ctypes.CDLL(lib)
        so.bc_decode.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_uint32,
                                 ctypes.c_char_p, ctypes.c_size_t]
        w, h = 400, n // 100 * 4
        for name, (number, size, px, mode, args) in FORMATS.items():
            data = bytearray(rnd.randbytes(n * size))
            if name == "BC7":                       # (every mode equally often; random bytes rarely reach the last ones)
                for i in range(n):
                    m = rnd.randrange(8)
                    data[i * 16] = (data[i * 16] >> (m + 1) << (m + 1) | 1 << m) & 255
            data = bytes(data)
            out = ctypes.create_string_buffer(w * h * px)
            so.bc_decode(number, data, 100 * size, w, h, out, w * px)
            ours = out.raw
            theirs = Image.frombytes(mode, (w, h), data, "bcn", args).tobytes()
            if mode == "RGB":                       # (Pillow adds a third channel)
                theirs = bytes(v for i in range(0, len(theirs), 3) for v in theirs[i:i + 2])
            if "signed" in name:                    # (Pillow moves -128..127 to 0..255)
                ours = bytes((v + 128) & 255 for v in ours)
            diffs = [abs(a - b) for a, b in zip(ours, theirs)]
            worst, off = max(diffs), sum(d > 0 for d in diffs)
            ok = worst <= (2 if "signed" in name else 0)
            bad += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {name}: {n} blocks, {off} of {len(diffs)} values differ, by at most {worst}")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
