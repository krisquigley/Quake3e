#!/usr/bin/env python3
"""
Bot movement speed (#75): plays the same bot matches with bot_strafejump 0
and 1 and compares the bots' average horizontal speed from bot_speedstats.

    make release
    tests/bots/run_bot_speed.py                    # 4 maps, 6 seeds, 5 game minutes per match
    tests/bots/run_bot_speed.py --ffa              # free for all: the bots fight as well
    tests/bots/run_bot_speed.py --mod cpma --bots arQon,rat,aph,arQon --maps cpm22

By default every bot is on the red team of a team deathmatch, so they travel
the map collecting items without fighting: strafe-jumping changes how bots
follow a route, and in a free for all most of the time goes on fights.

Each match runs in deterministic mode (com_deterministic 1, see
tests/determinism): the game sees a test clock and every host frame runs one
server frame back to back, so a game minute takes a few seconds, and a seed
plays the same match every time. The bot AI still runs once per server frame;
timescale is never used, as it would make bots think less often.

Speeds are compared seed by seed, on and off playing from the same seed, with
the strong-bot settings (sv_fps 40, bot_thinktime 25, skill 5). Real-time
matches vary by 10% or more between identical runs, too much to see the
difference.

Pass when, on every map, strafe-jumping bots are faster on average over the
seeds, and don't spend more time stopped (below 50 ups: standing, or stuck)
than without, allowing 2 points. With --ffa the numbers are reported but
don't decide the result (see tests/bots/README.md). Exit status 0 pass,
1 fail, 2 setup missing.
"""

import argparse
import concurrent.futures
import glob
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
STATS = re.compile(r"bot speed: average (\d+) ups, above 400 ups (\d+)% of the time, below 50 ups (\d+)% \((\d+) samples, strafejump (\S+)\)")


def find_ded():
    found = sorted(glob.glob(os.path.join(REPO, "build", "release-*", "quake3e.ded.*")))
    return found[-1] if found else None


def run_match(args, ded, basepath, work, mapname, seed, sj):
    """One match until it has printed args.intervals reports; returns (speed, fast %, stopped %) or None."""
    home = os.path.join(work, f"{mapname}-{seed}-{sj}")
    os.makedirs(home)
    cmd = [ded, "+set", "fs_basepath", basepath, "+set", "fs_homepath", home,
           "+set", "com_deterministic", "1", "+set", "com_seed", str(seed),
           "+set", "dedicated", "1", "+set", "net_enabled", "0", "+set", "sv_pure", "0",
           "+set", "timelimit", "0", "+set", "fraglimit", "0",
           "+set", "sv_fps", "40", "+set", "bot_thinktime", "25", "+set", "g_spSkill", "5",
           "+set", "bot_strafejump", sj, "+set", "bot_speedstats", str(args.interval)]
    if args.mod != "baseq3":
        cmd += ["+set", "fs_game", args.mod]
    if not args.ffa:
        cmd += ["+set", "g_gametype", "3"]
    cmd += ["+map", mapname]
    for bot in [b.strip() for b in args.bots.split(",") if b.strip()]:
        cmd += ["+addbot", bot, "5"] + ([] if args.ffa else ["red"])
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                            text=True, errors="replace")
    stats = []
    start = time.time()
    try:
        for line in proc.stdout:
            m = STATS.search(line)
            if m:
                stats.append(tuple(int(x) for x in m.groups()[:4]))
                if len(stats) >= args.intervals:
                    break
            if time.time() - start > args.timeout:
                break
    finally:
        proc.kill()
        proc.wait()
    if len(stats) < args.intervals:
        return None
    samples = sum(s[3] for s in stats)
    return tuple(sum(s[k] * s[3] for s in stats) / samples for k in range(3))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--basepath", default="~/Downloads/q3a")
    ap.add_argument("--engine", help="dedicated server binary (default: the newest in build/release-*)")
    ap.add_argument("--mod", default="baseq3")
    ap.add_argument("--maps", default="q3dm6,q3dm7,q3dm12,q3dm17", help="comma-separated maps")
    ap.add_argument("--bots", default="sarge,doom,xaero,hunter", help="comma-separated bot names")
    ap.add_argument("--ffa", action="store_true", help="free for all instead of every bot on one team")
    ap.add_argument("--seeds", type=int, default=6)
    ap.add_argument("--interval", type=int, default=60, help="game seconds per bot_speedstats report")
    ap.add_argument("--intervals", type=int, default=5, help="reports per match")
    ap.add_argument("--timeout", type=int, default=600, help="real seconds allowed per match")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()
    basepath = os.path.expanduser(args.basepath)

    ded = args.engine or find_ded()
    if not ded:
        print("Build the engine first: make release", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {basepath}; pass --basepath.", file=sys.stderr)
        return 2

    maps = [m.strip() for m in args.maps.split(",") if m.strip()]
    seeds = list(range(1, args.seeds + 1))
    work = tempfile.mkdtemp(prefix="q3bots-")
    start = time.time()
    print(f"{args.mod}, {'free for all' if args.ffa else 'one team'}, {args.bots}: {len(seeds)} seeds, "
          f"{args.intervals} x {args.interval} game seconds per match")
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        jobs = {(m, s, sj): pool.submit(run_match, args, ded, basepath, work, m, s, sj)
                for m in maps for s in seeds for sj in ("0", "1")}
        results = {k: f.result() for k, f in jobs.items()}

    failed = False
    for m in maps:
        diffs, offs, ons, fast_off, fast_on, stop_off, stop_on = [], [], [], [], [], [], []
        for s in seeds:
            off, on = results[(m, s, "0")], results[(m, s, "1")]
            if not off or not on:
                print(f"FAIL {m} seed {s}: a match gave fewer than {args.intervals} reports")
                failed = True
                continue
            offs.append(off[0])
            ons.append(on[0])
            fast_off.append(off[1])
            fast_on.append(on[1])
            stop_off.append(off[2])
            stop_on.append(on[2])
            diffs.append(on[0] - off[0])
        if not diffs:
            continue
        faster = sum(d > 0 for d in diffs)
        mean_off, mean_on = statistics.mean(offs), statistics.mean(ons)
        ok = mean_on > mean_off and statistics.mean(stop_on) <= statistics.mean(stop_off) + 2
        print(f"{'info' if args.ffa else 'pass' if ok else 'FAIL'} {m}: off {mean_off:.0f} ups, on {mean_on:.0f} ups "
              f"({100 * (mean_on / mean_off - 1):+.1f}%), faster on {faster} of {len(diffs)} seeds; "
              f"above 400 ups {statistics.mean(fast_off):.1f}% -> {statistics.mean(fast_on):.1f}%, "
              f"below 50 ups {statistics.mean(stop_off):.1f}% -> {statistics.mean(stop_on):.1f}%")
        print(f"     per seed, off / on: {', '.join(f'{a:.0f}/{b:.0f}' for a, b in zip(offs, ons))}")
        if not ok and not args.ffa:
            failed = True

    shutil.rmtree(work, ignore_errors=True)
    print(f"{'FAILED' if failed else 'all passed'} ({time.time() - start:.0f} s)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
