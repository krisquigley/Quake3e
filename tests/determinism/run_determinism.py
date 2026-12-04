#!/usr/bin/env python3
"""
Determinism test: runs the same bot match on a headless dedicated server
several times in deterministic mode and checks that every game frame hashes
the same in every run.

    python3 tests/determinism/run_determinism.py
    python3 tests/determinism/run_determinism.py --map q3dm17 --bots sarge,doom,major --frames 4800
    python3 tests/determinism/run_determinism.py --game cpma --bots arQon,rat --sv-fps 40 --skill 5
    python3 tests/determinism/run_determinism.py --snapshots --against <other build>/quake3e.ded.x64

What the engine does (see com_deterministic and sv_snapshotHash):
  - com_deterministic 1: the game and bots see a test clock, the random seed
    comes from com_seed, and every host frame runs exactly one server frame,
    back to back with no waiting.
  - sv_snapshotHash: one hash per game frame of every linked entity and every
    client's player state; sv_snapshotHashDetail 1 adds per-entity hashes.

By default a final run with a different seed checks that the hashes do change
(otherwise the test would pass even if nothing were hashed).

Every bot asked for must be in the game, or the run is a setup error: a bot
that fails to load leaves the map empty, where every run, whatever its seed,
gives the same frames. CPMA's bots (arQon, rat, aph) are defined for skill 5
only; at any other skill botlib falls back to default_c.c, whose chat file
CPMA can't load, so they need --skill 5 (#323).

--snapshots (sv_snapshotHashDetail 2) also hashes each client's snapshot: the
entity numbers and area bits network relevance chose to send it (S lines),
and the entity states it holds (U lines; older builds write none).
--against <binary> runs the same seed on a second build, which must give the
same frames (and snapshots): a refactor that claims no behaviour change is
checked against a build without it. --snapshots also compares the relevance
state each game frame (R lines: area portals and the provider's own state),
and --relevance chooses the provider (sv_relevance). Builds older than
sv_snapshotHashDetail 2 write no snapshot lines, and builds older than
relevance API version 2 no R lines: whichever a run lacks is left out of the
comparison, with a warning. --against-relevance <provider> runs the --against
build with another provider (the same binary may be given): its snapshots must
match, and the relevance state, which is the provider's own, isn't compared.
--set NAME VALUE sets a cvar in every run, and --against-set NAME VALUE in the
--against run only, after the others, so it can override them (for example
sv_relevance, to check that a game module's own choice wins: #171).
--pk3 FILE puts a pk3, such as this repo's QVMs (make qvm-pk3), in every
run's mod folder.

Exit status 0 when all runs match (and the different seed diverges), 1 when
they don't, 2 on a setup error. A JSON report goes to --json if given.
Never pass timescale: the dedicated server runs bot AI once per host frame.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, find_engine  # noqa: E402  (tests/common: every harness starts the engine through it)
HASH_FILE = "determinism.hash"


DETAIL_KINDS = {"E": "entity", "C": "client", "S": "snapshot", "U": "update"}
# written with sv_snapshotHashDetail 2 by builds that have them: left out of a
# comparison when a run lacks them
OPTIONAL_KINDS = ("snapshot", "update", "relevance")


def read_frames(path):
    """{time: frame hash} and {time: {key: hash}} from a hash file."""
    frames, detail = {}, {}
    order = []
    if not os.path.exists(path):
        return order, frames, detail
    with open(path, encoding="ascii", errors="replace") as f:
        for line in f:
            parts = line.split()
            if len(parts) == 3 and parts[0] == "F":
                t = int(parts[1])
                if t not in frames:
                    order.append(t)
                frames[t] = parts[2]
            elif len(parts) == 4 and parts[0] in DETAIL_KINDS:
                detail.setdefault(int(parts[1]), {})[f"{DETAIL_KINDS[parts[0]]} {parts[2]}"] = parts[3]
            elif len(parts) == 3 and parts[0] == "R":
                # the relevance state: area portals and the provider's own
                detail.setdefault(int(parts[1]), {})["relevance 0"] = parts[2]
    return order, frames, detail


def run_once(args, seed, workdir, label, engine=None, relevance=None):
    home = os.path.join(workdir, label)
    os.makedirs(home, exist_ok=True)
    gamedir = args.game
    hash_path = os.path.join(home, gamedir, HASH_FILE)
    for pk3 in args.pk3 or []:
        os.makedirs(os.path.join(home, gamedir), exist_ok=True)
        shutil.copy(pk3, os.path.join(home, gamedir))
    cmd = engine_command(engine or args.engine, os.path.expanduser(args.basepath), home) + [
           "+set", "com_deterministic", "0" if args.control else "1",
           "+set", "com_seed", str(seed),
           "+set", "dedicated", "1",
           "+set", "net_enabled", "0",
           "+set", "sv_pure", "0",
           "+set", "vm_game", str(args.vm),
           "+set", "sv_fps", str(args.sv_fps),
           "+set", "bot_thinktime", str(args.bot_thinktime),
           "+set", "sv_snapshotHash", HASH_FILE,
           "+set", "sv_snapshotHashDetail", "2" if args.snapshots else "1",
           "+set", "sv_relevance", relevance or args.relevance,
           "+set", "timelimit", "0", "+set", "fraglimit", "0"]
    for name, value in (args.set or []) + (args.against_set or [] if label == "against" else []):
        cmd += ["+set", name, value]
    if args.game != "baseq3":
        cmd += ["+set", "fs_game", args.game]
    cmd += ["+map", args.map]
    for b in [b for b in args.bots.split(",") if b]:
        cmd += ["+addbot", b, str(args.skill)]
    log = open(os.path.join(home, "console.log"), "w")
    start = time.time()
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, env=engine_env())
    frames = 0
    try:
        while time.time() - start < args.timeout:
            if proc.poll() is not None:
                break
            time.sleep(0.25)
            if os.path.exists(hash_path):
                with open(hash_path, "rb") as f:
                    frames = f.read().count(b"\nF ")
                if frames >= args.frames:
                    break
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(10)
            except subprocess.TimeoutExpired:
                proc.kill()
        log.close()
    elapsed = time.time() - start
    order, fr, det = read_frames(hash_path)
    return {"label": label, "seed": seed, "frames": len(order), "seconds": round(elapsed, 1),
            "exit": proc.returncode, "home": home, "order": order, "hashes": fr, "detail": det}


def bots_missing(args, runs):
    """Runs whose hashes hold fewer clients than the bots asked for, with the
    console's bot errors."""
    want = len([b for b in args.bots.split(",") if b])
    bad = []
    for r in runs:
        clients = {k for d in r["detail"].values() for k in d if k.startswith("client ")}
        if len(clients) < want:
            errors = []
            log = os.path.join(r["home"], "console.log")
            if os.path.exists(log):
                with open(log, encoding="ascii", errors="replace") as f:
                    errors = [line.strip() for line in f
                              if "BotAISetupClient failed" in line or "bots/" in line and "couldn't" in line]
            bad.append((r, len(clients), errors))
    return want, bad


