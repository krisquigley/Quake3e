#!/usr/bin/env python3
"""
Bot perception (#374): plays the same bot matches three ways, off
(bot_perception 0), vision (bot_perception 1) and vision plus hearing
(bot_perception 1, bot_hearing 1), and compares what the bots did about
opponents they could and couldn't see or hear, from bot_perceptionstats.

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
  - acquired: new enemies (but one the bot goes to see after hearing it,
    counted as an investigation); unseen: of those, not in view at the
    moment the bot took them on; no LOS: not even in line of sight;
  - turns to unseen: the bot's ideal view came onto an opponent (within 20
    degrees) that hadn't been in view for 2 seconds. To enemy: of those, to
    its own enemy, so meant; the rest are the view passing over someone
    behind a wall while the bot looks where it goes. Unknown: of the turns
    to its enemy, those with no memory of where the enemy was (every one
    with bot_perception 0);
  - heard: opponents' sounds the bots heard; sound turns: turns toward
    where an opponent was heard; found: of those, how often the bot spotted
    it within 2 seconds; investigations: chases toward a sound;
  - unseen fire: an opponent within 1000 units fired while not in view
    (heard or not); fire reactions: of those, how often the bot had the
    shooter in view within 3 seconds, and the mean time to that; behind:
    of those, the shots from an opponent in line of sight but outside the
    view, where the bot only had to turn, with their reactions and time;
  - ambushes: an opponent started hurting the bot (its first hit in 5
    seconds) while not in view; heard first: of those, how often the bot
    had heard it in the 3 seconds before;
  - kills, deaths and score.

Pass when, summed over every map and seed:
  - vision and hearing: no enemy is taken on unseen (so none without line
    of sight), the mean reaction time is longer than off, and the bots
    still fight (kills at least half as many as off);
  - vision: turns to an unseen enemy the bot has no memory of are under 1%
    of those off (a few remain by chance: a bot that has lost track of its
    enemy keeps looking where it last aimed, and the enemy can walk into
    that);
  - hearing: the bots hear, turn toward sounds and investigate them, more
    shots fired unseen nearby get a reaction than with vision alone, and
    more ambushes were heard first than with vision alone (none: it hears
    nothing), more shots from behind (in line of sight, outside the
    view) get a reaction than with vision alone, and bots fall into AI node
    loops (more than 50 node switches in one think) no more often than off
    or with vision alone.
Exit status 0 pass, 1 fail, 2 setup missing.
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
                   r"acquired (\d+), unseen (\d+), no los (\d+), turns to unseen (\d+), to enemy (\d+), unknown (\d+), "
                   r"heard (\d+), sound turns (\d+), found (\d+), investigations (\d+), unseen fire (\d+), fire reactions (\d+), "
                   r"fire reaction ([\d.]+) s, behind (\d+), reactions (\d+), reaction ([\d.]+) s, ambushes (\d+), heard first (\d+), kills (\d+), deaths (\d+), "
                   r"score (-?\d+) \(perception (\d), hearing (\d)\)")
FIELDS = ("sights", "reactions", "reaction", "missed", "acquired", "unseen", "nolos", "turns", "toenemy", "unknown",
          "heard", "soundturns", "found", "investigations", "unseenfire", "firereactions", "firereaction",
          "behindfire", "behindreactions", "behindreaction",
          "ambushes", "ambushesheard", "kills", "deaths", "score")
MEANS = {"reaction": "reactions", "firereaction": "firereactions", "behindreaction": "behindreactions"}  # mean times, weighted by their counts
SUMMED = tuple(f for f in FIELDS if f not in MEANS)
# name: (bot_perception, bot_hearing)
LOOP = re.compile(r"^(.*) at ([\d.]+) switched more than 50 AI nodes")
EXTRA = ("loops",)  # AI node loops: a bot switched nodes more than 50 times in one think (BotDumpNodeSwitches)
CONFIGS = {"off": ("0", "0"), "vision": ("1", "0"), "hearing": ("1", "1")}


def run_match(args, ded, basepath, pk3, work, mapname, seed, config):
    """One match until every bot has printed args.intervals reports; returns each bot's last totals, or why there are none."""
    pe, hearing = CONFIGS[config]
    home = os.path.join(work, f"{mapname}-{seed}-{config}")
    os.makedirs(os.path.join(home, "baseq3"))
    shutil.copy(pk3, os.path.join(home, "baseq3"))
    bots = [b.strip() for b in args.bots.split(",") if b.strip()]
    cmd = engine_command(ded, basepath, home) + [
           "+set", "com_deterministic", "1", "+set", "com_seed", str(seed),
           "+set", "dedicated", "1", "+set", "net_enabled", "0", "+set", "sv_pure", "0",
           "+set", "g_gametype", "0", "+set", "timelimit", "0", "+set", "fraglimit", "0",
           "+set", "sv_fps", "40", "+set", "bot_thinktime", "25",
           "+set", "bot_perception", pe, "+set", "bot_hearing", hearing, "+set", "bot_perceptionstats", str(args.interval),
           "+map", mapname]
    for b in bots:
        cmd += ["+addbot", b, str(args.skill)]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                            text=True, errors="replace", env=engine_env())
    reports = {}
    loops = set()
    timer = threading.Timer(args.timeout, proc.kill)  # also when the server goes silent
    timer.start()
    try:
        for line in proc.stdout:
            if "has no trap_PerceptionBatch_KQ" in line or "has no PE_HEAR" in line:
                return "the engine has no trap_PerceptionBatch_KQ, or not version 2"
            m = LOOP.search(line)
            if m:
                loops.add(m.groups())
                continue
            m = STATS.search(line)
            if not m:
                continue
            if (m.group(len(FIELDS) + 2), m.group(len(FIELDS) + 3)) != (pe, hearing):
                return f"the game reports bot_perception {m.group(len(FIELDS) + 2)}, hearing {m.group(len(FIELDS) + 3)}, " \
                       f"not {pe}, {hearing}: is {pk3} this repo's game code?"
            client = int(m.group(1))
            reports.setdefault(client, []).append(dict(zip(FIELDS, (float(x) for x in m.groups()[1:len(FIELDS) + 1]))))
            if len(reports) == len(bots) and all(len(r) >= args.intervals for r in reports.values()):
                break
    finally:
        timer.cancel()
        proc.kill()
        proc.wait()
    if len(reports) < len(bots) or any(len(r) < args.intervals for r in reports.values()):
        return f"{sum(len(r) for r in reports.values())} of {len(bots) * args.intervals} reports " \
               "(no bot_perceptionstats lines: game code without it, or the server stopped)"
    last = [r[args.intervals - 1] for r in reports.values()]
    last[0]["loops"] = len(loops)
    return last


