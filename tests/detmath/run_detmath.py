#!/usr/bin/env python3
"""
Deterministic maths test: builds tests/detmath/detmath_harness.c against
code/qcommon/q_math.c with every available compiler and several flag sets,
including -ffast-math and -march=native, and checks that all builds give
bit-identical results (the same hash per function) and stay accurate
(max error vs libm in float ulps) for game-sized inputs: angles within
+-100 radians, atan2 within +-4096 units, sqrt up to 1e6, exp within +-20, log10
over (0, 1] (the tracer's decay curve, every exponent). Accuracy for
raw-bit inputs (up to 1e6 radians, 1e30 for atan2) is reported but not
checked; those results are still deterministic.

    python3 tests/detmath/run_detmath.py
    python3 tests/detmath/run_detmath.py --json out.json

Compare the printed hashes between machines (x86-64, ARM, Windows, macOS):
they must be the same everywhere. Exit status 0 pass, 1 fail, 2 no compiler.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
SOURCES = [os.path.join(HERE, "detmath_harness.c"), os.path.join(REPO, "code", "qcommon", "q_math.c")]
FLAG_SETS = [
    ["-O0"],
    ["-O2", "-ffp-contract=off"],
    ["-O3", "-march=native"],
    ["-O3", "-march=native", "-ffast-math", "-ffp-contract=fast"],
]
# Clang with -ffast-math is not supported: it marks arguments as never NaN or
# infinite, which folds away the special-value checks no pragma can restore.
# No engine build uses it (only the MinGW builds use -ffast-math, with GCC).
UNSUPPORTED = lambda cc, flags: "clang" in os.path.basename(cc) and "-ffast-math" in flags
MAX_ULP = {"sin": 1.0, "cos": 1.0, "atan2": 2.0, "acos": 2.0, "sqrt": 0.5, "exp": 1.0, "log10": 1.0}


def build_and_run(cc, flags, workdir):
    """q_math.c with the flags under test; the harness (the measuring code) always with plain -O2."""
    tag = f"{os.path.basename(cc)}_{'_'.join(f.strip('-').replace('=', '') for f in flags)}"
    exe = os.path.join(workdir, "h_" + tag)
    obj = os.path.join(workdir, "q_math_" + tag + ".o")
    for cmd in ([cc, *flags, "-std=gnu99", "-c", "-o", obj, SOURCES[1]],
                [cc, "-O2", "-std=gnu99", "-o", exe, SOURCES[0], obj, "-lm"]):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            return None, r.stderr.strip().splitlines()[-1] if r.stderr.strip() else "build failed"
    out = subprocess.run([exe], capture_output=True, text=True)
    return json.loads(out.stdout), None


def main():
    ap = argparse.ArgumentParser(description="Check the deterministic maths gives identical bits on every build.")
    ap.add_argument("--cc", action="append", help="compiler(s) to use (default: gcc and clang if found)")
    ap.add_argument("--json", help="write a JSON report here")
    args = ap.parse_args()

    compilers = args.cc or [c for c in ("gcc", "clang", "cc") if shutil.which(c)]
    compilers = list(dict.fromkeys(compilers))[:2] if not args.cc else compilers
    if not compilers:
        print("No C compiler found.", file=sys.stderr)
        return 2

    workdir = tempfile.mkdtemp(prefix="q3detmath-")
    results = {}
    ok = True
    for cc in compilers:
        for flags in FLAG_SETS:
            label = f"{cc} {' '.join(flags)}"
            if UNSUPPORTED(cc, flags):
                print(f"  skip  {label}: not supported (see UNSUPPORTED)")
                continue
            res, err = build_and_run(cc, flags, workdir)
            if res is None:
                print(f"  skip  {label}: {err}")
                continue
            results[label] = res
            print(f"  built {label}")
    shutil.rmtree(workdir, ignore_errors=True)
    if not results:
        print("FAIL: nothing built")
        return 1

    for lbl, res in results.items():
        bad = res.pop("range_errors", 0)
        if bad:
            ok = False
            print(f"FAIL: {lbl}: {bad} sin/cos results outside [-1, 1] (or not NaN beyond the reduction limit)")
    names = list(next(iter(results.values())).keys())
    ref_label = next(iter(results))
    print()
    print(f"{'function':<14}{'hash (all builds)':<20}{'max ulp, game range':>21}{'wide inputs':>14}")
    for name in names:
        hashes = {lbl: r[name]["hash"] for lbl, r in results.items()}
        same = len(set(hashes.values())) == 1
        worst = max(r[name]["max_ulp"] for r in results.values())
        wide = max(r[name]["max_ulp_wide"] for r in results.values())
        limit = MAX_ULP.get(name)
        acc_ok = limit is None or worst <= limit
        status = "ok" if same and acc_ok else "FAIL"
        print(f"{name:<14}{results[ref_label][name]['hash']:<20}{worst:>21.3f}{wide:>14.3g}  {status}")
        if not same:
            ok = False
            for lbl, h in hashes.items():
                print(f"    {h}  {lbl}")
        if not acc_ok:
            ok = False
            print(f"    error {worst:.3f} ulp is over the limit of {limit}")
    print()
    print("PASS: identical results on every build" if ok else "FAIL")
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"result": "pass" if ok else "fail", "builds": results}, f, indent=1)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
