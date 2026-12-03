#!/usr/bin/env python3
"""
Screenshot tests: plays a demo headless with each renderer, takes screenshots
at fixed demo frames and compares them with golden images.

    python3 tests/renderer/run_screenshot_tests.py --update-golden    # record goldens (first run)
    python3 tests/renderer/run_screenshot_tests.py                    # compare against them
    python3 tests/renderer/run_screenshot_tests.py --renderers vulkan --frames 30,500 --repeat

How frames are pinned: the demo runs as a timedemo, so every demo frame is
rendered exactly once and advances the game clock by a fixed 50 ms whatever
the machine's speed. The cvar activeAction runs a cfg on the first frame of
play; the cfg is a chain of "wait N; screenshot fNNNN" commands, and since
"wait" counts host frames and every host frame renders one demo frame, each
screenshot lands on an exact demo frame (frame 1 is the first one rendered).
Console notify lines (con_notifytime 0) and the lagometer (cg_lagometer 0) are
hidden because they follow the real clock, which isn't deterministic in a
timedemo.

Golden images are NOT in the repository: they are rendered from retail game
data, which can't be committed. They live in
~/.cache/quake3e-tests/golden/<renderer>/<demo>-<width>x<height>/ (or
--golden-dir), with a meta.json naming the GPU and driver they came from.
They are specific to the machine: GPUs and drivers rasterise slightly
differently, so record them on the machine that runs the tests, with
--update-golden, from a build you trust (e.g. origin/main before your change).

Images are compared per pixel: a pixel differs when any channel is off by more
than --tolerance, and a frame fails when more than --max-pixels pixels differ.
On failure the actual image and a diff image (differing pixels in red over the
dimmed golden) are written as PNG to the run folder, which is kept.

Exit status 0 when every frame matches, 1 when one doesn't, 2 on a setup
error (no engine, no game data, no golden images). A JSON report goes to
--json if given. Needs only Python 3 and its standard library.
"""

import argparse
import datetime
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
import time
import zlib

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command  # noqa: E402  (tests/common: every harness starts the engine through it)
DEFAULT_GOLDEN = os.path.join(os.path.expanduser("~"), ".cache", "quake3e-tests", "golden")
RENDERERS = ("opengl", "vulkan")


# ---------------------------------------------------------------------------
# engine

def find_client():
    """The client binary in build/release-* (then debug-*), not the dedicated server."""
    for d in sorted(glob.glob(os.path.join(REPO, "build", "release-*"))) + \
            sorted(glob.glob(os.path.join(REPO, "build", "debug-*"))):
        for p in sorted(glob.glob(os.path.join(d, "quake3e*"))):
            name = os.path.basename(p)
            if ".ded" in name or "_" in name or not os.path.isfile(p):
                continue  # dedicated server, renderer libraries
            if os.access(p, os.X_OK) or name.endswith(".exe"):
                return p
    return None


def available_renderers(engine):
    d = os.path.dirname(engine)
    return [r for r in RENDERERS if glob.glob(os.path.join(d, f"quake3e_{r}_*"))]


def gpu_string(log_text):
    m = re.search(r"^(?:GL|VK)_RENDERER: (.*)$", log_text, re.M)
    gpu = m.group(1).strip() if m else "unknown"
    m = re.search(r"^(?:GL|VK)_VERSION: (.*)$", log_text, re.M)
    return gpu + (f" / {m.group(1).strip()}" if m else "")


def engine_env(args):
    env = dict(os.environ, SDL_AUDIODRIVER="dummy")
    if args.video_driver:
        env["SDL_VIDEODRIVER"] = args.video_driver
    return env