def total(bots):
    """Sum over bots; mean times are summed weighted by their counts (mean() divides)."""
    t = dict.fromkeys(FIELDS + EXTRA, 0.0)
    for b in bots:
        t["loops"] += b.get("loops", 0)
        for k in SUMMED:
            t[k] += b[k]
        for k, n in MEANS.items():
            t[k] += b[k] * b[n]
    return t


def mean(t, k):
    return t[k] / t[MEANS[k]] if t[MEANS[k]] else 0.0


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
            jobs = {(m, s, c): pool.submit(run_match, args, ded, basepath, pk3, work, m, s, c)
                    for m in maps for s in seeds for c in CONFIGS}
            results = {k: f.result() for k, f in jobs.items()}
    finally:
        # also after an exception or Ctrl-C
        shutil.rmtree(work, ignore_errors=True)

    failed = False
    grand = {c: dict.fromkeys(FIELDS + EXTRA, 0.0) for c in CONFIGS}
    print_header()
    for m in maps:
        sums = {c: dict.fromkeys(FIELDS + EXTRA, 0.0) for c in CONFIGS}
        for s in seeds:
            bad = [f"{c}: {results[(m, s, c)]}" for c in CONFIGS if isinstance(results[(m, s, c)], str)]
            if bad:
                print(f"FAIL {m} seed {s}: " + "; ".join(bad))
                failed = True
                continue
            for c in CONFIGS:
                t = total(results[(m, s, c)])
                for k in FIELDS + EXTRA:
                    sums[c][k] += t[k]
                    grand[c][k] += t[k]
                if args.verbose:
                    print(f"     {m} seed {s} {c}: " + ", ".join(f"{k} {t[k]:g}" for k in SUMMED + EXTRA))
        for c in CONFIGS:
            print_row(m, c, sums[c])
    for c in CONFIGS:
        print_row("all", c, grand[c])

    off, vis, hear = grand["off"], grand["vision"], grand["hearing"]
    if off["reactions"] and vis["reactions"] and hear["reactions"]:
        def rate(t, n, d):
            return t[n] / t[d] if t[d] else 0.0
        checks = []
        for name, on in (("vision", vis), ("hearing", hear)):
            checks += [(on["unseen"] == 0, f"{name}: enemies taken on unseen {off['unseen']:g} -> {on['unseen']:g}, "
                                           f"without line of sight {off['nolos']:g} -> {on['nolos']:g}"),
                       (mean(on, "reaction") > mean(off, "reaction"),
                        f"{name}: mean reaction time {mean(off, 'reaction'):.3f} s -> {mean(on, 'reaction'):.3f} s"),
                       (on["kills"] >= off["kills"] / 2, f"{name}: kills {off['kills']:g} -> {on['kills']:g}")]
        checks += [
            (vis["unknown"] < off["unknown"] / 100, f"vision: turns to an unseen enemy without memory of it {off['unknown']:g} -> "
                                                    f"{vis['unknown']:g} (to an unseen enemy {off['toenemy']:g} -> {vis['toenemy']:g}, "
                                                    f"to any unseen opponent {off['turns']:g} -> {vis['turns']:g})"),
            (hear["heard"] > 0 and hear["soundturns"] > 0 and hear["investigations"] > 0,
             f"hearing: {hear['heard']:g} sounds heard, {hear['soundturns']:g} turns toward one "
             f"({hear['found']:g} found the opponent), {hear['investigations']:g} investigations"),
            (rate(hear, "firereactions", "unseenfire") > rate(vis, "firereactions", "unseenfire"),
             "unseen fire nearby that got a reaction: off {:.1%}, vision {:.1%}, hearing {:.1%}; mean time {:.3f} / {:.3f} / {:.3f} s".format(
                 rate(off, "firereactions", "unseenfire"), rate(vis, "firereactions", "unseenfire"),
                 rate(hear, "firereactions", "unseenfire"), mean(off, "firereaction"), mean(vis, "firereaction"),
                 mean(hear, "firereaction"))),
            (rate(hear, "behindreactions", "behindfire") > rate(vis, "behindreactions", "behindfire"),
             "shots from behind that got a reaction: off {:.1%}, vision {:.1%}, hearing {:.1%} (of {:g} / {:g} / {:g}); "
             "mean time {:.3f} / {:.3f} / {:.3f} s".format(
                 rate(off, "behindreactions", "behindfire"), rate(vis, "behindreactions", "behindfire"),
                 rate(hear, "behindreactions", "behindfire"), off["behindfire"], vis["behindfire"], hear["behindfire"],
                 mean(off, "behindreaction"), mean(vis, "behindreaction"), mean(hear, "behindreaction"))),
            (hear["loops"] <= max(off["loops"], vis["loops"]),
             f"AI node loops (a bot switching nodes more than 50 times in a think): off {off['loops']:g}, "
             f"vision {vis['loops']:g}, hearing {hear['loops']:g}"),
            (rate(hear, "ambushesheard", "ambushes") > rate(vis, "ambushesheard", "ambushes"),
             "ambushes heard first: off {:.1%}, vision {:.1%}, hearing {:.1%} (of {:g} / {:g} / {:g})".format(
                 rate(off, "ambushesheard", "ambushes"), rate(vis, "ambushesheard", "ambushes"),
                 rate(hear, "ambushesheard", "ambushes"), off["ambushes"], vis["ambushes"], hear["ambushes"])),
        ]
        for ok, text in checks:
            print(f"{'pass' if ok else 'FAIL'} {text}")
            failed |= not ok
    else:
        print("FAIL no reactions")
        failed = True

    print(f"{'FAILED' if failed else 'all passed'} ({time.time() - start:.0f} s)")
    return 1 if failed else 0


