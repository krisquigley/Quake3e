#!/usr/bin/env python3
"""
Physics determinism tests (code/physics, Jolt).

Builds tests/physics/phys_test with each available compiler at -O0 (Debug)
and -O2 (Release), runs its checks, then compares the per-frame state hashes
of every build. All builds must agree on every frame: that is the local
stand-in for "the same inputs give the same hash on two machines".

    tests/physics/run_physics_tests.py [--frames N] [--build-dir DIR] [--only gcc-Release]

Build trees go to ~/.cache/quake3e-tests/physics by default and are reused.
"""

import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, "tests", "physics")
JOLT = os.path.join(ROOT, "code", "thirdparty", "JoltPhysics", "Jolt", "Jolt.cmake")

COMPILERS = [("gcc", "gcc", "g++"), ("clang", "clang", "clang++")]
CONFIGS = ["Release", "Debug"]


def build(build_dir, name, cc, cxx, config):
    out = os.path.join(build_dir, f"{name}-{config}")
    cmd = ["cmake", "-S", SRC, "-B", out, f"-DCMAKE_BUILD_TYPE={config}",
           f"-DCMAKE_C_COMPILER={cc}", f"-DCMAKE_CXX_COMPILER={cxx}"]
    if shutil.which("ninja"):
        cmd += ["-G", "Ninja"]
    for step in (cmd, ["cmake", "--build", out, "-j", str(os.cpu_count() or 4)]):
        r = subprocess.run(step, capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout[-4000:], r.stderr[-4000:], sep="\n")
            raise SystemExit(f"build failed: {name}-{config}")
    return os.path.join(out, "phys_test")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--frames", type=int, default=1200)
    ap.add_argument("--build-dir", default=os.path.expanduser("~/.cache/quake3e-tests/physics"))
    ap.add_argument("--only", help="one build, e.g. gcc-Release")
    args = ap.parse_args()

    if not os.path.exists(JOLT):
        raise SystemExit("Jolt is missing: run git submodule update --init")

    builds = []
    for name, cc, cxx in COMPILERS:
        if not shutil.which(cc) or not shutil.which(cxx):
            print(f"skip {name}: not installed")
            continue
        for config in CONFIGS:
            label = f"{name}-{config}"
            if args.only and args.only != label:
                continue
            print(f"build {label}", flush=True)
            builds.append((label, build(args.build_dir, name, cc, cxx, config)))

    failed = False
    hashes = {}
    for label, exe in builds:
        r = subprocess.run([exe, "check"], capture_output=True, text=True)
        status = "pass" if r.returncode == 0 else "FAIL"
        print(f"{status} {label} checks")
        if r.returncode != 0:
            print(r.stdout, r.stderr)
            failed = True
        r = subprocess.run([exe, "hashes", str(args.frames)], capture_output=True, text=True, check=True)
        # then the per-surface materials scene (CheckMaterials), 300 frames
        m = subprocess.run([exe, "materials", "300"], capture_output=True, text=True, check=True)
        hashes[label] = r.stdout.split("\n") + ["materials " + l for l in m.stdout.split("\n")]

    if len(hashes) > 1:
        ref_label, ref = next(iter(hashes.items()))
        for label, h in hashes.items():
            if label == ref_label:
                continue
            diff = next((i for i, (a, b) in enumerate(zip(ref, h)) if a != b), None)
            if diff is None and len(ref) == len(h):
                print(f"pass {label} matches {ref_label} for {args.frames} frames, and the materials scene for 300")
            elif diff is None:
                print(f"FAIL {label} gave {len(h) - 1} hashes, {ref_label} gave {len(ref) - 1}")
                failed = True
            else:
                print(f"FAIL {label} differs from {ref_label} at line {diff}: {ref[diff]!r} vs {h[diff]!r}")
                failed = True
        print(f"final hash {ref[args.frames - 1] if len(ref) > args.frames else '?'}, materials {ref[-2]}")

    print("FAILED" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
