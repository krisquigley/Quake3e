#!/usr/bin/env python3
"""
Bot perception (#374): plays the same bot matches with bot_perception 0
and 1 and compares what the bots did about opponents they could and
couldn't see, from bot_perceptionstats.

    make release BUILD_CLIENT=0 && make qvm-pk3
    tests/bots/run_bot_perception.py                     # q3dm6, q3dm17, q3tourney2 x 10 seeds, 5 game minutes each
    tests/bots/run_bot_perception.py --maps q3dm17 --seeds 3 --verbose

Each match is four skill 5 bots (sarge, doom, xaero, hunter) in a free
for all, sv_fps 40, bot_thinktime 25, in deterministic mode
(com_deterministic 1, see tests/determinism and tests/bots/README.md), so a
seed plays the same match every time and a game minute takes a fraction of
a second. timescale is never used. The game code is this repo's
(zz-quake3e-game.pk3 from make qvm-pk3, copied into each match's
homepath); the retail one has no bot_perception.

bot_perceptionstats N makes each bot print its totals every N game
seconds. "In view" is the truth whatever the bot perceived: the opponent is
in line of sight (BotEntityVisible's traces) and within 60 degrees of where
the bot looks (bot_perception's cone). The script sums over every bot:
  - sights: an opponent came into view of a bot that had no enemy;
    reactions: of those, how many became its enemy while still in view, and
    the mean time from coming into view to that (the reaction time);
  - acquired: new enemies; unseen: of those, not in view at the moment the
    bot took them on; no LOS: not even in line of sight;
  - turns to unseen: the bot's ideal view came onto an opponent (within 20
    degrees) that hadn't been in view for 2 seconds. To enemy: of those, to
    its own enemy, so meant; the rest are the view passing over someone
    behind a wall while the bot looks where it goes. Unknown: of the turns
    to its enemy, those with no memory of where the enemy was (every one
    with bot_perception 0);
  - kills, deaths and score.

Pass when, summed over every map and seed, with bot_perception 1: no enemy
is taken on unseen (so none without line of sight), the mean reaction time
is longer than with 0, turns to an unseen enemy the bot has no memory of
are under 1% of those with 0 (a few remain by chance: a bot that has lost
track of its enemy keeps looking where it last aimed, and the enemy can
walk into that), and the bots still fight (kills at least half as many as
with 0). Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, find_engine  # noqa: E402  (tests/common: every harness starts the engine through it)
STATS = re.compile(r"bot perception: client (\d+) .*: sights (\d+), reactions (\d+), reaction ([\d.]+) s, missed (\d+), "
                   r"acquired (\d+), unseen (\d+), no los (\d+), turns to unseen (\d+), to enemy (\d+), unknown (\d+), kills (\d+), deaths (\d+), "
                   r"score (-?\d+) \(perception (\d)\)")
FIELDS = ("sights", "reactions", "reaction", "missed", "acquired", "unseen", "nolos", "turns", "toenemy", "unknown", "kills", "deaths", "score")
SUMMED = tuple(f for f in FIELDS if f != "reaction")


def run_match(args, ded, basepath, pk3, work, mapname, seed, pe):
    """One match until every bot has printed args.intervals reports; returns each bot's last totals, or why there are none."""
    home = os.path.join(work, f"{mapname}-{seed}-{pe}")
    os.makedirs(os.path.join(home, "baseq3"))
    shutil.copy(pk3, os.path.join(home, "baseq3"))
    bots = [b.strip() for b in args.bots.split(",") if b.strip()]
    cmd = engine_command(ded, basepath, home) + [
           "+set", "com_deterministic", "1", "+set", "com_seed", str(seed),
           "+set", "dedicated", "1", "+set", "net_enabled", "0", "+set", "sv_pure", "0",
           "+set", "g_gametype", "0", "+set", "timelimit", "0", "+set", "fraglimit", "0",
           "+set", "sv_fps", "40", "+set", "bot_thinktime", "25",
           "+set", "bot_perception", pe, "+set", "bot_perceptionstats", str(args.interval),
           "+map", mapname]
    for b in bots:
        cmd += ["+addbot", b, str(args.skill)]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                            text=True, errors="replace", env=engine_env())
    reports = {}
    timer = threading.Timer(args.timeout, proc.kill)  # also when the server goes silent
    timer.start()
    try:
        for line in proc.stdout:
            if "has no trap_PerceptionBatch_KQ" in line:
                return "the engine has no trap_PerceptionBatch_KQ"
            m = STATS.search(line)
            if not m:
                continue
            if m.group(15) != pe:
                return f"the game reports bot_perception {m.group(15)}, not {pe}: is {pk3} this repo's game code?"
            client = int(m.group(1))
            reports.setdefault(client, []).append(dict(zip(FIELDS, (float(x) for x in m.groups()[1:14]))))
            if len(reports) == len(bots) and all(len(r) >= args.intervals for r in reports.values()):
                break
    finally:
        timer.cancel()
        proc.kill()
        proc.wait()
    if len(reports) < len(bots) or any(len(r) < args.intervals for r in reports.values()):
        return f"{sum(len(r) for r in reports.values())} of {len(bots) * args.intervals} reports " \
               "(no bot_perceptionstats lines: game code without it, or the server stopped)"
    return [r[args.intervals - 1] for r in reports.values()]


