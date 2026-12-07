#!/usr/bin/env python3
"""
Bots face the way they travel (#381): plays the same bot matches with
bot_faceMove 0 and 1 and compares where the bots look, how fast they move
and how they fight.

    make release BUILD_CLIENT=0
    tests/bots/run_bot_facemove.py                        # baseq3: 4 bots, q3dm6 + q3dm17, 10 seeds
    tests/bots/run_bot_facemove.py --mod cpma --bots arQon,rat
    tests/bots/run_bot_facemove.py --strafejump 1         # with bot_strafejump on in both

Two kinds of match for every map and seed:
  - "all": every bot with bot_faceMove 0, then every bot with 1, from the same
    seed. bot_speedstats gives, for the time the bots travel (above 100 ups),
    the share the game AI isn't fighting and of that the share the view is
    within 45 degrees of the direction of travel, and the average speed.
  - "half": half the bots with it on (bot_faceMoveClients), the others off,
    played twice with the halves swapped. Kills and deaths of the bots with it
    on against those with it off show whether it hurts fighting.

CPMA's standard mode is a duel: with two bots, "half" is one bot with it on
against one with it off. Its bots run id's AI (code/game/ai_*.c) at skill 1
to 5, the skill used here; above 5 they run CPMA's own AI, which this test
leaves out.

Every match runs in deterministic mode (com_deterministic 1, see
tests/determinism), so a seed plays the same match every time and a game
minute takes a fraction of a second. timescale is never used: it makes a
dedicated server's bots think less often.

Pass when:
  - with it off the view is within 45 degrees of the way of travel for less
    of the calm travel time than with it on, and with it on for at least
    70% of it;
  - the bots are not significantly more than 5% slower with it on (a
    loss over 5% with a paired t over the seeds below -2). In a free for
    all a bot's view also changes how others fight it (id's AI checks
    whether an enemy faces it), which has cost up to 3% on q3dm6; travelling
    alone, in a team game, bots were faster with it on;
  - in "half" matches the bots with it on don't kill significantly less or
    die significantly more than those with it off (paired t above -2).
Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import concurrent.futures
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, find_engine  # noqa: E402  (tests/common: every harness starts the engine through it)
SPEED = re.compile(r"bot speed: average (\d+) ups, .* \((\d+) samples, strafejump")
VIEW = re.compile(r"bot view: not fighting (\d+)% of the time travelling, facing the way of travel \(45 deg\) ([\d.]+)% of that \((\d+) samples, faceMove (\d)\)")
KILL = re.compile(r"^Kill: (\d+) (\d+) \d+:")
WORLD = 1022


def paired_t(diffs):
    """t statistic of the mean of paired differences (0 when they don't vary)."""
    if len(diffs) < 2:
        return 0.0
    sd = statistics.stdev(diffs)
    return statistics.mean(diffs) / (sd / len(diffs) ** 0.5) if sd > 0 else 0.0


def run_match(args, ded, basepath, work, mapname, seed, facemove, mask):
    """One match until it has printed args.intervals reports.

    Returns a dict: speed and calm/facing shares (sample-weighted), kills and
    deaths per client slot; or None when the match gave too few reports."""
    home = os.path.join(work, f"{mapname}-{seed}-{facemove}-{mask}")
    os.makedirs(home)
    cmd = engine_command(ded, basepath, home) + [
           "+set", "com_deterministic", "1", "+set", "com_seed", str(seed),
           "+set", "dedicated", "1", "+set", "net_enabled", "0", "+set", "sv_pure", "0",
           "+set", "timelimit", "0", "+set", "fraglimit", "0",
           "+set", "sv_fps", "40", "+set", "bot_thinktime", "25", "+set", "g_spSkill", str(args.skill),
           "+set", "bot_strafejump", args.strafejump, "+set", "bot_challenge", args.challenge,
           "+set", "bot_faceMove", facemove, "+set", "bot_faceMoveClients", str(mask),
           "+set", "bot_speedstats", str(args.interval)]
    if args.mod != "baseq3":
        cmd += ["+set", "fs_game", args.mod]
    cmd += ["+map", mapname]
    for bot in args.botlist:
        cmd += ["+addbot", bot, str(args.skill)]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                            text=True, errors="replace", env=engine_env())
    speeds, views = [], []
    kills, deaths = {}, {}
    timer = threading.Timer(args.timeout, proc.kill)  # also when the server goes silent
    timer.start()
    try:
        for line in proc.stdout:
            m = KILL.search(line)
            if m:
                killer, victim = int(m.group(1)), int(m.group(2))
                deaths[victim] = deaths.get(victim, 0) + 1
                if killer != victim and killer != WORLD:
                    kills[killer] = kills.get(killer, 0) + 1
                continue
            m = SPEED.search(line)
            if m:
                speeds.append((int(m.group(1)), int(m.group(2))))
                continue
            m = VIEW.search(line)
            if m:
                views.append((int(m.group(1)), float(m.group(2)), int(m.group(3))))
                if len(views) >= args.intervals:
                    break
    finally:
        timer.cancel()
        proc.kill()
        proc.wait()
    if len(views) < args.intervals or not speeds:
        return None
    n = sum(s[1] for s in speeds)
    travel = sum(v[2] for v in views)
    calm = sum(v[0] * v[2] / 100 for v in views)
    facing = sum(v[1] * v[0] * v[2] / 1e4 for v in views)
    return {"speed": sum(s[0] * s[1] for s in speeds) / n,
            "calm": 100 * calm / travel, "facing": 100 * facing / calm if calm else 0.0,
            "kills": kills, "deaths": deaths}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--basepath", default="~/Downloads/q3a")
    ap.add_argument("--engine", help="dedicated server binary (default: find_engine in tests/common/engine_launch.py)")
    ap.add_argument("--mod", default="baseq3")
    ap.add_argument("--maps", default="q3dm6,q3dm17", help="comma-separated maps")
    ap.add_argument("--bots", default="sarge,doom,xaero,hunter", help="comma-separated bot names, an even number")
    ap.add_argument("--strafejump", default="0", help="bot_strafejump in every match")
    ap.add_argument("--skill", type=int, default=5, help="bot skill, 1-5 (CPMA's bots above 5 run CPMA's own AI, not id's)")
    ap.add_argument("--challenge", default="0", help="bot_challenge in every match")
    ap.add_argument("--seeds", type=int, default=10)
    ap.add_argument("--interval", type=int, default=60, help="game seconds per bot_speedstats report")
    ap.add_argument("--intervals", type=int, default=5, help="reports per match")
    ap.add_argument("--timeout", type=int, default=900, help="real seconds allowed per match")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--verbose", action="store_true", help="print every seed's figures")
    args = ap.parse_args()
    basepath = os.path.expanduser(args.basepath)
    args.botlist = [b.strip() for b in args.bots.split(",") if b.strip()]
    if len(args.botlist) < 2 or len(args.botlist) % 2:
        print("--bots takes an even number of bots", file=sys.stderr)
        return 2
    if not 1 <= args.skill <= 5:
        print("--skill takes 1 to 5: id's bot AI (CPMA's bots above 5 run CPMA's own)", file=sys.stderr)
        return 2
    if len(args.botlist) > 24:
        print("--bots takes at most 24 bots (bot_faceMoveClients names slots 0-23)", file=sys.stderr)
        return 2

    ded = args.engine or find_engine(dedicated=True)
    if not ded:
        print("Build the engine first: make release BUILD_CLIENT=0", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {basepath}; pass --basepath.", file=sys.stderr)
        return 2

    maps = [m.strip() for m in args.maps.split(",") if m.strip()]
    seeds = list(range(1, args.seeds + 1))
    nbots = len(args.botlist)
    # bots take client slots 0..n-1 in the order they are added
    even = sum(1 << i for i in range(0, nbots, 2))
    odd = sum(1 << i for i in range(1, nbots, 2))
    start = time.time()
    print(f"{args.mod}, {args.bots}, skill {args.skill}, challenge {args.challenge}, strafejump {args.strafejump}: {len(seeds)} seeds, "
          f"{args.intervals} x {args.interval} game seconds per match")
    runs = [("0", 0), ("1", 0), ("1", even), ("1", odd)]
    work = tempfile.mkdtemp(prefix="q3facemove-", dir=os.path.expanduser("~"))
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            jobs = {(m, s, fm, mask): pool.submit(run_match, args, ded, basepath, work, m, s, fm, mask)
                    for m in maps for s in seeds for fm, mask in runs}
            results = {k: f.result() for k, f in jobs.items()}
    finally:
        shutil.rmtree(work, ignore_errors=True)

    failed = False
    for m in maps:
        offs, ons, kd_on, kd_off, kill_diffs, death_diffs = [], [], [0, 0], [0, 0], [], []
        for s in seeds:
            off, on = results[(m, s, "0", 0)], results[(m, s, "1", 0)]
            ha, hb = results[(m, s, "1", even)], results[(m, s, "1", odd)]
            if not off or not on or not ha or not hb:
                print(f"FAIL {m} seed {s}: a match gave fewer than {args.intervals} reports")
                failed = True
                continue
            offs.append(off)
            ons.append(on)
            # the bots with it on: the even slots in ha, the odd ones in hb
            k_on = d_on = k_off = d_off = 0
            for half, mask in ((ha, even), (hb, odd)):
                for c in range(nbots):
                    k, d = half["kills"].get(c, 0), half["deaths"].get(c, 0)
                    if mask & (1 << c):
                        k_on += k
                        d_on += d
                    else:
                        k_off += k
                        d_off += d
            kd_on[0] += k_on
            kd_on[1] += d_on
            kd_off[0] += k_off
            kd_off[1] += d_off
            kill_diffs.append(k_on - k_off)
            death_diffs.append(d_off - d_on)
            if args.verbose:
                print(f"     {m} seed {s}: facing {off['facing']:.0f}% -> {on['facing']:.0f}%, "
                      f"speed {off['speed']:.0f} -> {on['speed']:.0f} ups, "
                      f"kills {sum(off['kills'].values())} -> {sum(on['kills'].values())}; "
                      f"half: on {k_on}/{d_on}, off {k_off}/{d_off}")
        if not offs:
            continue
        mean = lambda rs, key: statistics.mean(r[key] for r in rs)  # noqa: E731
        f_off, f_on = mean(offs, "facing"), mean(ons, "facing")
        sp_off, sp_on = mean(offs, "speed"), mean(ons, "speed")
        sp_t = paired_t([b["speed"] - a["speed"] for a, b in zip(offs, ons)])
        kills_off = sum(sum(r["kills"].values()) for r in offs)
        kills_on = sum(sum(r["kills"].values()) for r in ons)
        kt, dt = paired_t(kill_diffs), paired_t(death_diffs)
        ok_view = f_on > f_off and f_on >= 70
        ok_speed = not (sp_on < 0.95 * sp_off and sp_t < -2)
        ok_fight = kt > -2 and dt > -2
        ok = ok_view and ok_speed and ok_fight
        print(f"{'pass' if ok else 'FAIL'} {m}: not fighting {mean(offs, 'calm'):.0f}% / {mean(ons, 'calm'):.0f}% "
              f"of travel; facing the way of travel {f_off:.1f}% -> {f_on:.1f}% of that; "
              f"speed {sp_off:.0f} -> {sp_on:.0f} ups ({100 * (sp_on / sp_off - 1):+.1f}%, t {sp_t:+.1f}); "
              f"kills {kills_off} -> {kills_on}")
        print(f"     half on, half off: on {kd_on[0]} kills {kd_on[1]} deaths, off {kd_off[0]} kills {kd_off[1]} deaths "
              f"(kills t {kt:+.1f}, deaths t {dt:+.1f})")
        if not ok:
            failed = True

    print(f"{'FAILED' if failed else 'all passed'} ({time.time() - start:.0f} s)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
