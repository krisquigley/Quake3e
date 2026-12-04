#!/usr/bin/env python3
"""
Compatibility regression runs: plays the unchanged retail baseq3 game code and
CPMA on this engine build, headless, and fails on VM errors, engine errors or
crashes. Engine upgrades must never break existing mods (docs/game-api policy).

    python3 tests/compat/run_compat.py
    python3 tests/compat/run_compat.py --only server --json report.json

Cases:
  server-<mod>   dedicated server with bots in deterministic mode (fast, no
                 waiting), checks the game ran and players scored
  demo-baseq3    client plays the retail 'four' demo with timedemo
  local-<mod>    client starts a local game with a bot, runs a few hundred
                 frames and quits (exercises game, cgame and ui together)
With --ours (default when it has been built), the baseq3 cases are repeated
with this repo's own QVMs (build/*/baseq3/zz-quake3e-game.pk3, from
'make qvm-pk3').

Clients run headless with SDL's offscreen video driver, so they need a GPU
but no display; where that driver doesn't work (the SDL bundled for macOS has
none) each opens a window instead (#304).
Each case uses its own temporary home folder. Exit status 0 when every case
passes, 1 otherwise, 2 on a setup error. Never pass timescale.
"""

import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, headless_client  # noqa: E402  (tests/common: every harness starts the engine through it)

# lines that mean something went wrong (the engine prints these for VM faults,
# bad syscalls, ERR_DROP / ERR_FATAL and crashes)
ERROR_PATTERNS = [
    r"VM error", r"Bad (game|cgame|ui) system trap", r"\bERROR:", r"Sys_Error", r"Signal caught",
    r"Exception", r"recursive error", r"VM_Create on .* failed", r"Couldn't load .*\.qvm",
    r"bad pointer", r"Loss of control in VM",
]
ERROR_RE = re.compile("|".join(ERROR_PATTERNS), re.IGNORECASE)

# known harmless lines that match the patterns above
IGNORE_PATTERNS = [
    r"Signal caught \(15\)",                       # the script stopping a dedicated server
    r"Could not open player filter file",          # CPMA, on every start without filters.txt
]
IGNORE_RE = re.compile("|".join(IGNORE_PATTERNS), re.IGNORECASE)


def find_binary(server):
    pat = "quake3e.ded*" if server else "quake3e*"
    for d in sorted(glob.glob(os.path.join(REPO, "build", "release-*"))) + \
            sorted(glob.glob(os.path.join(REPO, "build", "debug-*"))):
        for p in sorted(glob.glob(os.path.join(d, pat))):
            name = os.path.basename(p)
            if not os.path.isfile(p) or name.endswith((".so", ".dll", ".dylib")):
                continue
            if server == ("ded" in name):
                return p
    return None


def find_our_pk3():
    found = sorted(glob.glob(os.path.join(REPO, "build", "release-*", "baseq3", "zz-quake3e-game.pk3")))
    return found[0] if found else None


