#!/usr/bin/env python3
"""
Rollback prototype (#44): builds tests/rollback/rollback_proto and runs it.

    tests/rollback/run_rollback.py                 # the full comparison table, 5 minutes of play per row
    tests/rollback/run_rollback.py --seconds 60    # quicker
    tests/rollback/run_rollback.py -- --latency 6 --delay 2   # one setup; options after -- go to rollback_proto

Exit status 0 when every run's two peers end bit-identical to the reference run,
1 if any don't, 2 if the build fails.
"""

import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, "tests", "rollback")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seconds", type=int, default=300)
    ap.add_argument("--build-dir", default=os.path.expanduser("~/.cache/quake3e-tests/rollback"))
    ap.add_argument("rest", nargs="*", help="options for rollback_proto (after --)")
    args = ap.parse_args()

    cmd = ["cmake", "-S", SRC, "-B", args.build_dir, "-DCMAKE_BUILD_TYPE=Release"]
    if shutil.which("ninja") and not os.path.exists(os.path.join(args.build_dir, "CMakeCache.txt")):
        cmd += ["-G", "Ninja"]
    for step in (cmd, ["cmake", "--build", args.build_dir, "-j", str(os.cpu_count() or 4)]):
        r = subprocess.run(step, capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout[-4000:], r.stderr[-4000:], sep="\n")
            return 2

    run = [os.path.join(args.build_dir, "rollback_proto"), "--seconds", str(args.seconds)]
    run += args.rest if args.rest else ["--matrix"]
    return 1 if subprocess.run(run).returncode else 0


if __name__ == "__main__":
    sys.exit(main())
