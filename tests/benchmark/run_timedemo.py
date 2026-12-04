#!/usr/bin/env python3
"""
Timedemo benchmark: plays a demo as a timedemo with each renderer several
times, takes the median frame rate and compares it with a stored baseline,
failing when it drops by more than a threshold.

    python3 tests/benchmark/run_timedemo.py --save-baseline   # record the baseline (e.g. on origin/main)
    python3 tests/benchmark/run_timedemo.py                   # compare against it
    python3 tests/benchmark/run_timedemo.py --renderers vulkan --runs 9 --threshold 2

A timedemo renders every demo frame once, as fast as possible, and the engine
prints "1260 frames, 0.51 seconds: 2466.8 fps". The default demo, four, lasts
well under a second and the engine times it in whole milliseconds, so a single
playback is noisy. Each run is therefore one engine process that plays the
demo 1 + --loops times back to back (through nextdemo); the first playback
warms up and is dropped, and the run's frame rate is total frames over total
time of the rest. The median of --runs runs (default 5) is what's compared.
Use more --loops or a longer demo (--demo) to catch smaller regressions, and
benchmark on a quiet machine (no builds or browsers running, on mains power).

Baselines are NOT in the repository: frame rates only mean something on the
machine that measured them. They are stored in
~/.cache/quake3e-tests/benchmarks/<host>.json (or --baseline-dir), keyed by
renderer, demo, resolution and GPU (from the engine log), so one file holds
every configuration measured on that host. Record them with --save-baseline
from a build you trust, then compare later builds against them.

Exit status 0 when no renderer is slower than its baseline by more than
--threshold percent, 1 when one is, 2 on a setup error (no engine, no game
data, no baseline for this configuration). A JSON report goes to --json if
given. Needs only Python 3 and its standard library.
"""

import argparse
import datetime
import glob
import json
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, find_engine, vulkan_missing  # noqa: E402  (tests/common: every harness starts the engine through it)
DEFAULT_BASELINES = os.path.join(os.path.expanduser("~"), ".cache", "quake3e-tests", "benchmarks")
RENDERERS = ("opengl", "vulkan")
FPS_LINE = re.compile(r"^(\d+) frames, ([\d.]+) seconds: ([\d.]+) fps", re.M)


def available_renderers(engine):
    d = os.path.dirname(engine)
    return [r for r in RENDERERS if glob.glob(os.path.join(d, f"quake3e_{r}_*"))]


def gpu_string(log_text):
    m = re.search(r"^(?:GL|VK)_RENDERER: (.*)$", log_text, re.M)
    gpu = m.group(1).strip() if m else "unknown"
    m = re.search(r"^(?:GL|VK)_VERSION: (.*)$", log_text, re.M)
    return gpu + (f" / {m.group(1).strip()}" if m else "")