def run_case(case, args, workdir):
    home = os.path.join(workdir, case["name"])
    game = case["game"]
    os.makedirs(os.path.join(home, game), exist_ok=True)
    os.makedirs(os.path.join(home, "baseq3"), exist_ok=True)
    if case.get("pk3"):
        shutil.copy(case["pk3"], os.path.join(home, "baseq3", os.path.basename(case["pk3"])))
    if case.get("cfg"):
        with open(os.path.join(home, game, "compat.cfg"), "w") as f:
            f.write(case["cfg"])
    engine = args.server if case["server"] else args.client
    # the retail cases get the retail QVMs on macOS too, where ours sit beside
    # the binary; the -ours cases have them copied into the home above
    cmd = engine_command(engine, os.path.expanduser(args.basepath), home) + [
        "+set", "sv_pure", "0", "+set", "com_hunkMegs", "128"]
    if game != "baseq3":
        cmd += ["+set", "fs_game", game]
    cmd += case["args"]
    env = engine_env()
    if not case["server"]:
        env, video = headless_client(engine, os.path.expanduser(args.basepath), os.path.join(workdir, "video-probe"))
        cmd += video
    log_path = os.path.join(home, "console.log")
    start = time.time()
    with open(log_path, "w") as log:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, env=env)
        timed_out = False
        try:
            if case["server"]:
                # deterministic server: stop once enough frames are hashed
                hash_path = os.path.join(home, game, "compat.hash")
                while time.time() - start < args.timeout and proc.poll() is None:
                    time.sleep(0.25)
                    if os.path.exists(hash_path):
                        with open(hash_path, "rb") as f:
                            if f.read().count(b"\nF ") >= case["frames"]:
                                break
                if proc.poll() is None:
                    proc.terminate()
            proc.wait(timeout=max(1, args.timeout - (time.time() - start)))
        except subprocess.TimeoutExpired:
            timed_out = True
            proc.kill()
            proc.wait()
    elapsed = time.time() - start
    with open(log_path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    errors = [l.strip() for l in text.splitlines() if ERROR_RE.search(l) and not IGNORE_RE.search(l)]
    errors += [l.strip() for l in text.splitlines() if "BotAISetupClient failed" in l]
    problems = []
    if timed_out:
        problems.append(f"timed out after {args.timeout:.0f} s")
    if not case["server"] and proc.returncode not in (0,) and not timed_out:
        problems.append(f"exit code {proc.returncode}")
    if errors:
        problems += errors[:5]
    for want, what in case.get("expect", []):
        if not re.search(want, text, re.MULTILINE):
            problems.append(f"missing: {what}")
    return {"name": case["name"], "ok": not problems, "seconds": round(elapsed, 1), "problems": problems,
            "log": log_path, "kills": len(re.findall(r"^Kill:", text, re.MULTILINE))}


def build_cases(args, ours):
    quit_after = lambda frames: "".join("wait 100\n" for _ in range(frames // 100)) + "quit\n"
    cases = []

    def server(name, game, mapname, bots, pk3=None, skill=4):
        a = ["+set", "dedicated", "1", "+set", "net_enabled", "0", "+set", "com_deterministic", "1",
             "+set", "sv_snapshotHash", "compat.hash", "+set", "fraglimit", "0", "+set", "timelimit", "0",
             "+set", "vm_game", "2", "+map", mapname]
        for b in bots:
            a += ["+addbot", b, str(skill)]
        cases.append({"name": name, "game": game, "server": True, "frames": args.frames, "args": a, "pk3": pk3,
                      "expect": [(r"^Kill:", "any kill (bots fought)")]})

    def local(name, game, mapname, bot, pk3=None, skill=3):
        a = ["+set", "vm_game", "2", "+set", "vm_cgame", "2", "+set", "vm_ui", "2", "+set", "r_mode", "-1",
             "+set", "r_customwidth", "640", "+set", "r_customheight", "480", "+set", "s_initsound", "0",
             "+set", "com_maxfps", "125", "+map", mapname, "+addbot", bot, str(skill), "+exec", "compat.cfg"]
        cases.append({"name": name, "game": game, "server": False, "args": a, "pk3": pk3,
                      "cfg": quit_after(args.client_frames),
                      "expect": [(r"entered the (game|arena)", "a client entered the game")]})

    def demo(name, pk3=None):
        a = ["+set", "vm_cgame", "2", "+set", "vm_ui", "2", "+set", "s_initsound", "0", "+set", "r_mode", "-1",
             "+set", "r_customwidth", "640", "+set", "r_customheight", "480",
             "+set", "nextdemo", "quit", "+set", "timedemo", "1", "+demo", "four"]
        cases.append({"name": name, "game": "baseq3", "server": False, "args": a, "pk3": pk3,
                      "expect": [(r"\d+ frames, [\d.]+ seconds", "the demo played to the end")]})

    if args.only in (None, "server"):
        server("server-baseq3", "baseq3", "q3dm17", ["sarge", "doom", "major", "keel"])
        if os.path.isdir(os.path.join(os.path.expanduser(args.basepath), "cpma")):
            # CPMA's bots only have full data (chat files) at skill 5
            server("server-cpma", "cpma", "cpm22", ["arQon", "rat"], skill=5)
        if ours:
            server("server-ours", "baseq3", "q3dm17", ["sarge", "doom", "major", "keel"], ours)
    if args.only in (None, "client"):
        demo("demo-baseq3")
        local("local-baseq3", "baseq3", "q3dm6", "sarge")
        if os.path.isdir(os.path.join(os.path.expanduser(args.basepath), "cpma")):
            local("local-cpma", "cpma", "cpm22", "arQon", skill=5)
        if ours:
            demo("demo-ours", ours)
            local("local-ours", "baseq3", "q3dm6", "sarge", ours)
    return cases


def main():
    ap = argparse.ArgumentParser(description="Check retail baseq3 and CPMA still run on this engine build.")
    ap.add_argument("--basepath", default="~/Downloads/q3a", help="game data folder containing baseq3/ (and cpma/)")
    ap.add_argument("--only", choices=["server", "client"], help="run only server or only client cases")
    ap.add_argument("--frames", type=int, default=6000, help="server game frames per case (6000 = 5 min at 20 fps)")
    ap.add_argument("--client-frames", type=int, default=600, help="client frames for the local-game cases")
    ap.add_argument("--ours", dest="ours", action="store_true", default=None,
                    help="also run with this repo's QVMs (default: when the pk3 has been built)")
    ap.add_argument("--no-ours", dest="ours", action="store_false")
    ap.add_argument("--timeout", type=float, default=180, help="seconds per case")
    ap.add_argument("--keep", action="store_true", help="keep the case folders (logs)")
    ap.add_argument("--json", help="write a JSON report here")
    args = ap.parse_args()

    args.server, args.client = find_binary(True), find_binary(False)
    if not os.path.isfile(os.path.join(os.path.expanduser(args.basepath), "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath.", file=sys.stderr)
        return 2
    if (args.only != "client" and not args.server) or (args.only != "server" and not args.client):
        print("Engine not built; run 'make release'.", file=sys.stderr)
        return 2
    ours = find_our_pk3()
    if args.ours is False:
        ours = None
    elif args.ours and not ours:
        print("No zz-quake3e-game.pk3; run 'make qvm-pk3'.", file=sys.stderr)
        return 2

    workdir = tempfile.mkdtemp(prefix="q3compat-")
    results = []
    for case in build_cases(args, ours):
        r = run_case(case, args, workdir)
        results.append(r)
        extra = f", {r['kills']} kills" if r["kills"] else ""
        print(f"{'PASS' if r['ok'] else 'FAIL'}  {r['name']:<14} {r['seconds']:>6.1f} s{extra}")
        for p in r["problems"]:
            print(f"        {p}")
    ok = all(r["ok"] for r in results)
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"result": "pass" if ok else "fail", "cases": results}, f, indent=1)
    if args.keep or not ok:
        print(f"Logs: {workdir}")
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
