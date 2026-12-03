#!/usr/bin/env python3
"""
Network relevance providers (#170): what rollback and the providers need.

Groups (--only <group>):
  portals      on maps with doors (q3dm2, q3dm8, q3dm12, q3dm14): save the
               relevance state, open a closed door as the game does, restore.
               The areas connect while it is open and not after, and the area
               bits and saved bytes are as they were (relevance_test).
  views        q3dm7 with two bots: with sv_relevance everyone, each client's
               view sends every candidate of the last snapshot; with bsp,
               fewer.
  interest     q3dm7 with two bots and sv_relevance interest (#170), budget
               4: relevance_test's interest checks pass (the budget holds,
               every ranked entity is sent within some frames, save, run,
               restore, run gives the same state), and the budget cuts.
  fallback     an unknown sv_relevance warns and uses bsp.
  determinism  tests/determinism/run_determinism.py --snapshots (frames,
               snapshots and R lines) with each provider, on q3dm14, where
               bots open doors; interest with budget 4, so it cuts. With
               --against <binary>, bsp must also match that build, e.g. main
               without this change. And interest with a budget above any
               snapshot sends what bsp does: its snapshots match bsp's.

    make release BUILD_CLIENT=0
    tests/relevance/run_relevance.py [--basepath ~/Downloads/q3a] [--against <main build>/quake3e.ded.x64]

Needs retail baseq3 (pak0.pk3). Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command  # noqa: E402  (tests/common: every harness starts the engine through it)
DOOR_MAPS = ["q3dm2", "q3dm8", "q3dm12", "q3dm14"]
PORTALS = re.compile(r"relevance_test: portals (\S+)(.*)")
VIEW = re.compile(r"relevance_test: view (\S+) client (\d+) relevant (\d+) of (\d+) linked")
INTEREST = re.compile(r"relevance_test: interest client (\d+) ranked (\d+) always (\d+) selected (\d+) budget (\d+) "
                      r"starve (\S+) \(all sent within (-?\d+) frames\) over (\d+) restore (\S+)")

results = []


def report(ok, name, detail):
    results.append(ok)
    print(f"{'pass' if ok else 'FAIL'} {name}: {detail}")


def engine_run(args, work, label, extra, timeout=90):
    home = os.path.join(work, label)
    os.makedirs(home, exist_ok=True)
    cmd = engine_command(args.engine, args.basepath, home) + [
           "+set", "sv_pure", "0", "+set", "dedicated", "1", "+set", "net_enabled", "0"] + extra + ["+quit"]
    try:
        r = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout)
        return r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return "TIMEOUT"


def check_portals(args, work):
    for m in DOOR_MAPS:
        out = engine_run(args, work, f"portals-{m}", ["+map", m, "+wait", "5", "+relevance_test"])
        found = PORTALS.search(out)
        report(bool(found) and found.group(1) == "ok", f"portals/{m}",
               (found.group(1) + found.group(2)) if found else "no relevance_test line")


def check_views(args, work):
    for provider in ("bsp", "everyone"):
        out = engine_run(args, work, f"views-{provider}",
                         ["+set", "sv_relevance", provider, "+map", "q3dm7",
                          "+addbot", "sarge", "4", "+addbot", "doom", "4", "+wait", "50", "+relevance_test"])
        views = [(int(c), int(r), int(n)) for p, c, r, n in VIEW.findall(out) if p == provider]
        if len(views) < 2:
            report(False, f"views/{provider}", f"{len(views)} client views (wanted 2)")
            continue
        text = ", ".join(f"client {c} {r} of {n}" for c, r, n in views)
        if provider == "everyone":
            report(all(r == n for c, r, n in views), f"views/{provider}", f"every candidate sent: {text}")
        else:
            report(all(r < n for c, r, n in views), f"views/{provider}", f"the PVS leaves some out: {text}")


def check_interest(args, work):
    bots = ["+map", "q3dm7", "+addbot", "sarge", "4", "+addbot", "doom", "4", "+wait", "50", "+relevance_test"]
    out = engine_run(args, work, "interest", ["+set", "sv_relevance", "interest", "+set", "sv_interestBudget", "4"]
                     + bots, timeout=180)
    lines = INTEREST.findall(out)
    if len(lines) < 2:
        report(False, "interest/checks", f"{len(lines)} interest lines (wanted 2)")
        return
    for c, ranked, always, sel, budget, starve, within, over, restore in lines:
        ok = starve == "none" and over == "0" and restore == "ok" and int(sel) <= int(budget) \
            and int(sel) == min(int(ranked), int(budget))
        report(ok, f"interest/client {c}", f"ranked {ranked}, always {always}, selected {sel} of budget {budget}, "
               f"all sent within {within} frames, over budget {over}, restore {restore}")
    cut = any(int(r) > int(b) for c, r, a, s, b, *_ in lines)
    report(cut, "interest/cuts", "the budget left some out" if cut else "every client ranked no more than the budget")


def check_fallback(args, work):
    out = engine_run(args, work, "fallback", ["+set", "sv_relevance", "nonesuch", "+map", "q3dm17",
                                              "+addbot", "sarge", "4", "+wait", "20", "+relevance_test"])
    warned = 'no provider "nonesuch", using bsp' in out
    views = VIEW.findall(out)
    report(bool(warned and views and all(p == "bsp" for p, *_ in views)), "fallback",
           "warns and uses bsp" if warned else "no warning")


def check_determinism(args, work):
    script = os.path.join(REPO, "tests", "determinism", "run_determinism.py")
    base = [sys.executable, script, "--engine", args.engine, "--basepath", args.basepath,
            "--map", "q3dm14", "--snapshots"]
    runs = [("bsp", ["--relevance", "bsp"] + (["--against", args.against] if args.against else [])),
            ("everyone", ["--relevance", "everyone"]),
            ("interest", ["--relevance", "interest", "--set", "sv_interestBudget", "4"]),
            # a budget above any snapshot: interest sends what bsp does
            ("interest-as-bsp", ["--relevance", "interest", "--set", "sv_interestBudget", "256",
                                 "--against", args.engine, "--against-relevance", "bsp", "--no-seed-check"])]
    for name, extra in runs:
        r = subprocess.run(base + extra, capture_output=True, text=True)
        lines = [l for l in r.stdout.splitlines() if l.startswith(("PASS", "FAIL", "WARNING"))]
        report(r.returncode == 0, f"determinism/{name}", "; ".join(lines) or r.stdout[-300:])


GROUPS = {"portals": check_portals, "views": check_views, "interest": check_interest, "fallback": check_fallback,
          "determinism": check_determinism}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", help="dedicated server (default: build/release-*/quake3e.ded*)")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"))
    ap.add_argument("--against", help="another build's dedicated server, which bsp must match")
    ap.add_argument("--only", choices=sorted(GROUPS))
    args = ap.parse_args()
    args.basepath = os.path.expanduser(args.basepath)
    if not args.engine:
        found = sorted(glob.glob(os.path.join(REPO, "build", "release-*", "quake3e.ded*")))
        args.engine = found[-1] if found else None
    if not args.engine or not os.path.isfile(args.engine):
        print("Build the dedicated server first: make release BUILD_CLIENT=0", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath.", file=sys.stderr)
        return 2

    work = tempfile.mkdtemp(prefix="q3relevance-")
    if "+" in work:
        print(f"The temporary folder {work} has a '+', which the engine reads as a command.", file=sys.stderr)
        return 2
    try:
        for name, fn in GROUPS.items():
            if not args.only or args.only == name:
                fn(args, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"{'all passed' if all(results) else 'FAILED'} ({len(results)} checks)")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