def run_timedemo(args, renderer, home):
    """One engine process playing the demo 1 + loops times. Returns (fps or None, frames, gpu, log path)."""
    base = os.path.join(home, "baseq3")
    os.makedirs(base, exist_ok=True)
    plays = 1 + args.loops
    with open(os.path.join(base, "bench.cfg"), "w") as f:
        for i in range(1, plays + 1):
            after = f"vstr bench{i + 1}" if i < plays else "quit"
            f.write(f'set bench{i} "set nextdemo {after}; demo {args.demo}"\n')
    cmd = engine_command(args.engine, args.basepath, home) + [
           "+safe",  # skip q3config.cfg/autoexec.cfg, also the ones in the game data folder
           "+set", "cl_renderer", renderer,
           "+set", "r_mode", "-1", "+set", "r_customwidth", str(args.width), "+set", "r_customheight", str(args.height),
           "+set", "r_fullscreen", "0", "+set", "r_swapInterval", "0", "+set", "in_nograb", "1",
           "+set", "com_skipIdLogo", "1",
           "+set", "timedemo", "1", "+exec", "bench.cfg", "+vstr", "bench1"]
    env = engine_env(SDL_AUDIODRIVER="dummy")
    if args.video_driver:
        env["SDL_VIDEODRIVER"] = args.video_driver
    log_path = os.path.join(home, "console.log")
    with open(log_path, "w") as log:
        try:
            subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                           env=env, cwd=home, timeout=args.timeout)
        except subprocess.TimeoutExpired:
            pass
    with open(log_path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    plays_done = [(int(m.group(1)), float(m.group(3))) for m in FPS_LINE.finditer(text)]
    # no Vulkan library: no result for this renderer, whether the engine
    # stopped or went on with another (main skips it, #311)
    if len(plays_done) < plays or vulkan_missing(text):
        return None, 0, gpu_string(text), log_path
    measured = plays_done[1:]  # the first playback is the warm-up
    frames = sum(n for n, _ in measured)
    seconds = sum(n / fps for n, fps in measured)
    return frames / seconds, measured[0][0], gpu_string(text), log_path


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", help="client binary (default: find_engine in tests/common/engine_launch.py)")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"),
                    help="game data folder containing baseq3/ (env Q3_BASEPATH)")
    ap.add_argument("--renderers", help="comma-separated, from opengl, vulkan "
                                        "(default: every renderer library next to the engine)")
    ap.add_argument("--demo", default="four", help="demo name in baseq3/demos (default four, 1260 frames)")
    ap.add_argument("--runs", type=int, default=5, help="measured runs per renderer; the median counts")
    ap.add_argument("--loops", type=int, default=5, help="measured playbacks per run, after one warm-up playback")
    ap.add_argument("--warmup", type=int, default=0, help="whole runs per renderer to discard first")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--threshold", type=float, default=3.0, help="allowed slowdown of the median, in percent")
    ap.add_argument("--baseline-dir", default=DEFAULT_BASELINES, help=f"baseline folder (default {DEFAULT_BASELINES})")
    ap.add_argument("--save-baseline", action="store_true", help="store this run's medians as the baseline")
    ap.add_argument("--video-driver", default="offscreen" if platform.system() == "Linux" else None,
                    help="SDL_VIDEODRIVER (default offscreen on Linux, a normal window elsewhere)")
    ap.add_argument("--timeout", type=float, default=300, help="seconds per run")
    ap.add_argument("--keep", action="store_true", help="keep the run folder (logs)")
    ap.add_argument("--json", help="write a JSON report here")
    args = ap.parse_args()

    args.engine = args.engine or find_engine()
    if not args.engine or not os.path.isfile(args.engine):
        print("No client binary; build with 'make release' or pass --engine.", file=sys.stderr)
        return 2
    args.engine = os.path.abspath(args.engine)
    args.basepath = os.path.abspath(os.path.expanduser(args.basepath))
    if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath.", file=sys.stderr)
        return 2
    if args.runs < 1 or args.loops < 1 or args.warmup < 0:
        print("--runs and --loops must be at least 1 and --warmup at least 0.", file=sys.stderr)
        return 2
    have = available_renderers(args.engine)
    renderers = args.renderers.split(",") if args.renderers else list(have)
    missing = [r for r in renderers if r not in have]
    if missing or not renderers:
        print(f"Renderer library not found next to the engine: {', '.join(missing) or 'none'}", file=sys.stderr)
        return 2

    host = platform.node() or "unknown-host"
    baseline_path = os.path.join(os.path.abspath(os.path.expanduser(args.baseline_dir)), f"{host}.json")
    baselines = {}
    if os.path.isfile(baseline_path):
        with open(baseline_path) as f:
            baselines = json.load(f)

    workdir = tempfile.mkdtemp(prefix="q3bench-")
    if "+" in workdir:
        print(f"The temporary folder {workdir} contains '+', which the engine's command line can't take.",
              file=sys.stderr)
        return 2
    print(f"{os.path.relpath(args.engine, REPO)}: timedemo {args.demo} at {args.width}x{args.height}, "
          f"{args.runs} runs of {args.loops} playbacks per renderer, threshold {args.threshold:g}%, host {host}")

    ok, setup_error, skipped = True, False, []
    report = {"engine": args.engine, "demo": args.demo, "width": args.width, "height": args.height,
              "runs": args.runs, "loops": args.loops, "threshold": args.threshold, "host": host, "baseline_file": baseline_path,
              "renderers": {}, "result": None}
    for r in renderers:
        fps, gpu, frames, start = [], "unknown", 0, time.time()
        failed_log = None
        for n in range(args.warmup + args.runs):
            label = f"{r}-warmup{n + 1}" if n < args.warmup else f"{r}{n - args.warmup + 1}"
            value, frames, gpu, log_path = run_timedemo(args, r, os.path.join(workdir, label))
            if value is None:
                failed_log = log_path
                break
            if n >= args.warmup:
                fps.append(value)
        rep = report["renderers"][r] = {"gpu": gpu, "fps": fps}
        if failed_log:
            with open(failed_log, encoding="utf-8", errors="replace") as f:
                note = vulkan_missing(f.read())
            if note:        # the engine found no Vulkan library: macOS without MoltenVK (#311)
                print(f"SKIP: {r}: {note}")
                rep.update(result="skip", note=note)
                skipped.append(r)
                continue
            print(f"FAIL: {r}: no timedemo result (see {failed_log})")
            rep["result"] = "fail"
            ok = False
            continue
        med = statistics.median(fps)
        spread = (max(fps) - min(fps)) / med * 100
        fps = [round(v, 1) for v in fps]
        rep["fps"] = fps
        rep.update(median=round(med, 1), min=min(fps), max=max(fps), spread_percent=round(spread, 2), frames=frames)
        print(f"{r}: median {med:.1f} fps over {len(fps)} runs, range {min(fps):.1f}-{max(fps):.1f} "
              f"({spread:.1f}% spread), {frames} frames, {time.time() - start:.1f} s ({gpu})")
        if spread > args.threshold:
            print(f"  note: the spread between runs is above the {args.threshold:g}% threshold; "
                  f"use more --runs or --loops, a longer --demo or a quieter machine")

        key = f"{r}|{args.demo}|{args.width}x{args.height}|{gpu}"
        rep["key"] = key
        if args.save_baseline:
            baselines[key] = {"median": round(med, 1), "fps": fps, "frames": frames,
                              "recorded": datetime.datetime.now().isoformat(timespec="seconds"),
                              "commit": subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
                                                       capture_output=True, text=True).stdout.strip()}
            rep["result"] = "saved"
            continue
        base = baselines.get(key)
        if not base:
            print(f"No baseline for {key} in {baseline_path}; record one with --save-baseline.", file=sys.stderr)
            rep["result"] = "no baseline"
            setup_error = True
            continue
        change = (med - base["median"]) / base["median"] * 100
        rep.update(baseline=base["median"], baseline_commit=base.get("commit"), change_percent=round(change, 2))
        if change < -args.threshold:
            ok = False
            rep["result"] = "fail"
            print(f"FAIL: {r}: {med:.1f} fps is {-change:.1f}% slower than the baseline {base['median']:.1f} fps "
                  f"(commit {base.get('commit', '?')}, threshold {args.threshold:g}%)")
        else:
            rep["result"] = "pass"
            print(f"PASS: {r}: {med:.1f} fps vs baseline {base['median']:.1f} fps ({change:+.1f}%, "
                  f"threshold -{args.threshold:g}%)")

    if args.save_baseline and ok:
        os.makedirs(os.path.dirname(baseline_path), exist_ok=True)
        with open(baseline_path, "w") as f:
            json.dump(baselines, f, indent=1, sort_keys=True)
        print(f"Baseline saved to {baseline_path}")
    report["result"] = "fail" if not ok else "error" if setup_error else "skip" if len(skipped) == len(renderers) else "pass"
    if args.json:
        with open(args.json, "w") as f:
            json.dump(report, f, indent=1)
    if args.keep or not ok:
        print(f"Run folder: {workdir}")
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    if not ok:
        print("FAIL")
        return 1
    if setup_error:
        return 2
    print("SKIP" if len(skipped) == len(renderers) else "PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