def run_demo(args, renderer, home, frames):
    """Plays the demo as a timedemo with screenshots at the given frames. Returns (seconds, exit code, log)."""
    base = os.path.join(home, "baseq3")
    os.makedirs(base, exist_ok=True)
    # The first screenshot command runs on frame 2 (activeAction is queued on
    # frame 1); each "wait N" moves it N frames on.
    lines, at = [], 2
    for f in frames:
        if f > at:
            lines.append(f"wait {f - at}")
        lines.append(f"screenshot f{f:04d}")
        at = f
    with open(os.path.join(base, "shots.cfg"), "w") as fp:
        fp.write("\n".join(lines) + "\n")
    with open(os.path.join(base, "start.cfg"), "w") as fp:
        fp.write('set activeAction "exec shots.cfg"\n')
    cmd = engine_command(args.engine, args.basepath, home) + [
           "+safe",  # skip q3config.cfg/autoexec.cfg, also the ones in the game data folder
           "+set", "cl_renderer", renderer,
           "+set", "r_mode", "-1", "+set", "r_customwidth", str(args.width), "+set", "r_customheight", str(args.height),
           "+set", "r_fullscreen", "0", "+set", "r_swapInterval", "0", "+set", "in_nograb", "1",
           "+set", "com_skipIdLogo", "1", "+set", "con_notifytime", "0",
           "+set", "cg_lagometer", "0",
           "+set", "timedemo", "1", "+set", "nextdemo", "quit",
           "+exec", "start.cfg", "+demo", args.demo]
    log_path = os.path.join(home, "console.log")
    start = time.time()
    with open(log_path, "w") as log:
        try:
            rc = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                                env=engine_env(args), cwd=home, timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            rc = "timeout"
    with open(log_path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    return time.time() - start, rc, text


# ---------------------------------------------------------------------------
# images

def read_tga(path):
    """(width, height, RGB bytes top-down) from an uncompressed or RLE TGA, 24 or 32 bit."""
    with open(path, "rb") as f:
        data = f.read()
    idlen, cmtype, itype = data[0], data[1], data[2]
    w, h, bpp, desc = struct.unpack_from("<HHBB", data, 12)
    if cmtype != 0 or itype not in (2, 10) or bpp not in (24, 32):
        raise ValueError(f"{path}: unsupported TGA (type {itype}, {bpp} bpp)")
    px = bpp // 8
    pos = 18 + idlen
    if itype == 2:
        raw = data[pos:pos + w * h * px]
    else:
        out = bytearray()
        need = w * h * px
        while len(out) < need:
            c = data[pos]
            pos += 1
            n = (c & 0x7f) + 1
            if c & 0x80:
                out += data[pos:pos + px] * n
                pos += px
            else:
                out += data[pos:pos + n * px]
                pos += n * px
        raw = bytes(out[:need])
    rgb = bytearray(w * h * 3)
    rgb[0::3] = raw[2::px]  # BGR(A) -> RGB
    rgb[1::3] = raw[1::px]
    rgb[2::3] = raw[0::px]
    if not desc & 0x20:  # origin bottom-left: flip rows
        stride = w * 3
        rgb = b"".join(bytes(rgb[y * stride:(y + 1) * stride]) for y in range(h - 1, -1, -1))
    return w, h, bytes(rgb)


def write_png(path, w, h, rgb):
    stride = w * 3
    raw = b"".join(b"\x00" + rgb[y * stride:(y + 1) * stride] for y in range(h))

    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xffffffff)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def compare(golden, actual, w, h, tolerance):
    """Differing pixel count, largest channel difference, and a diff image (or None if identical)."""
    if golden == actual:
        return 0, 0, None
    stride = w * 3
    count, worst = 0, 0
    diff = bytearray(len(golden))
    # dimmed grey copy of the golden as the background
    for i in range(0, len(golden), 3):
        g = (golden[i] + golden[i + 1] + golden[i + 2]) // 9
        diff[i] = diff[i + 1] = diff[i + 2] = g
    for y in range(h):
        a, b = y * stride, (y + 1) * stride
        if golden[a:b] == actual[a:b]:
            continue
        for i in range(a, b, 3):
            d = max(abs(golden[i] - actual[i]), abs(golden[i + 1] - actual[i + 1]), abs(golden[i + 2] - actual[i + 2]))
            if d > worst:
                worst = d
            if d > tolerance:
                count += 1
                diff[i], diff[i + 1], diff[i + 2] = 255, 0, 0
            elif d:
                diff[i], diff[i + 1], diff[i + 2] = 255, 200, 0  # within tolerance: yellow
    return count, worst, bytes(diff)


# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", help="client binary (default: build/release-*/quake3e.*)")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"),
                    help="game data folder containing baseq3/ (env Q3_BASEPATH)")
    ap.add_argument("--renderers", help="comma-separated, from opengl, vulkan "
                                        "(default: every renderer library next to the engine)")
    ap.add_argument("--demo", default="four", help="demo name in baseq3/demos (default four, 1260 frames)")
    ap.add_argument("--frames", default="30,130,330,630,930", help="comma-separated demo frames to capture (>= 2)")
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--golden-dir", default=DEFAULT_GOLDEN, help=f"golden image root (default {DEFAULT_GOLDEN})")
    ap.add_argument("--update-golden", action="store_true", help="record this run's images as the goldens")
    ap.add_argument("--tolerance", type=int, default=8, help="per-channel difference (0-255) that still counts as equal (default 8)")
    ap.add_argument("--max-pixels", type=int, default=500,
                    help="differing pixels allowed per frame (default 500, 0.05%% of 1280x720)")
    ap.add_argument("--repeat", action="store_true",
                    help="render each renderer twice and report the pixel noise between the identical runs")
    ap.add_argument("--video-driver", default="offscreen" if platform.system() == "Linux" else None,
                    help="SDL_VIDEODRIVER (default offscreen on Linux, a normal window elsewhere)")
    ap.add_argument("--timeout", type=float, default=300, help="seconds per demo run")
    ap.add_argument("--keep", action="store_true", help="keep the run folder (logs and screenshots)")
    ap.add_argument("--json", help="write a JSON report here")
    args = ap.parse_args()

    args.engine = args.engine or find_client()
    if not args.engine or not os.path.isfile(args.engine):
        print("No client binary; build with 'make release' or pass --engine.", file=sys.stderr)
        return 2
    args.engine = os.path.abspath(args.engine)
    args.basepath = os.path.abspath(os.path.expanduser(args.basepath))
    if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath.", file=sys.stderr)
        return 2
    try:
        frames = sorted({int(f) for f in args.frames.split(",") if f.strip()})
    except ValueError:
        print(f"Bad --frames: {args.frames}", file=sys.stderr)
        return 2
    if not frames or frames[0] < 2:
        print("--frames must list frames from 2 on (frame 1 renders before the screenshot script starts).",
              file=sys.stderr)
        return 2
    have = available_renderers(args.engine)
    renderers = args.renderers.split(",") if args.renderers else list(have)
    missing = [r for r in renderers if r not in have]
    if missing or not renderers:
        print(f"Renderer library not found next to the engine: {', '.join(missing) or 'none'}", file=sys.stderr)
        return 2
    golden_root = os.path.abspath(os.path.expanduser(args.golden_dir))
    case = f"{args.demo}-{args.width}x{args.height}"

    workdir = tempfile.mkdtemp(prefix="q3shots-")
    if "+" in workdir:
        print(f"The temporary folder {workdir} contains '+', which the engine's command line can't take.",
              file=sys.stderr)
        return 2
    if not args.update_golden:
        for r in renderers:
            if not glob.glob(os.path.join(golden_root, r, case, "f*.tga")):
                print(f"No golden images in {os.path.join(golden_root, r, case)}; record them with --update-golden.",
                      file=sys.stderr)
                return 2

    print(f"{os.path.relpath(args.engine, REPO)}: demo {args.demo} at {args.width}x{args.height}, "
          f"frames {','.join(map(str, frames))}, tolerance {args.tolerance}, max {args.max_pixels} pixels")
    ok = True
    report = {"engine": args.engine, "demo": args.demo, "width": args.width, "height": args.height,
              "frames": frames, "tolerance": args.tolerance, "max_pixels": args.max_pixels,
              "golden_dir": golden_root, "renderers": {}, "result": None}

    for r in renderers:
        rep = report["renderers"][r] = {"frames": {}}
        runs = []
        for n in range(2 if args.repeat else 1):
            home = os.path.join(workdir, f"{r}{n + 1}")
            secs, rc, log = run_demo(args, r, home, frames)
            shots = os.path.join(home, "baseq3", "screenshots")
            got = [f for f in frames if os.path.isfile(os.path.join(shots, f"f{f:04d}.tga"))]
            gpu = gpu_string(log)
            print(f"{r} run {n + 1}: {len(got)}/{len(frames)} screenshots in {secs:.1f} s ({gpu})")
            if rc != 0 or len(got) != len(frames):
                print(f"FAIL: {r} run {n + 1} exited with {rc} and took {len(got)} of {len(frames)} screenshots "
                      f"(see {home}/console.log)")
                ok = False
                rep["error"] = f"exit {rc}, {len(got)} of {len(frames)} screenshots"
                break
            runs.append((home, shots, gpu))
        if len(runs) < (2 if args.repeat else 1):
            continue
        rep["gpu"] = runs[0][2]

        if args.repeat:
            noise = {}
            for f in frames:
                w, h, a = read_tga(os.path.join(runs[0][1], f"f{f:04d}.tga"))
                _, _, b = read_tga(os.path.join(runs[1][1], f"f{f:04d}.tga"))
                count, worst, _ = compare(a, b, w, h, 0)
                noise[f] = {"pixels": count, "max_channel": worst}
            rep["repeat_noise"] = noise
            print(f"  run-to-run noise (pixels differing at all / largest channel difference): " +
                  ", ".join(f"f{f} {v['pixels']}/{v['max_channel']}" for f, v in noise.items()))

        gdir = os.path.join(golden_root, r, case)
        if args.update_golden:
            os.makedirs(gdir, exist_ok=True)
            for old in glob.glob(os.path.join(gdir, "f*.tga")):
                os.remove(old)
            for f in frames:
                shutil.copyfile(os.path.join(runs[0][1], f"f{f:04d}.tga"), os.path.join(gdir, f"f{f:04d}.tga"))
            meta = {"gpu": runs[0][2], "engine": args.engine, "host": platform.node(),
                    "recorded": datetime.datetime.now().isoformat(timespec="seconds"),
                    "commit": subprocess.run(["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
                                             capture_output=True, text=True).stdout.strip()}
            with open(os.path.join(gdir, "meta.json"), "w") as fp:
                json.dump(meta, fp, indent=1)
            print(f"  recorded {len(frames)} golden images in {gdir}")
            continue

        meta_path = os.path.join(gdir, "meta.json")
        if os.path.isfile(meta_path):
            with open(meta_path) as fp:
                meta = json.load(fp)
            if meta.get("gpu") != runs[0][2]:
                print(f"  note: goldens were recorded on '{meta.get('gpu')}', not this GPU; expect differences")
        for run_no, (home, shots, _) in enumerate(runs, 1):
            for f in frames:
                name = f"f{f:04d}"
                gpath = os.path.join(gdir, name + ".tga")
                label = f"{r} {name}" + (f" (run {run_no})" if args.repeat else "")
                if not os.path.isfile(gpath):
                    print(f"FAIL: {label}: no golden image {gpath}")
                    ok = False
                    rep["frames"][name] = {"result": "fail", "error": "no golden"}
                    continue
                gw, gh, g = read_tga(gpath)
                w, h, a = read_tga(os.path.join(shots, name + ".tga"))
                if (gw, gh) != (w, h):
                    print(f"FAIL: {label}: size {w}x{h}, golden {gw}x{gh}")
                    ok = False
                    rep["frames"][name] = {"result": "fail", "error": "size"}
                    continue
                count, worst, diff = compare(g, a, w, h, args.tolerance)
                passed = count <= args.max_pixels
                entry = {"result": "pass" if passed else "fail", "pixels": count, "max_channel": worst}
                if passed:
                    print(f"PASS: {label}: {count} pixels differ beyond {args.tolerance} (largest difference {worst})")
                else:
                    ok = False
                    out = os.path.join(home, name)
                    write_png(out + "-actual.png", w, h, a)
                    write_png(out + "-golden.png", w, h, g)
                    write_png(out + "-diff.png", w, h, diff)
                    entry["diff"] = out + "-diff.png"
                    print(f"FAIL: {label}: {count} pixels differ beyond {args.tolerance} (max {args.max_pixels}, "
                          f"largest difference {worst}); diff image {out}-diff.png")
                if run_no == 1 or not passed:
                    rep["frames"][name] = entry

    report["result"] = "pass" if ok else "fail"
    if args.json:
        with open(args.json, "w") as f:
            json.dump(report, f, indent=1)
    if args.keep or not ok:
        print(f"Run folder: {workdir}")
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