def first_divergence(a, b, limit, skip=()):
    """First frame time where two runs differ, and what differs there."""
    for t in a["order"][:limit]:
        if t not in b["hashes"]:
            return t, ["frame missing in " + b["label"]]
        da, db = a["detail"].get(t, {}), b["detail"].get(t, {})
        if skip:
            da = {k: v for k, v in da.items() if not k.startswith(skip)}
            db = {k: v for k, v in db.items() if not k.startswith(skip)}
        if a["hashes"][t] != b["hashes"][t] or da != db:
            keys = sorted(set(da) | set(db), key=lambda k: (k.split()[0], int(k.split()[1])))
            diff = [k + (" only in " + (a["label"] if k in da else b["label"]) if (k in da) != (k in db) else "")
                    for k in keys if da.get(k) != db.get(k)]
            return t, diff
    return None, []


def main():
    ap = argparse.ArgumentParser(description="Check that repeated bot matches give identical game frames.")
    ap.add_argument("--engine", help="dedicated server binary (default: find_engine in tests/common/engine_launch.py)")
    ap.add_argument("--basepath", default="~/Downloads/q3a", help="game data folder containing baseq3/")
    ap.add_argument("--game", default="baseq3", help="mod (fs_game)")
    ap.add_argument("--map", default="q3dm6")
    ap.add_argument("--bots", default="sarge,doom,major,keel", help="comma-separated bot names")
    ap.add_argument("--skill", type=int, default=4)
    ap.add_argument("--frames", type=int, default=2400, help="game frames to compare (2400 = 2 min at sv_fps 20)")
    ap.add_argument("--runs", type=int, default=2)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--sv-fps", type=int, default=20)
    ap.add_argument("--bot-thinktime", type=int, default=100)
    ap.add_argument("--vm", type=int, default=2, help="vm_game: 2 compiled QVM, 1 interpreted QVM, 0 native")
    ap.add_argument("--timeout", type=float, default=120, help="seconds per run")
    ap.add_argument("--no-seed-check", action="store_true", help="skip the run with a different seed")
    ap.add_argument("--control", action="store_true",
                    help="run without com_deterministic (in real time) to show that the runs then differ")
    ap.add_argument("--snapshots", action="store_true",
                    help="also hash each client's snapshot contents and the relevance state "
                         "(sv_snapshotHashDetail 2)")
    ap.add_argument("--relevance", default="bsp",
                    help="network relevance provider (sv_relevance): bsp or everyone. A build "
                         "without sv_relevance always uses bsp")
    ap.add_argument("--against", help="a second server binary that must give the same frames for the same seed")
    ap.add_argument("--against-relevance", help="run --against with this sv_relevance; its relevance state "
                                                "is then not compared")
    ap.add_argument("--against-skip", action="append", metavar="KIND",
                    help="with --against-relevance, also leave this kind (e.g. update) out of that comparison")
    ap.add_argument("--set", nargs=2, action="append", metavar=("NAME", "VALUE"), help="set a cvar in every run")
    ap.add_argument("--against-set", nargs=2, action="append", metavar=("NAME", "VALUE"),
                    help="set a cvar in the --against run only, after --set and --relevance")
    ap.add_argument("--pk3", action="append", metavar="FILE", help="copy this pk3 into every run's mod folder")
    ap.add_argument("--keep", action="store_true", help="keep the run folders (logs and hash files)")
    ap.add_argument("--json", help="write a JSON report here")
    args = ap.parse_args()

    args.engine = args.engine or find_engine(dedicated=True)
    if not args.engine or not os.path.isfile(args.engine):
        print("No dedicated server binary; build with 'make release' or pass --engine.", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(os.path.expanduser(args.basepath), "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath.", file=sys.stderr)
        return 2

    if args.against and not os.path.isfile(args.against):
        print(f"No such binary: {args.against}", file=sys.stderr)
        return 2
    for pk3 in args.pk3 or []:
        if not os.path.isfile(pk3):
            print(f"No such pk3: {pk3}", file=sys.stderr)
            return 2

    workdir = tempfile.mkdtemp(prefix="q3det-")
    if "+" in workdir:
        print(f"The temporary folder {workdir} contains '+', which the engine's command line can't take.",
              file=sys.stderr)
        return 2
    print(f"{os.path.relpath(args.engine, REPO)}: {args.game} {args.map}, bots {args.bots} (skill {args.skill}), "
          f"sv_fps {args.sv_fps}, {args.frames} frames, seed {args.seed}")
    runs = []
    for i in range(args.runs):
        r = run_once(args, args.seed, workdir, f"run{i + 1}")
        print(f"  {r['label']}: {r['frames']} frames in {r['seconds']} s")
        runs.append(r)
    if args.against:
        r = run_once(args, args.seed, workdir, "against", engine=args.against, relevance=args.against_relevance)
        print(f"  {r['label']} ({os.path.relpath(args.against, REPO)}): {r['frames']} frames in {r['seconds']} s")
        runs.append(r)
    other = None
    if not args.no_seed_check:
        # no '+' in labels: they become paths on the command line, where '+' starts a command
        other = run_once(args, args.seed + 1, workdir, f"seed{args.seed + 1}")
        print(f"  {other['label']}: {other['frames']} frames in {other['seconds']} s")

    want, bad = bots_missing(args, runs + ([other] if other else []))
    if bad:
        sys.stdout.flush()
        for r, n, errors in bad:
            print(f"ERROR: {r['label']} has {n} of {want} bots in the game (see {r['home']}/console.log)",
                  file=sys.stderr)
            for line in errors[:6]:
                print("    " + line, file=sys.stderr)
        if args.game == "cpma" and args.skill != 5:
            print("CPMA's bots are defined for skill 5 only: pass --skill 5.", file=sys.stderr)
        print(f"Run folders: {workdir}")
        return 2

    ok = True
    report = {"engine": args.engine, "game": args.game, "map": args.map, "bots": args.bots,
              "sv_fps": args.sv_fps, "frames": args.frames, "seed": args.seed, "runs": [], "result": None}
    # the seed run counts too: if it alone kept a kind, it would diverge on
    # that from the first frame, whatever the game state did
    compared = runs + ([other] if other else [])
    for kind in OPTIONAL_KINDS if args.snapshots else ():
        with_kind = [r for r in compared if any(k.startswith(kind + " ") for d in r["detail"].values() for k in d)]
        if len(with_kind) != len(compared):
            print("WARNING: " + ", ".join(r["label"] for r in compared if r not in with_kind) +
                  f" wrote no {kind} hashes (an older build?); leaving them out of the comparison")
            for r in compared:
                for d in r["detail"].values():
                    for k in [k for k in d if k.startswith(kind + " ")]:
                        del d[k]
    base = runs[0]
    if base["frames"] < args.frames:
        print(f"FAIL: {base['label']} only reached {base['frames']} frames (see {base['home']}/console.log)")
        ok = False
    for r in runs[1:]:
        skip = (("relevance ",) + tuple(k + " " for k in args.against_skip or [])
                if r["label"] == "against" and args.against_relevance else ())
        t, diff = first_divergence(base, r, args.frames, skip)
        entry = {"run": r["label"], "frames": r["frames"], "first_divergence": t, "differs": diff[:20]}
        report["runs"].append(entry)
        if t is None and r["frames"] >= min(args.frames, base["frames"]):
            print(f"PASS: {r['label']} matches {base['label']} for {min(args.frames, base['frames'])} frames")
        else:
            ok = False
            if t is None:
                print(f"FAIL: {r['label']} stopped at {r['frames']} frames")
            else:
                print(f"FAIL: {r['label']} diverges from {base['label']} at time {t} ms "
                      f"(frame {base['order'].index(t) + 1}): {', '.join(diff[:10]) or 'frame hash only'}")
    if other:
        t, diff = first_divergence(base, other, args.frames)
        report["seed_check"] = {"frames": other["frames"], "first_divergence": t}
        if other["frames"] < args.frames:
            print(f"FAIL: the seed {args.seed + 1} run only reached {other['frames']} frames "
                  f"(see {other['home']}/console.log)")
            ok = False
        elif t is None:
            print("FAIL: a different seed gave identical frames, so the hash isn't seeing the game state")
            ok = False
        else:
            print(f"PASS: seed {args.seed + 1} diverges at time {t} ms, as it should")
    report["result"] = "pass" if ok else "fail"
    if args.json:
        with open(args.json, "w") as f:
            json.dump(report, f, indent=1)
    if args.keep or not ok:
        print(f"Run folders: {workdir}")
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
