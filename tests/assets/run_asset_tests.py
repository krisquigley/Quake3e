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
         tests/assets/golden.json (key: <os>-<arch>, e.g. linux-x86_64; with
         --bspc engine, the entry kqcook1+engine-bspc).
  load   (#141) the client loads the cooked map with each renderer, headless
         where SDL's offscreen video driver works, else in a window (the SDL
         bundled for macOS has none; #304), with no sound, checks that the renderer
         asked for is the one that started and that sound is off, and takes a
         screenshot after entering the game, which must show a lit world,
         not a blank or black frame. The client must exit with status 0.
  bots   (#141) each bot plays alone on its own dedicated server (the
         servers run in parallel) at normal speed (real time; never
         timescale, no com_deterministic): the AAS loads, the bot picks
         up the yellow armour on the ledge reached by the stairs and the red
         armour on the ledge reached by the jump pad (armour is never dropped, so a pickup means the bot went
         there), and bot_speedstats shows it moving.
  stale  (#141) the same server with a BSP changed after bspc ran: botlib
         must refuse the AAS as out of date.

--bspc engine (#143) runs every group on an AAS from the engine repo's bspc
(make bspc) instead of the pinned upstream one.

load, bots and stale need the engine (make release) and the retail data
(--basepath, default ~/Downloads/q3a) for the game code, bots and items;
nothing from it is copied into the repo. They take about two minutes.
Without the retail data or the engine build, run --only cook.

Exit status 0 pass, 1 fail, 2 setup missing (tools not built: run
tools/assets/build_maptools.py; or no engine build or retail data for the
groups that need them).
"""

import argparse
import concurrent.futures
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


def golden_name(args):
    """The goldens' entry: the map, and for the engine's bspc (#143) a separate one."""
    return MAP if args.bspc == "upstream" else f"{MAP}+{args.bspc}-bspc"


def test_cook(args, work, results):
    """Two cooks are byte-identical and match the goldens."""
    first = cook_map.cook(CONTENT, MAP, os.path.join(work, "a"), args.tools, args.bspc)
    second = cook_map.cook(CONTENT, MAP, os.path.join(work, "b", "deeper", "still"), args.tools, args.bspc)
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
        golden.setdefault(key, {})[golden_name(args)] = {"tools": first["tools"], "compilers": first["compilers"],
                                           "files": first["files"]}
        with open(GOLDEN, "w", encoding="utf-8") as f:
            json.dump(golden, f, indent=2, sort_keys=True)
            f.write("\n")
        results.append({"case": "cook/golden", "pass": True, "detail": f"recorded {key}"})
        return
    want = golden.get(key, {}).get(golden_name(args))
    if want is None:
        results.append({"case": "cook/golden", "pass": False,
                        "detail": f"no golden {golden_name(args)} for {key}; record it with --update-golden"})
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


def cooked_map(args, work):
    """Cooks kqcook1 once per run, for the groups that play it."""
    if not getattr(args, "cooked", None):
        cooked = os.path.join(os.path.dirname(work), "cooked")
        cook_map.cook(CONTENT, MAP, cooked, args.tools, args.bspc)
        args.cooked = cooked
    return args.cooked


# as in tests/common/engine_launch.py, which this folder mirrors rather than
# imports: the Makefile's name for this host's build, and the engine a test
# runs, from that build first
NOT_ENGINE = (".so", ".dll", ".dylib", ".pdb", ".lib", ".exp", ".ilk", ".map")


def host_build_name():
    """The Makefile's PLATFORM-ARCH for this host, e.g. linux-x86_64 or darwin-aarch64."""
    machine = platform.machine().lower()
    arch = {"amd64": "x86_64", "x64": "x86_64", "arm64": "aarch64", "i386": "x86", "i686": "x86"}.get(
        machine, "arm" if machine.startswith("arm") else machine)
    if sys.platform == "darwin":
        plat = "darwin"
    elif sys.platform in ("win32", "cygwin", "msys"):
        plat = "mingw64"
    else:
        plat = sys.platform.rstrip("0123456789")
    return f"{plat}-{arch}"


def find_engine(dedicated=False, root=None, configs=("release", "debug")):
    """The client, or with dedicated the dedicated server, in root (default
    this repo's build/), or None. Each config's folders in turn, this host's
    own first, then the others in name order; in each, the first file named
    quake3e* (quake3e.ded*) that runs."""
    root = root or os.path.join(REPO, "build")
    host = host_build_name()
    for config in configs:
        own = os.path.join(root, f"{config}-{host}")
        folders = [own] + [d for d in sorted(glob.glob(os.path.join(root, f"{config}-*"))) if d != own]
        for d in folders:
            for p in sorted(glob.glob(os.path.join(d, "quake3e*"))):
                name = os.path.basename(p)
                if not os.path.isfile(p) or name.endswith(NOT_ENGINE) or name.startswith("quake3e.ded") != dedicated:
                    continue
                if name.endswith(".exe") if sys.platform == "win32" else os.access(p, os.X_OK):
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


def engine_cmd(args, engine, home, renderer="opengl"):
    # in_mouse 0: the engine never takes the mouse (#270); com_maxfpsUnfocused 0: com_maxfps
    # applies though the window has no focus, so the "wait" frames take the time they're sized for;
    # cl_renderer opengl unless the caller names another, not the engine's default, vulkan (#317);
    # all as in tests/common/engine_launch.py
    return [engine, "+set", "fs_basepath", args.basepath, "+set", "fs_homepath", home,
            "+set", "sv_pure", "0", "+set", "net_enabled", "0", "+set", "s_initsound", "0", "+set", "in_mouse", "0",
            "+set", "com_maxfpsUnfocused", "0", "+set", "cl_renderer", renderer]


# the engine's output once SDL has started the offscreen video driver, and
# when that driver is missing (the SDL bundled for macOS has none) or can't
# make an OpenGL context; as in tests/common/engine_launch.py
OFFSCREEN_STARTED = 'SDL using driver "offscreen"'
OFFSCREEN_FAILED = ("offscreen not available", "could not load OpenGL subsystem")
WINDOW_PLATFORMS = ("win32", "darwin")     # where a probe that shows neither still means a window
_video_drivers = {}     # (engine, basepath): the headless client's driver, once per run


def headless_video_driver(args, engine, home):
    """SDL_VIDEODRIVER for a client that needs no display: "offscreen" where
    it works, else None (SDL's default driver, a window). Found by starting
    the client once with offscreen and +quit, in home; the answer is kept for
    the rest of the run (#304). The probe starts the default renderer
    (OpenGL), so a vulkan case gets OpenGL's answer."""
    key = (os.path.realpath(engine), os.path.realpath(os.path.expanduser(args.basepath)))
    if key not in _video_drivers:
        os.makedirs(home, exist_ok=True)
        text, _, _ = run_engine(engine_cmd(args, engine, home) + ["+quit"], os.path.join(home, "console.log"), 60,
                                env=dict(os.environ, SDL_VIDEODRIVER="offscreen", SDL_AUDIODRIVER="dummy"))
        if any(s in text for s in OFFSCREEN_FAILED):
            print("note: SDL has no working offscreen video driver here; "
                  "headless clients use its default driver, so each opens a window", flush=True)
            driver = None
        elif OFFSCREEN_STARTED in text:
            driver = "offscreen"
        else:
            # no SDL video (the native win32 client), or the probe ended before the renderer started
            driver = None if sys.platform in WINDOW_PLATFORMS else "offscreen"
            print(f"note: starting {engine} with +quit didn't show whether SDL's offscreen video driver works; "
                  f"headless clients use {driver or 'a window'}", flush=True)
        _video_drivers[key] = driver
    return _video_drivers[key]


def headless_client(args, engine, home, **variables):
    """(environment, settings) for a client that needs no display: os.environ
    and variables, with SDL_VIDEODRIVER=offscreen where that works; where it
    doesn't, the client opens a window, and the settings keep it out of
    fullscreen (the engine's default). Add the settings after the case's own."""
    driver = headless_video_driver(args, engine, home)
    env = dict(os.environ, **variables)
    if driver:
        env["SDL_VIDEODRIVER"] = driver
        return env, []
    return env, ["+set", "r_fullscreen", "0"]


def run_engine(cmd, log_path, timeout, env=None, stop=None, deadline=None):
    """Runs the engine, logging its output; stops it once stop(line) is true or after timeout seconds.

    deadline: a threading.Timer that stop() may start; the run ends when it fires.
    Returns (log text, timed out, exit status)."""
    env = dict(os.environ if env is None else env)
    if sys.platform == "darwin":
        # the window opens without coming to the front or taking the keyboard (#270),
        # as in tests/common/engine_launch.py
        env.setdefault("SDL_MAC_BACKGROUND_APP", "1")
    lines = []
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env=env, text=True, errors="replace")
    timed_out = threading.Event()

    def expire():
        timed_out.set()
        proc.kill()

    timer = threading.Timer(timeout, expire)
    timer.start()
    if deadline is not None:
        inner = deadline.function
        deadline.function = lambda *a, **k: (inner(*a, **k), proc.terminate())
    try:
        for line in proc.stdout:
            lines.append(line)
            if stop and stop(line):
                break
    finally:
        timer.cancel()
        if deadline is not None:
            deadline.cancel()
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
    return text, timed_out.is_set(), proc.returncode


# engine and VM failures (as tests/compat looks for), case-insensitive
ENGINE_ERRORS = re.compile(r"VM error|Bad (game|cgame|ui) system trap|\bERROR:|Sys_Error|Signal caught \((?!15\))|"
                           r"Exception|recursive error|VM_Create on .* failed|Couldn't load .*\.qvm|bad pointer|"
                           r"Loss of control in VM|out of date", re.IGNORECASE)
# botlib's own errors, printed by sv_bot.c with a red colour code
BOTLIB_ERRORS = re.compile(r"\^1(Error|Fatal|Exit): ")


def engine_errors(text):
    return [l.strip() for l in text.splitlines() if ENGINE_ERRORS.search(l) or BOTLIB_ERRORS.search(l)][:5]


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


RENDERER_LINES = {"opengl": "GL_RENDERER:", "vulkan": "VK_RENDERER:"}
# the line the engine prints when it loads OpenGL because Vulkan can't start
# here (#317), and the note a vulkan case is skipped with then (#311); as in
# tests/common/engine_launch.py
VULKAN_FALLBACK = "Vulkan can't start here: using the OpenGL renderer"
VULKAN_FALLBACK_NOTE = "Vulkan can't start here, so the engine used OpenGL: its log says why (tests/README.md)"


def vulkan_skip(case, text, log):
    """A skipped result for a case whose engine loaded OpenGL because Vulkan
    can't start here (VULKAN_FALLBACK), else None."""
    if VULKAN_FALLBACK not in text:
        return None
    return {"case": case, "pass": True, "skip": True, "detail": VULKAN_FALLBACK_NOTE, "log": log}


def report(args, results, start):
    """Prints each result and the summary, writes --json, and returns the
    exit status: 1 if a case failed. A skipped case (vulkan_skip) doesn't fail."""
    for r in results:
        print(f"{'skip' if r.get('skip') else 'pass' if r['pass'] else 'FAIL'} {r['case']}: {r['detail']}")
    failed = [r for r in results if not r["pass"]]
    skipped = sum(1 for r in results if r.get("skip"))
    print(f"{'FAILED' if failed else 'all passed'} ({len(results)} checks"
          + (f", {skipped} skipped" if skipped else "") + f", {time.time() - start:.0f} s)")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump({"build": build_key(), "results": results}, f, indent=2)
            f.write("\n")
    return 1 if failed else 0


def test_load(args, work, results):
    """The client loads the cooked map with each renderer and draws a lit world."""
    engine = find_engine(dedicated=False)
    if not engine:
        results.append({"case": "load", "pass": False, "detail": "no client build; run make release"})
        return
    cooked = cooked_map(args, work)
    for renderer in args.renderers.split(","):
        case = f"load/{renderer}"
        if renderer not in RENDERER_LINES:
            results.append({"case": case, "pass": False, "detail": f"unknown renderer; one of {sorted(RENDERER_LINES)}"})
            continue
        home = stage_home(args, work, renderer, cooked)
        with open(os.path.join(home, "baseq3", "kqshot.cfg"), "w", encoding="utf-8") as f:
            f.write("wait 100\nwait 100\nwait 100\nscreenshot kqcook1\nwait 10\nquit\n")
        cmd = engine_cmd(args, engine, home, renderer) + [
            "+set", "r_mode", "-1", "+set", "r_customwidth", "640",
            "+set", "r_customheight", "480", "+set", "com_maxfps", "125",
            "+map", MAP, "+exec", "kqshot.cfg"]
        env, video = headless_client(args, engine, os.path.join(work, "video-probe"))
        text, timed_out, status = run_engine(cmd + video, os.path.join(home, "console.log"), args.timeout, env=env,
                                             stop=lambda line: "ERROR:" in line)
        skip = vulkan_skip(case, text, os.path.join(home, "console.log"))
        if skip:
            results.append(skip)
            continue
        problems = engine_errors(text)
        if timed_out:
            problems.append(f"timed out after {args.timeout} s")
        elif status != 0:
            problems.append(f"exit status {status}")
        if RENDERER_LINES[renderer] not in text:  # a renderer that fails to load falls back to opengl silently
            problems.append(f"the {renderer} renderer didn't start (no '{RENDERER_LINES[renderer]}')")
        if "Sound disabled." not in text:
            problems.append("sound wasn't disabled")
        entered, wrote = text.find("entered the game"), text.find(f"Wrote screenshots/{MAP}.tga")
        if wrote < 0 or entered < 0 or wrote < entered:
            problems.append("the screenshot wasn't taken after entering the game")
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
# the stairs ledge, the jump-pad ledge: armour, because a dying player never drops it, so picking it up
# means the bot went there (a weapon could be picked up where its carrier died)
GOAL_ITEMS = ("item_armor_combat", "item_armor_body")


def server_cmd(args, engine, home, bots):
    cmd = engine_cmd(args, engine, home) + [
        "+set", "dedicated", "1", "+set", "timelimit", "0", "+set", "fraglimit", "0",
        "+set", "bot_speedstats", str(args.speed_interval), "+map", MAP]
    for bot in bots:
        cmd += ["+addbot", bot, "3"]
    return cmd


def bot_alone(args, engine, work, cooked, bot):
    """One bot alone on the cooked map, in real time; returns a result row."""
    home = stage_home(args, work, f"server-{bot}", cooked)
    state = {"speeds": [], "items": set(), "began": False}

    def stop(line):
        m = SPEED_RE.search(line)
        if m:
            state["speeds"].append(tuple(int(x) for x in m.groups()))
        if line.startswith("ClientBegin: "):
            state["began"] = True
        m = ITEM_RE.match(line)
        if m:
            state["items"].add(m.group(2))
        return set(GOAL_ITEMS) <= state["items"] and len(state["speeds"]) >= args.speed_reports

    start = time.time()
    text, timed_out, _ = run_engine(server_cmd(args, engine, home, [bot]), os.path.join(home, "console.log"),
                                    args.timeout, stop=stop)
    elapsed = time.time() - start
    problems = engine_errors(text)
    if f"loaded maps/{MAP}.aas" not in text or "AAS initialized." not in text:
        problems.append("the AAS didn't load")
    if not state["began"]:
        problems.append("the bot never entered the game")
    missing = [i for i in GOAL_ITEMS if i not in state["items"]]
    if missing:
        problems.append(f"never picked up {', '.join(missing)} in {elapsed:.0f} s")
    if len(state["speeds"]) < args.speed_reports:
        problems.append(f"{len(state['speeds'])} of {args.speed_reports} bot_speedstats reports")
    for avg, _, stopped in state["speeds"]:
        if avg < args.min_speed or stopped > args.max_stopped:
            problems.append(f"too slow: average {avg} ups, below 50 ups {stopped}% of the time "
                            f"(need {args.min_speed} ups and at most {args.max_stopped}%)")
    detail = ("reached both ledges; " + ", ".join(f"{a} ups ({st}% stopped)" for a, _, st in state["speeds"])
              + f"; {elapsed:.0f} s")
    return {"case": f"bots/{bot}", "pass": not problems, "detail": "; ".join(problems) or detail,
            "log": os.path.join(home, "console.log")}


def test_bots(args, work, results):
    """Bots navigate the cooked map at normal speed: each bot alone on its own server, the servers in parallel.

    Alone, so that no bot is kept off an item by another one holding it, and items are only picked up
    where the map puts them."""
    engine = find_engine(dedicated=True)
    if not engine:
        results.append({"case": "bots", "pass": False, "detail": "no dedicated server build; run make release"})
        return
    cooked = cooked_map(args, work)
    from compare_retail_aas import aas_info  # here: that module imports this one
    travel = aas_info(os.path.join(cooked, "maps", MAP + ".aas"))["travel"]
    ok = travel.get("jumppad", 0) >= 1 and travel.get("walk", 0) >= 1
    results.append({"case": "bots/aas", "pass": ok, "detail": ", ".join(f"{k} {v}" for k, v in travel.items())
                    + ("" if ok else "; no jump-pad or walk reachability")})
    bots = list(dict.fromkeys(b for b in args.bots.split(",") if b))
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(bots)) as pool:
        jobs = {b: pool.submit(bot_alone, args, engine, work, cooked, b) for b in bots}
        for b, job in jobs.items():
            try:
                results.append(job.result())
            except (OSError, ValueError, cook_map.CookError) as e:
                results.append({"case": f"bots/{b}", "pass": False, "detail": str(e)})


def test_stale(args, work, results):
    """botlib refuses an AAS cooked from a different BSP."""
    engine = find_engine(dedicated=True)
    if not engine:
        results.append({"case": "stale", "pass": False, "detail": "no dedicated server build; run make release"})
        return
    cooked = cooked_map(args, work)
    home = stage_home(args, work, "stale", cooked)
    bsp = os.path.join(home, "baseq3", "maps", MAP + ".bsp")
    with open(bsp, "r+b") as f:  # change the BSP after bspc ran, in bytes the engine doesn't use
        data = f.read()
        at = data.index(cook_map.FIXED_TIME)
        f.seek(at)
        f.write(b"X")
    def stop(line):  # run on for 5 s after the refusal, to see whether the AAS loads anyway
        if "out of date" in line and not stopper.is_alive() and not stopper.finished.is_set():
            stopper.start()
        return "AAS initialized." in line or stopper.finished.is_set()

    # the server goes quiet after the refusal, so the 5 s are timed, not counted in lines
    stopper = threading.Timer(5, lambda: None)
    text, _, _ = run_engine(server_cmd(args, engine, home, ["sarge"]), os.path.join(home, "console.log"),
                            min(args.timeout, 60), stop=stop, deadline=stopper)
    ok = "is out of date" in text and "AAS initialized." not in text and f"loaded maps/{MAP}.aas" not in text
    results.append({"case": "stale", "pass": ok,
                    "detail": "botlib refused the AAS as out of date" if ok else "the stale AAS was accepted",
                    "log": os.path.join(home, "console.log")})


GROUPS = {"cook": test_cook, "load": test_load, "bots": test_bots, "stale": test_stale}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tools", default=cook_map.DEFAULT_TOOLS, help="the --prefix given to build_maptools.py")
    ap.add_argument("--bspc", choices=cook_map.BSPC_CHOICES, default="upstream",
                    help="cook the AAS with the pinned upstream bspc or the engine repo's (make bspc, #143)")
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
        if args.bspc == "engine":
            cook_map.engine_bspc()
    except (FileNotFoundError, cook_map.CookError) as e:
        print(e, file=sys.stderr)
        return 2
    args.basepath = os.path.abspath(os.path.expanduser(args.basepath))
    if args.only != "cook":
        if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
            print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath, or --only cook.", file=sys.stderr)
            return 2
        need = {"load": [False], "bots": [True], "stale": [True]}
        for group in [args.only] if args.only else sorted(need):
            for dedicated in need[group]:
                if not find_engine(dedicated):
                    print(f"No {'dedicated server' if dedicated else 'client'} build for {group}; run make release.",
                          file=sys.stderr)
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

    return report(args, results, start)


if __name__ == "__main__":
    sys.exit(main())