def print_header():
    print(f"{'map':<11} {'config':>7} {'sights':>7} {'reactions':>9} {'reaction s':>10} {'acquired':>8} {'unseen':>7} "
          f"{'no LOS':>7} {'turns unseen':>12} {'to enemy':>8} {'unknown':>7} {'heard':>7} {'snd turns':>9} {'found':>6} "
          f"{'invest.':>7} {'unseen fire':>11} {'reacted':>7} {'fire s':>6} {'behind':>6} {'reacted':>7} {'s':>6} {'ambushes':>8} {'heard 1st':>9} "
          f"{'kills':>6} {'deaths':>6} {'score':>6}")


def print_row(name, config, r):
    print(f"{name:<11} {config:>7} {r['sights']:>7.0f} {r['reactions']:>9.0f} {mean(r, 'reaction'):>10.3f} {r['acquired']:>8.0f} "
          f"{r['unseen']:>7.0f} {r['nolos']:>7.0f} {r['turns']:>12.0f} {r['toenemy']:>8.0f} {r['unknown']:>7.0f} "
          f"{r['heard']:>7.0f} {r['soundturns']:>9.0f} {r['found']:>6.0f} {r['investigations']:>7.0f} {r['unseenfire']:>11.0f} "
          f"{r['firereactions']:>7.0f} {mean(r, 'firereaction'):>6.3f} {r['behindfire']:>6.0f} {r['behindreactions']:>7.0f} "
          f"{mean(r, 'behindreaction'):>6.3f} {r['ambushes']:>8.0f} {r['ambushesheard']:>9.0f} "
          f"{r['kills']:>6.0f} {r['deaths']:>6.0f} {r['score']:>6.0f}")


if __name__ == "__main__":
    sys.exit(main())