def total(bots):
    """Sum over bots; the mean reaction time weighted by reactions."""
    t = dict.fromkeys(FIELDS, 0.0)
    for b in bots:
        for k in SUMMED:
            t[k] += b[k]
        t["reaction"] += b["reaction"] * b["reactions"]
    return t


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--basepath", default="~/Downloads/q3a")
    ap.add_argument("--engine", help="dedicated server binary (default: find_engine in tests/common/engine_launch.py)")
    ap.add_argument("--pk3", help="this repo's game code (default: zz-quake3e-game.pk3 beside the engine)")
    ap.add_argument("--maps", default="q3dm6,q3dm17,q3tourney2", help="comma-separated maps")
    ap.add_argument("--bots", default="sarge,doom,xaero,hunter")
    ap.add_argument("--skill", type=int, default=5)
    ap.add_argument("--seeds", type=int, default=10)
    ap.add_argument("--interval", type=int, default=60, help="game seconds per bot_perceptionstats report")
    ap.add_argument("--intervals", type=int, default=5, help="reports per match")
    ap.add_argument("--timeout", type=int, default=600, help="real seconds allowed per match")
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
    start = time.time()
    print(f"{args.bots} at skill {args.skill}: {len(seeds)} seeds, {args.intervals} x {args.interval} game seconds per match")
    work = tempfile.mkdtemp(prefix="q3perception-", dir=os.path.expanduser("~"))
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            jobs = {(m, s, pe): pool.submit(run_match, args, ded, basepath, pk3, work, m, s, pe)
                    for m in maps for s in seeds for pe in ("0", "1")}
            results = {k: f.result() for k, f in jobs.items()}
    finally:
        # also after an exception or Ctrl-C
        shutil.rmtree(work, ignore_errors=True)

    failed = False
    grand = {pe: dict.fromkeys(FIELDS, 0.0) for pe in ("0", "1")}
    print(f"{'map':<11} {'cvar':>4} {'sights':>7} {'reactions':>9} {'reaction s':>10} {'acquired':>8} {'unseen':>7} "
          f"{'no LOS':>7} {'turns unseen':>12} {'to enemy':>8} {'unknown':>7} {'kills':>6} {'deaths':>6} {'score':>6}")
    for m in maps:
        sums = {pe: dict.fromkeys(FIELDS, 0.0) for pe in ("0", "1")}
        for s in seeds:
            bad = [f"cvar {pe}: {results[(m, s, pe)]}" for pe in ("0", "1") if isinstance(results[(m, s, pe)], str)]
            if bad:
                print(f"FAIL {m} seed {s}: " + "; ".join(bad))
                failed = True
                continue
            for pe in ("0", "1"):
                t = total(results[(m, s, pe)])
                for k in FIELDS:
                    sums[pe][k] += t[k]
                    grand[pe][k] += t[k]
                if args.verbose:
                    print(f"     {m} seed {s} cvar {pe}: " + ", ".join(f"{k} {t[k]:g}" for k in SUMMED))
        for pe in ("0", "1"):
            print_row(m, pe, sums[pe])
    for pe in ("0", "1"):
        print_row("all", pe, grand[pe])

    off, on = grand["0"], grand["1"]
    if off["reactions"] and on["reactions"]:
        r_off, r_on = off["reaction"] / off["reactions"], on["reaction"] / on["reactions"]
        checks = [(on["unseen"] == 0, f"enemies taken on unseen {off['unseen']:g} -> {on['unseen']:g}, "
                                      f"without line of sight {off['nolos']:g} -> {on['nolos']:g}"),
                  (r_on > r_off, f"mean reaction time {r_off:.3f} s -> {r_on:.3f} s"),
                  (on["unknown"] < off["unknown"] / 100, f"turns to an unseen enemy without memory of it {off['unknown']:g} -> "
                                       f"{on['unknown']:g} (to an unseen enemy {off['toenemy']:g} -> {on['toenemy']:g}, "
                                       f"to any unseen opponent {off['turns']:g} -> {on['turns']:g})"),
                  (on["kills"] >= off["kills"] / 2, f"kills {off['kills']:g} -> {on['kills']:g}")]
        for ok, text in checks:
            print(f"{'pass' if ok else 'FAIL'} {text}")
            failed |= not ok
    else:
        print("FAIL no reactions")
        failed = True

    print(f"{'FAILED' if failed else 'all passed'} ({time.time() - start:.0f} s)")
    return 1 if failed else 0


def print_row(name, pe, r):
    reaction = r["reaction"] / r["reactions"] if r["reactions"] else 0
    print(f"{name:<11} {pe:>4} {r['sights']:>7.0f} {r['reactions']:>9.0f} {reaction:>10.3f} {r['acquired']:>8.0f} "
          f"{r['unseen']:>7.0f} {r['nolos']:>7.0f} {r['turns']:>12.0f} {r['toenemy']:>8.0f} {r['unknown']:>7.0f} {r['kills']:>6.0f} {r['deaths']:>6.0f} "
          f"{r['score']:>6.0f}")


if __name__ == "__main__":
    sys.exit(main())
