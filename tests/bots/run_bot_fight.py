#!/usr/bin/env python3
"""
A fighting retreat (#373): plays the same bot duels with bot_fightretreat 0
and 1 and compares how the bot that starts hurt fights, from bot_fightstats.

    make release BUILD_CLIENT=0 && make qvm-pk3
    tests/bots/run_bot_fight.py                       # q3tourney2, q3dm17 x 20 seeds, 5 game minutes per duel
    tests/bots/run_bot_fight.py --maps q3dm17 --seeds 5 --verbose

Each duel is two skill 5 bots (sarge and hunter by default). The first, in
client slot 0, spawns with 40 health every life (bot_testhealth, a cheat
cvar, so the map is started with devmap); the second spawns as usual with
125. Both bots play with the same bot_fightretreat setting. The game code is
this repo's (zz-quake3e-game.pk3 from make qvm-pk3, copied into each
duel's homepath); the retail one has no bot_fightretreat.

Every duel runs in deterministic mode (com_deterministic 1, see
tests/determinism and tests/bots/README.md), so a seed plays the same duel
every time and a game minute takes a fraction of a second. timescale is
never used.

bot_fightstats N makes each bot print its totals every N game seconds; for
the hurt bot the script reads:
  - close: seconds with its opponent alive, in sight and within 500 units;
  - unengaged: of those, seconds not in a fight (retreating, collecting
    items, or ignoring the opponent);
  - drops: fights left for a retreat, an item or a chat with the opponent
    alive, in sight and within 500 units;
  - retreat seconds, and shots fired while retreating;
  - kills and deaths.

Pass when, summed over the seeds of every map, the hurt bot with
bot_fightretreat 1 is unengaged for a smaller share of its close time,
drops fewer fights per minute of close time, and doesn't kill less (paired
t of kills per seed above -2). Exit status 0 pass, 1 fail, 2 setup missing.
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
STATS = re.compile(r"bot fight: client (\d+) .* health -?\d+: close ([\d.]+) s, unengaged ([\d.]+) s, drops (\d+), "
                   r"retreat ([\d.]+) s, retreat shots (\d+), fight shots (\d+), kills (\d+), deaths (\d+) \(fightretreat (\d)\)")
FIELDS = ("close", "unengaged", "drops", "retreat", "retreat_shots", "fight_shots", "kills", "deaths")


def paired_t(diffs):
    """t statistic of the mean of paired differences (0 when they don't vary)."""
    if len(diffs) < 2:
        return 0.0
    sd = statistics.stdev(diffs)
    return statistics.mean(diffs) / (sd / len(diffs) ** 0.5) if sd > 0 else 0.0


def run_duel(args, ded, basepath, pk3, work, mapname, seed, fr):
    """One duel until it has printed args.intervals reports; returns the hurt bot's last totals, or why it has none."""
    home = os.path.join(work, f"{mapname}-{seed}-{fr}")
    os.makedirs(os.path.join(home, "baseq3"))
    shutil.copy(pk3, os.path.join(home, "baseq3"))
    cmd = engine_command(ded, basepath, home) + [
           "+set", "com_deterministic", "1", "+set", "com_seed", str(seed),
           "+set", "dedicated", "1", "+set", "net_enabled", "0", "+set", "sv_pure", "0",
           "+set", "timelimit", "0", "+set", "fraglimit", "0",
           "+set", "sv_fps", "40", "+set", "bot_thinktime", "25",
           "+set", "bot_fightretreat", fr, "+set", "bot_fightstats", str(args.interval),
           "+set", "bot_testhealth", str(args.health),
           "+devmap", mapname, "+addbot", args.hurt, "5", "+addbot", args.opponent, "5"]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                            text=True, errors="replace", env=engine_env())
    reports = []
    timer = threading.Timer(args.timeout, proc.kill)  # also when the server goes silent
    timer.start()
    try:
        for line in proc.stdout:
            m = STATS.search(line)
            if m and m.group(1) == "0":
                if m.group(10) != fr:
                    return f"the game reports bot_fightretreat {m.group(10)}, not {fr}: is {pk3} this repo's game code?"
                reports.append(dict(zip(FIELDS, (float(x) for x in m.groups()[1:9]))))
                if len(reports) >= args.intervals:
                    break
    finally:
        timer.cancel()
        proc.kill()
        proc.wait()
    if len(reports) < args.intervals:
        return f"{len(reports)} of {args.intervals} reports (no bot_fightstats lines: game code without it, or the server stopped)"
    return reports[-1]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--basepath", default="~/Downloads/q3a")
    ap.add_argument("--engine", help="dedicated server binary (default: find_engine in tests/common/engine_launch.py)")
    ap.add_argument("--pk3", help="this repo's game code (default: zz-quake3e-game.pk3 beside the engine)")
    ap.add_argument("--maps", default="q3tourney2,q3dm17", help="comma-separated maps")
    ap.add_argument("--hurt", default="sarge", help="the bot that spawns hurt")
    ap.add_argument("--opponent", default="hunter")
    ap.add_argument("--health", type=int, default=40, help="the hurt bot's spawn health")
    ap.add_argument("--seeds", type=int, default=20)
    ap.add_argument("--interval", type=int, default=60, help="game seconds per bot_fightstats report")
    ap.add_argument("--intervals", type=int, default=5, help="reports per duel")
    ap.add_argument("--timeout", type=int, default=600, help="real seconds allowed per duel")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--verbose", action="store_true", help="print every seed's totals")
    args = ap.parse_args()
    basepath = os.path.expanduser(args.basepath)

    ded = args.engine or find_engine(dedicated=True)
    if not ded:
        print("Build the engine first: make release", file=sys.stderr)
        return 2
    pk3 = args.pk3 or os.path.join(os.path.dirname(ded), "baseq3", "zz-quake3e-game.pk3")
    if not os.path.isfile(pk3):
        print(f"No {pk3}; run make qvm-pk3 or pass --pk3.", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {basepath}; pass --basepath.", file=sys.stderr)
        return 2

    maps = [m.strip() for m in args.maps.split(",") if m.strip()]
    seeds = list(range(1, args.seeds + 1))
    work = tempfile.mkdtemp(prefix="q3fight-")
    start = time.time()
    print(f"{args.hurt} at {args.health} health against {args.opponent}: {len(seeds)} seeds, "
          f"{args.intervals} x {args.interval} game seconds per duel")
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        jobs = {(m, s, fr): pool.submit(run_duel, args, ded, basepath, pk3, work, m, s, fr)
                for m in maps for s in seeds for fr in ("0", "1")}
        results = {k: f.result() for k, f in jobs.items()}

    failed = False
    total = {fr: dict.fromkeys(FIELDS, 0.0) for fr in ("0", "1")}
    kill_diffs = []
    print(f"{'map':<11} {'cvar':>4} {'close s':>8} {'unengaged':>10} {'drops/min':>9} {'retreat s':>9} "
          f"{'retreat shots':>13} {'fight shots':>11} {'kills':>6} {'deaths':>6}")
    for m in maps:
        sums = {fr: dict.fromkeys(FIELDS, 0.0) for fr in ("0", "1")}
        for s in seeds:
            off, on = results[(m, s, "0")], results[(m, s, "1")]
            bad = [f"cvar {fr}: {r}" for fr, r in (("0", off), ("1", on)) if isinstance(r, str)]
            if bad:
                print(f"FAIL {m} seed {s}: " + "; ".join(bad))
                failed = True
                continue
            for fr, r in (("0", off), ("1", on)):
                for k in FIELDS:
                    sums[fr][k] += r[k]
                    total[fr][k] += r[k]
            kill_diffs.append(on["kills"] - off["kills"])
            if args.verbose:
                print(f"     {m} seed {s}: " + "; ".join(
                    f"{fr} " + ", ".join(f"{k} {r[k]:g}" for k in FIELDS) for fr, r in (("off", off), ("on", on))))
        for fr in ("0", "1"):
            print_row(m, fr, sums[fr])
    for fr in ("0", "1"):
        print_row("all", fr, total[fr])

    off, on = total["0"], total["1"]
    if off["close"] > 0 and on["close"] > 0:
        share_off, share_on = off["unengaged"] / off["close"], on["unengaged"] / on["close"]
        drops_off, drops_on = 60 * off["drops"] / off["close"], 60 * on["drops"] / on["close"]
        t = paired_t(kill_diffs)
        checks = [(share_on < share_off, f"unengaged share of close time {100 * share_off:.1f}% -> {100 * share_on:.1f}%"),
                  (drops_on < drops_off, f"drops per close minute {drops_off:.2f} -> {drops_on:.2f}"),
                  (t > -2, f"kills {off['kills']:g} -> {on['kills']:g} (paired t {t:+.1f})")]
        for ok, text in checks:
            print(f"{'pass' if ok else 'FAIL'} {text}")
            failed |= not ok
    else:
        print("FAIL no close time")
        failed = True

    shutil.rmtree(work, ignore_errors=True)
    print(f"{'FAILED' if failed else 'all passed'} ({time.time() - start:.0f} s)")
    return 1 if failed else 0


def print_row(name, fr, r):
    drops = 60 * r["drops"] / r["close"] if r["close"] else 0
    unengaged = f"{r['unengaged']:.0f} ({100 * r['unengaged'] / r['close']:.0f}%)" if r["close"] else "0"
    print(f"{name:<11} {fr:>4} {r['close']:>8.0f} {unengaged:>10} {drops:>9.2f} {r['retreat']:>9.0f} "
          f"{r['retreat_shots']:>13.0f} {r['fight_shots']:>11.0f} {r['kills']:>6.0f} {r['deaths']:>6.0f}")


if __name__ == "__main__":
    sys.exit(main())
