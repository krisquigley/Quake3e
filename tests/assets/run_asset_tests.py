#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Asset pipeline tests (#41): the test map kqcook1 cooked with the pinned tools.

    python3 tools/assets/build_maptools.py        # once
    python3 tests/assets/run_asset_tests.py
    python3 tests/assets/run_asset_tests.py --only cook --json report.json
    python3 tests/assets/run_asset_tests.py --update-golden

Groups:
  cook   (#140) cooks tests/assets/content's kqcook1 twice, into two folders
         at different depths, and checks that the BSP and AAS are
         byte-identical, and that their SHA-256 match this build's goldens in
         tests/assets/golden.json (key: <os>-<arch>, e.g. linux-x86_64).
  load   (#141) the client loads the cooked map with each renderer, headless
         (SDL_VIDEODRIVER=offscreen, no sound), and its screenshot shows a
         lit world, not a blank or black frame.
  bots   (#141) a dedicated server plays a bot match on the cooked map at
         normal speed (real time; never timescale, no com_deterministic):
         the AAS loads, each bot picks up the armour on the ledge reached by
         the stairs and the rocket launcher on the ledge reached by the jump
         pad, and bot_speedstats shows the bots moving.
  stale  (#141) the same server with a BSP changed after bspc ran: botlib
         must refuse the AAS as out of date.

load, bots and stale need the engine (make release) and the retail data
(--basepath, default ~/Downloads/q3a) for the game code, bots and items;
nothing from it is copied into the repo. They take about two minutes.

Exit status 0 pass, 1 fail, 2 setup missing (tools not built: run
tools/assets/build_maptools.py; or no engine or retail data).
"""

import argparse
import glob
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tools", "assets"))
import cook_map  # noqa: E402

CONTENT = os.path.join(REPO, "tests", "assets", "content")
GOLDEN = os.path.join(REPO, "tests", "assets", "golden.json")
MAP = "kqcook1"


def build_key():
    machine = platform.machine().lower()
    machine = {"amd64": "x86_64", "arm64": "aarch64"}.get(machine, machine)
    return f"{platform.system().lower()}-{machine}"


def load_golden():
    if os.path.isfile(GOLDEN):
        with open(GOLDEN, encoding="utf-8") as f:
            return json.load(f)
    return {}


def test_cook(args, work, results):
    """Two cooks are byte-identical and match the goldens."""
    first = cook_map.cook(CONTENT, MAP, os.path.join(work, "a"), args.tools)
    second = cook_map.cook(CONTENT, MAP, os.path.join(work, "b", "deeper", "still"), args.tools)
    identical = True
    for name in sorted(first["files"]):
        same = first["files"][name] == second["files"][name]
        identical = identical and same
        results.append({"case": f"cook/identical/{name}", "pass": same,
                        "detail": first["files"][name] if same else f"{first['files'][name]} vs {second['files'][name]}"})

    key = build_key()
    golden = load_golden()
    if args.update_golden:
        if not identical:
            results.append({"case": "cook/golden", "pass": False, "detail": "two cooks differ; goldens not recorded"})
            return
        golden.setdefault(key, {})[MAP] = {"tools": first["tools"], "compilers": first["compilers"],
                                           "files": first["files"]}
        with open(GOLDEN, "w", encoding="utf-8") as f:
            json.dump(golden, f, indent=2, sort_keys=True)
            f.write("\n")
        results.append({"case": "cook/golden", "pass": True, "detail": f"recorded {key}"})
        return
    want = golden.get(key, {}).get(MAP)
    if want is None:
        results.append({"case": "cook/golden", "pass": False,
                        "detail": f"no golden for {key}; record it with --update-golden"})
        return
    if want["tools"] != first["tools"]:
        results.append({"case": "cook/golden", "pass": False,
                        "detail": f"goldens were recorded with tools {want['tools']}, these are {first['tools']}"})
        return
    hint = ""
    if want.get("compilers") != first["compilers"]:
        hint = f" (goldens built with {want.get('compilers')}, these tools with {first['compilers']})"
    for name, digest in sorted(first["files"].items()):
        ok = want["files"].get(name) == digest
        results.append({"case": f"cook/golden/{name}", "pass": ok,
                        "detail": digest if ok else f"{digest}, golden {want['files'].get(name)}{hint}"})


def find_engine(dedicated):
    for d in sorted(glob.glob(os.path.join(REPO, "build", "release-*"))):
        for p in sorted(glob.glob(os.path.join(d, "quake3e*"))):
            name = os.path.basename(p)
            if os.path.isfile(p) and os.access(p, os.X_OK) and not name.endswith((".so", ".dll", ".dylib")) \
                    and dedicated == (".ded" in name):
                return p
    return None


def stage_home(args, work, name, cooked):
    """A fs_homepath holding the cooked map and its shaders as loose files."""
    home = os.path.join(work, name)
    maps = os.path.join(home, "baseq3", "maps")
    scripts = os.path.join(home, "baseq3", "scripts")
    os.makedirs(maps)
    os.makedirs(scripts)
    for ext in (".bsp", ".aas"):
        shutil.copy(os.path.join(cooked, "maps", MAP + ext), maps)
    for shader in glob.glob(os.path.join(CONTENT, "baseq3", "scripts", "*.shader")):
        shutil.copy(shader, scripts)
    return home


def engine_cmd(args, engine, home):
    return [engine, "+set", "fs_basepath", args.basepath, "+set", "fs_homepath", home,
            "+set", "sv_pure", "0", "+set", "net_enabled", "0", "+set", "s_initsound", "0"]


def run_engine(cmd, log_path, timeout, env=None, stop=None):
    """Runs the engine, logging its output; stops it once stop(line) is true or after timeout seconds.

    Returns (log text, timed out)."""
    lines = []
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env=env, text=True, errors="replace")
    timed_out = threading.Event()

    def expire():
        timed_out.set()
        proc.kill()

    timer = threading.Timer(timeout, expire)
    timer.start()
    try:
        for line in proc.stdout:
            lines.append(line)
            if stop and stop(line):
                break
    finally:
        timer.cancel()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
        proc.wait()
    text = "".join(lines)
    with open(log_path, "w", encoding="utf-8") as f:
        f.write(text)
    return text, timed_out.is_set()


ENGINE_ERRORS = re.compile(r"\bERROR:|Error: |Fatal: |Exit: |VM error|Signal caught \((?!15\))|Sys_Error|"
                           r"out of date|couldn't load", re.IGNORECASE)


def engine_errors(text):
    return [l.strip() for l in text.splitlines() if ENGINE_ERRORS.search(l)][:5]


def read_tga(path):
    """(width, height, rgb bytes) of an uncompressed 24- or 32-bit TGA, as the engine writes them."""
    with open(path, "rb") as f:
        d = f.read()
    w, h = struct.unpack_from("<HH", d, 12)
    if d[2] != 2 or d[16] not in (24, 32):
        raise ValueError(f"{path}: TGA type {d[2]}, {d[16]} bits")
    n = d[16] // 8
    px = d[18 + d[0]:18 + d[0] + w * h * n]
    rgb = bytearray()
    for i in range(0, len(px), n):
        rgb += px[i:i + 3]
    return w, h, bytes(rgb)


def test_load(args, work, results):
    """The client loads the cooked map with each renderer and draws a lit world."""
    engine = find_engine(dedicated=False)
    if not engine:
        results.append({"case": "load", "pass": False, "detail": "no client build; run make release"})
        return
    cooked = os.path.join(work, "cooked")
    cook_map.cook(CONTENT, MAP, cooked, args.tools)
    for renderer in args.renderers.split(","):
        case = f"load/{renderer}"
        home = stage_home(args, work, renderer, cooked)
        with open(os.path.join(home, "baseq3", "kqshot.cfg"), "w", encoding="utf-8") as f:
            f.write("wait 100\nwait 100\nwait 100\nscreenshot kqcook1\nwait 10\nquit\n")
        cmd = engine_cmd(args, engine, home) + [
            "+set", "cl_renderer", renderer, "+set", "r_mode", "-1", "+set", "r_customwidth", "640",
            "+set", "r_customheight", "480", "+set", "com_maxfps", "125",
            "+map", MAP, "+exec", "kqshot.cfg"]
        env = dict(os.environ, SDL_VIDEODRIVER="offscreen")
        text, timed_out = run_engine(cmd, os.path.join(home, "console.log"), args.timeout, env=env)
        problems = engine_errors(text)
        if timed_out:
            problems.append(f"timed out after {args.timeout} s")
        if "loaded maps/%s.aas" % MAP not in text:
            problems.append("the AAS didn't load")
        if not re.search(r"entered the game", text):
            problems.append("the player never entered the game")
        shot = os.path.join(home, "baseq3", "screenshots", MAP + ".tga")
        detail = ""
        if os.path.isfile(shot):
            w, h, rgb = read_tga(shot)
            colours = len({rgb[i:i + 3] for i in range(0, len(rgb), 3 * 7)})
            mean = sum(rgb) / len(rgb)
            detail = f"{w}x{h}, mean {mean:.0f}, {colours} colours"
            if colours < 500 or mean < 30:
                problems.append(f"screenshot looks blank: {detail}")
        else:
            problems.append("no screenshot")
        results.append({"case": case, "pass": not problems, "detail": "; ".join(problems) or detail,
                         "log": os.path.join(home, "console.log")})


SPEED_RE = re.compile(r"bot speed: average (\d+) ups, above 400 ups (\d+)% of the time, below 50 ups (\d+)%")
ITEM_RE = re.compile(r"^Item: (\d+) (\S+)", re.MULTILINE)
GOAL_ITEMS = ("item_armor_combat", "weapon_rocketlauncher")  # the stairs ledge, the jump-pad ledge


def server_cmd(args, engine, home, bots):
    cmd = engine_cmd(args, engine, home) + [
        "+set", "dedicated", "1", "+set", "timelimit", "0", "+set", "fraglimit", "0",
        "+set", "bot_speedstats", str(args.speed_interval), "+map", MAP]
    for bot in bots:
        cmd += ["+addbot", bot, "3"]
    return cmd


def test_bots(args, work, results):
    """Bots navigate the cooked map at normal speed."""
    engine = find_engine(dedicated=True)
    if not engine:
        results.append({"case": "bots", "pass": False, "detail": "no dedicated server build; run make release"})
        return
    cooked = os.path.join(work, "cooked")
    cook_map.cook(CONTENT, MAP, cooked, args.tools)
    home = stage_home(args, work, "server", cooked)
    bots = [b for b in args.bots.split(",") if b]
    state = {"speeds": [], "items": {}, "clients": set()}

    def stop(line):
        m = SPEED_RE.search(line)
        if m:
            state["speeds"].append(tuple(int(x) for x in m.groups()))
        m = re.match(r"ClientBegin: (\d+)", line)
        if m:
            state["clients"].add(m.group(1))
        m = ITEM_RE.match(line)
        if m:
            state["items"].setdefault(m.group(1), set()).add(m.group(2))
        done = len(state["clients"]) == len(bots) and all(
            set(GOAL_ITEMS) <= state["items"].get(c, set()) for c in state["clients"])
        return done and len(state["speeds"]) >= args.speed_reports

    start = time.time()
    text, timed_out = run_engine(server_cmd(args, engine, home, bots), os.path.join(home, "console.log"),
                                 args.timeout, stop=stop)
    elapsed = time.time() - start
    problems = engine_errors(text)
    if "loaded maps/%s.aas" % MAP not in text or "AAS initialized." not in text:
        problems.append("the AAS didn't load")
    if len(state["clients"]) != len(bots):
        problems.append(f"{len(state['clients'])} of {len(bots)} bots entered the game")
    for c in sorted(state["clients"]):
        missing = [i for i in GOAL_ITEMS if i not in state["items"].get(c, set())]
        if missing:
            problems.append(f"bot {c} never picked up {', '.join(missing)}")
    if len(state["speeds"]) < args.speed_reports:
        problems.append(f"{len(state['speeds'])} of {args.speed_reports} bot_speedstats reports")
    for avg, _, stopped in state["speeds"]:
        if avg < args.min_speed or stopped > args.max_stopped:
            problems.append(f"bots too slow: average {avg} ups, below 50 ups {stopped}% of the time "
                            f"(need {args.min_speed} ups and at most {args.max_stopped}%)")
    detail = (f"{len(bots)} bots, every one reached both ledges; speeds "
              + ", ".join(f"{a} ups ({s}% stopped)" for a, _, s in state["speeds"]) + f"; {elapsed:.0f} s")
    results.append({"case": "bots", "pass": not problems, "detail": "; ".join(problems) or detail,
                    "log": os.path.join(home, "console.log")})


def test_stale(args, work, results):
    """botlib refuses an AAS cooked from a different BSP."""
    engine = find_engine(dedicated=True)
    if not engine:
        results.append({"case": "stale", "pass": False, "detail": "no dedicated server build; run make release"})
        return
    cooked = os.path.join(work, "cooked")
    cook_map.cook(CONTENT, MAP, cooked, args.tools)
    home = stage_home(args, work, "stale", cooked)
    bsp = os.path.join(home, "baseq3", "maps", MAP + ".bsp")
    with open(bsp, "r+b") as f:  # change the BSP after bspc ran, in bytes the engine doesn't use
        data = f.read()
        at = data.index(cook_map.FIXED_TIME)
        f.seek(at)
        f.write(b"X")
    text, _ = run_engine(server_cmd(args, engine, home, ["sarge"]), os.path.join(home, "console.log"),
                         min(args.timeout, 30), stop=lambda line: "out of date" in line)
    ok = "is out of date" in text and "AAS initialized." not in text
    results.append({"case": "stale", "pass": ok,
                    "detail": "botlib refused the AAS as out of date" if ok else "the stale AAS was accepted",
                    "log": os.path.join(home, "console.log")})


GROUPS = {"cook": test_cook, "load": test_load, "bots": test_bots, "stale": test_stale}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tools", default=cook_map.DEFAULT_TOOLS, help="the --prefix given to build_maptools.py")
    ap.add_argument("--only", choices=sorted(GROUPS), help="run one group")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"),
                    help="retail data, for the game code, bots and items (load, bots, stale)")
    ap.add_argument("--renderers", default="opengl,vulkan", help="comma-separated, for load")
    ap.add_argument("--bots", default="sarge,doom,xaero", help="comma-separated bot names, skill 3")
    ap.add_argument("--speed-interval", type=int, default=20, help="seconds per bot_speedstats report")
    ap.add_argument("--speed-reports", type=int, default=3, help="reports to wait for, at least")
    ap.add_argument("--min-speed", type=int, default=150, help="lowest average bot speed per report, ups")
    ap.add_argument("--max-stopped", type=int, default=25, help="most time below 50 ups per report, %%")
    ap.add_argument("--timeout", type=int, default=240, help="real seconds allowed per engine run")
    ap.add_argument("--update-golden", action="store_true", help="record this build's cook hashes")
    ap.add_argument("--json", help="write the results here")
    ap.add_argument("--keep", action="store_true", help="keep the work folder")
    args = ap.parse_args()

    try:
        cook_map.tool_paths(args.tools)
    except (FileNotFoundError, cook_map.CookError) as e:
        print(e, file=sys.stderr)
        return 2
    args.basepath = os.path.abspath(os.path.expanduser(args.basepath))
    if args.only != "cook" and not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath, or --only cook.", file=sys.stderr)
        return 2

    work = tempfile.mkdtemp(prefix="q3assets-")
    results = []
    start = time.time()
    try:
        for name in [args.only] if args.only else sorted(GROUPS):
            try:
                GROUPS[name](args, os.path.join(work, name), results)
            except (cook_map.CookError, OSError, ValueError) as e:
                results.append({"case": name, "pass": False, "detail": str(e)})
    finally:
        if args.keep:
            print(f"work folder: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)

    for r in results:
        print(f"{'pass' if r['pass'] else 'FAIL'} {r['case']}: {r['detail']}")
    failed = [r for r in results if not r["pass"]]
    print(f"{'FAILED' if failed else 'all passed'} ({len(results)} checks, {time.time() - start:.0f} s)")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump({"build": build_key(), "results": results}, f, indent=2)
            f.write("\n")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
