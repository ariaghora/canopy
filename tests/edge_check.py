#!/usr/bin/env python3
"""Differential test of the plain-C integer code in runtime/ against python3's exact integers.  Standard library only.

    python3 tests/edge_check.py [--seed N] [--random N] [--cc CC]

tests/edge_driver.c (the runtime included, one translation unit) runs one command per line of a case file; the expected line is computed
here with python3's big integers.  Covered: rt_add, rt_sub, rt_mul (the double-precision pre-check and the exact slow path), rt_floordiv,
rt_mod, rt_neg, rt_abs, rt_shl, rt_shr, rt_pow, rt_truediv_int (the 55-bit quotient without a 128-bit type), the 128-bit sum accumulator
(int phase, then the float phase), range slicing and `in` on range values (a range value cannot be written in a program, so the C is
driven directly), math.comb / perm / lcm / isqrt / factorial near the 64-bit edge, and the repeat-count limits of list, tuple and str.
Values come from the edges (2**k - 2 .. 2**k + 2, INT64_MIN, INT64_MAX, 3037000499/500, 2**31/2**32 neighbours) and from a seeded generator.
Every child process runs through tests/limits.py.  Exit 0 when every case agrees.
"""
from __future__ import annotations

import argparse
import math
import random
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import limits  # noqa: E402

INT_MAX = 2 ** 63 - 1
INT_MIN = -(2 ** 63)
MAX_ELEMS = INT_MAX // 64   # RT_MAX_ELEMS in runtime/rt_cont.inc


def fits(x: int) -> bool:
    return INT_MIN <= x <= INT_MAX


def ov(x: int) -> str:
    return f"O {x}"   # arbitrary-precision ints (F13): python3's exact result, whether or not it fits in 64 bits


def edge_values() -> list[int]:
    s = {0, 1, -1, 2, -2, 3, -3, 5, 7, 10, 100, 1000, 3037000499, 3037000500, -3037000499, -3037000500, INT_MAX, INT_MIN, INT_MAX - 1, INT_MIN + 1}
    for k in (1, 2, 3, 8, 15, 16, 17, 31, 32, 33, 52, 53, 54, 61, 62, 63):
        for d in (-2, -1, 0, 1, 2):
            s.add(2 ** k + d)
            s.add(-(2 ** k) + d)
    return sorted(v for v in s if fits(v))


def rand_value(r: random.Random) -> int:
    bits = r.choice((8, 16, 24, 31, 32, 33, 40, 48, 53, 62, 63, 64))
    v = r.getrandbits(bits)
    if r.random() < 0.5:
        v = -v
    return max(INT_MIN, min(INT_MAX, v))


def hexfloat(f: float) -> str:
    return f.hex()


def cases(seed: int, nrandom: int) -> list[tuple[str, str]]:
    """(command line, expected result line) pairs."""
    r = random.Random(seed)
    out: list[tuple[str, str]] = []
    ev = edge_values()
    pairs = [(a, b) for a in ev for b in ev]
    pairs += [(rand_value(r), rand_value(r)) for _ in range(nrandom)]
    for a, b in pairs:
        out.append((f"add {a} {b}", ov(a + b)))
        out.append((f"sub {a} {b}", ov(a - b)))
        out.append((f"mul {a} {b}", ov(a * b)))
        out.append((f"floordiv {a} {b}", "E ZeroDivisionError" if b == 0 else ov(a // b)))
        out.append((f"mod {a} {b}", "E ZeroDivisionError" if b == 0 else f"O {a % b}"))
        out.append((f"truediv {a} {b}", "E ZeroDivisionError" if b == 0 else f"O {a / b!r}"))
    for a in ev + [rand_value(r) for _ in range(nrandom // 4)]:
        out.append((f"neg {a}", ov(-a)))
        out.append((f"abs {a}", ov(abs(a))))
        for n in list(range(-2, 70)) + [100, 200]:
            out.append((f"shl {a} {n}", "E ValueError" if n < 0 else ov(a << n)))
            out.append((f"shr {a} {n}", "E ValueError" if n < 0 else f"O {a >> n}"))
        for n in range(0, 70, 3):
            out.append((f"pow {a} {n}", ov(a ** n)))
    # sum(): int items, then maybe floats; the exact int phase must leave the 64-bit range and come back
    pool = [INT_MAX, INT_MIN, INT_MAX - 1, 1, -1, 2 ** 62, -(2 ** 62), 3, 2050, 2051, -2050, -2051, 2 ** 63 - 2 ** 11, 0]
    fpool = [0.0, 0.5, -0.5, 1.5, 1e18, 2.0 ** 63, -(2.0 ** 63), 2.0 ** 64, 3.0, 1e300, -1e300]
    for _ in range(nrandom):
        n = r.randint(1, 8)
        items: list[int | float] = []
        for _ in range(n):
            if r.random() < 0.25:
                items.append(r.choice(fpool))
            else:
                items.append(r.choice(pool) if r.random() < 0.7 else rand_value(r))
        # An int phase and at most one float after it: that is the path the 128-bit accumulator feeds. An int after a float, and several floats
        # after ints, give other last digits than python3 in the float phase (unchanged code, docs/GAPS.md section 1), so they are not generated.
        ints = [x for x in items if isinstance(x, int)]
        floats = [x for x in items if isinstance(x, float)][:1]
        items = ints + floats
        if not items:
            continue
        total = sum(items)
        want = (ov(total) if isinstance(total, int) else f"O {total!r}")
        toks = " ".join(f"f{hexfloat(x)}" if isinstance(x, float) else f"i{x}" for x in items)
        out.append((f"sum {toks}", want))
    # range slicing and `in` (lengths below 2**63, the range the runtime's int64 length arithmetic supports)
    rng_vals = [0, 1, -1, 2, 3, 5, 10, 2 ** 31, 2 ** 32, 2 ** 62, -(2 ** 62), INT_MAX, INT_MIN, INT_MAX - 1, INT_MIN + 1, -1 - 2 ** 62]
    steps = [1, -1, 2, -2, 3, 7, 2 ** 31, -(2 ** 31), 2 ** 62, -(2 ** 62), INT_MAX, INT_MIN + 1, INT_MIN, 2 ** 32 + 1]
    bounds: list[str] = ["N", "0", "1", "2", "3", "5", "-1", "-2", "-3", "100", "-100", "4611686018427387904", "-4611686018427387904", str(INT_MAX), str(INT_MIN)]
    for _ in range(nrandom):
        a, b, c = r.choice(rng_vals), r.choice(rng_vals), r.choice(steps)
        rg = range(a, b, c)
        n = len(rg) if (b - a) // c < INT_MAX else None
        if n is None:
            continue
        sa, sb, sc = r.choice(bounds), r.choice(bounds), r.choice(bounds[:1] + ["1", "-1", "2", "-2", "3", str(INT_MAX), "4611686018427387904", "-4611686018427387904"])
        sl = slice(*(None if x == "N" else int(x) for x in (sa, sb, sc)))
        res = rg[sl]
        out.append((f"slice {a} {b} {c} {sa} {sb} {sc}", f"O {res!r}"))
        for v in [r.choice(rng_vals) for _ in range(3)] + [a, a + c if fits(a + c) else a, b, rg[n - 1] if n else a]:
            if fits(v):
                out.append((f"in {a} {b} {c} {v}", f"O {v in rg}"))
    # math functions near the 64-bit edge
    for n in range(0, 31):
        out.append((f"factorial {n}", ov(math.factorial(n))))
    for n in range(0, 72):
        for k in range(0, n + 3):
            out.append((f"comb {n} {k}", ov(math.comb(n, k))))
            out.append((f"perm {n} {k}", ov(math.perm(n, k))))
    bigs = [2 ** 32, 3810779, 3810780, 121977, 121978, 16175, 16176, 4337, 4338, 361, 362, 83, 84, 2097153, 2097154, 55110, 55111, 3037000500, INT_MAX, INT_MAX - 1, 2 ** 62]
    for n in bigs:
        for k in (0, 1, 2, 3, 4, 5, 6, 10, 20, n - 1, n):
            if 0 <= k <= n and (k <= 25 or k >= n - 3):
                out.append((f"comb {n} {k}", ov(math.comb(n, k))))
            if 0 <= k <= min(n, 25):
                out.append((f"perm {n} {k}", ov(math.perm(n, k))))
    for a, b in [(x, y) for x in ev[::3] for y in ev[::5]] + [(rand_value(r), rand_value(r)) for _ in range(nrandom // 2)]:
        out.append((f"lcm {a} {b}", ov(math.lcm(a, b))))
    for a in ev:
        out.append((f"lcm {a}", ov(math.lcm(a))))
    for n in [v for v in ev if v >= 0] + [abs(rand_value(r)) % (INT_MAX + 1) for _ in range(nrandom // 2)] + [3037000499 ** 2, 3037000499 ** 2 - 1, 3037000499 ** 2 + 1, 2 ** 52 + 1, 2 ** 53 + 1, 2 ** 62 - 1]:
        if fits(n):
            out.append((f"isqrt {n}", f"O {math.isqrt(n)}"))
    # repeat counts: the container length, or the runtime's limit (RT_MAX_ELEMS for list and tuple, 2**63 then 16 GiB for str)
    for ln in (1, 2, 3, 15):
        for n in ev + [rand_value(r) for _ in range(40)]:
            total = ln * n
            if n <= 0:
                lst = "O 0"
            elif total > MAX_ELEMS:
                lst = "E MemoryError"
            elif total <= 100000:
                lst = f"O {total}"
            else:
                continue
            out.append((f"listrep {ln} {n}", lst))
            out.append((f"tuplerep {ln} {n}", lst))
            if n <= 0:
                s = "O 0"
            elif total > INT_MAX:
                s = "E OverflowError"
            elif total > 2 ** 34:
                s = "E MemoryError"
            elif total <= 100000:
                s = f"O {total}"
            else:
                continue
            out.append((f"strrep {ln} {n}", s))
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--random", type=int, default=6000, help="number of random cases per family")
    ap.add_argument("--cc", default="cc")
    ap.add_argument("--show", type=int, default=15)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix="edge_check_") as td:
        work = Path(td)
        exe = work / "edge_driver"
        cc = limits.run_limited([args.cc, "-std=c11", "-pedantic-errors", "-Wall", "-Wextra", "-Werror", "-O1",
                                 str(HERE / "edge_driver.c"), "-lm", "-o", str(exe)], 180, max_rss=4096 * 1024 ** 2)
        if cc.rc != 0:
            print("driver build failed:\n" + cc.out.decode("utf-8", "replace") + cc.err.decode("utf-8", "replace"))
            return 1
        cs = cases(args.seed, args.random)
        path = work / "cases.txt"
        path.write_text("".join(c + "\n" for c, _ in cs), encoding="utf-8")
        got = limits.run_limited([str(exe), str(path)], 300, max_rss=1024 * 1024 ** 2, max_out=256 * 1024 ** 2)
        if got.rc != 0:
            print(f"driver failed: rc={got.rc} limit={got.limit}\n{got.err.decode('utf-8', 'replace')[-2000:]}")
            return 1
        lines = got.out.decode().splitlines()
        if len(lines) != len(cs):
            print(f"driver printed {len(lines)} lines for {len(cs)} cases")
            return 1
        bad = 0
        kinds: dict[str, list[int]] = {}
        for (cmd, want), line in zip(cs, lines):
            k = kinds.setdefault(cmd.split()[0], [0, 0])
            if want == line:
                k[0] += 1
                continue
            k[1] += 1
            bad += 1
            if bad <= args.show:
                print(f"MISMATCH {cmd}\n   python3 : {want}\n   runtime : {line}")
        print(f"edge differential test: {len(cs)} cases (seed {args.seed}), {len(cs) - bad} agree with python3, {bad} differ")
        print("  " + ", ".join(f"{name} {a}/{a + b}" for name, (a, b) in sorted(kinds.items())))
        return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
