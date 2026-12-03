#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Cooks a map's source (.map and its shaders) into a BSP and its AAS bot
navigation file with the pinned q3map2 and bspc (#140, step 1 of #41).

    python3 tools/assets/build_maptools.py          # once: fetch and build the tools
    python3 tools/assets/cook_map.py --content tests/assets/content --map kqcook1 --out /tmp/cook

--bspc engine runs the engine repo's own bspc instead of the pinned upstream
one (#143): code/bspc, built by `make bspc` into build/release-*/tools/bspc,
compiles the engine's botlib and collision code. Its AAS differs from
upstream's only on maps with curves (code/bspc/README.md).

--content is a game-data root: <content>/baseq3/maps/<map>.map, with the
shader scripts in <content>/baseq3/scripts (listed in shaderlist.txt). It is
copied to <out>/work, so the source tree is never written to (an existing <out>/maps
is replaced only if a cook.json beside it shows a cook made it), and the tools
see only that copy: HOME points into the work folder, so q3map2 doesn't also
read ~/.q3a, and no retail data is on the search path.

Stages, each single-threaded so the output doesn't depend on thread timing:
  q3map2 -meta, q3map2 -vis, q3map2 -light -fast, bspc -bsp2aas (-forcesidesvisible -optimize).

q3map2 stamps the BSP with the time it was written, in bytes no lump uses;
that stamp is replaced with a fixed one before bspc runs (normalise_bsp).

Writes <out>/maps/<map>.bsp, <out>/maps/<map>.aas and <out>/cook.json (the
tools' commits and compilers and the outputs' SHA-256), and each stage's log to
<out>/logs. Exit status 0 cooked, 1 a stage failed, 2 setup missing.
"""

import argparse
import glob
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from build_maptools import TOOLS  # noqa: E402  pinned commits

DEFAULT_TOOLS = "~/workspace/maptools"
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BSPC_CHOICES = ("upstream", "engine")
Q3MAP2_STAGES = [["-meta"], ["-vis"], ["-light", "-fast"]]
BSPC_ARGS = ["-forcesidesvisible", "-optimize"]


class CookError(Exception):
    pass


def compilers(tools_dir):
    """The compiler each tool was built with, from build_maptools.py's stamps."""
    bindir = os.path.join(os.path.abspath(os.path.expanduser(tools_dir)), "bin")
    found = {}
    for name in sorted(TOOLS):
        try:
            with open(os.path.join(bindir, name + ".compiler"), encoding="utf-8") as f:
                found[name] = f.read().strip()
        except FileNotFoundError:
            found[name] = "unknown"
    return found


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 16), b""):
            h.update(block)
    return h.hexdigest()


def tool_paths(tools_dir):
    """The tool binaries, after checking that each was built from its pinned commit."""
    bindir = os.path.join(os.path.abspath(os.path.expanduser(tools_dir)), "bin")
    paths = {}
    for name, t in TOOLS.items():
        exe = os.path.join(bindir, name)
        stamp = exe + ".commit"
        if not os.access(exe, os.X_OK) or not os.path.isfile(stamp):
            raise FileNotFoundError(f"{exe} is missing; run tools/assets/build_maptools.py --prefix {tools_dir}")
        with open(stamp, encoding="utf-8") as f:
            built = f.read().strip()
        if built != t["commit"]:
            raise CookError(f"{exe} was built from {built}, not the pinned {t['commit']}; rebuild it")
        paths[name] = exe
    return paths


def engine_bspc():
    """The engine repo's bspc (make bspc), and a record of what it was built from.

    $ENGINE_BSPC names the binary; otherwise build/release-<this platform>/tools/bspc in the
    repository this script is in (make's PLATFORM-ARCH, e.g. release-linux-x86_64)."""
    exe = os.environ.get("ENGINE_BSPC")
    if not exe:
        machine = platform.machine().lower()
        machine = {"amd64": "x86_64", "arm64": "aarch64"}.get(machine, machine)
        exe = os.path.join(REPO, "build", f"release-{platform.system().lower()}-{machine}", "tools", "bspc")
    if not os.access(exe, os.X_OK):
        raise FileNotFoundError(f"no {exe}; run make bspc (or set ENGINE_BSPC)")
    try:
        with open(exe + ".compiler", encoding="utf-8") as f:
            compiler = f.read().strip()
    except FileNotFoundError:
        compiler = "unknown"

    def git(*a):
        p = subprocess.run(["git", "-C", REPO, *a], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        return p.stdout.strip() if p.returncode == 0 else None
    paths = ("code/bspc", "code/botlib", "code/qcommon", "Makefile")
    status = git("status", "--porcelain", "--", *paths)
    trees = git("rev-parse", *(f"HEAD:{p}" for p in paths))
    build = {"source": "engine", "path": os.path.relpath(exe, REPO), "commit": git("rev-parse", "HEAD"),
             # the git objects of what bspc compiles at that commit, so an unrelated commit doesn't count
             "sources": None if trees is None else dict(zip(paths, trees.split())),
             # the sources bspc compiles, changed since that commit (None: git couldn't tell);
             # the binary itself may also be older than the sources
             "modified": None if status is None else bool(status)}
    return exe, compiler, build


BSP_HEADER_LUMPS = 18  # q3map2 writes 18 lump slots; the engine reads the first 17
MARKER = b"I LOVE MY Q3MAP2 "
FIXED_TIME = b"Thu Jan  1 00:00:00 1970\n"  # asctime() format, always 25 characters


def normalise_bsp(path):
    """Replaces the build time q3map2 writes into the BSP with a fixed one.

    q3map2 writes "I LOVE MY Q3MAP2 <version> on <asctime>)" just after its
    18-slot header, in space no lump points to, so two cooks a second apart differ.
    The engine never reads it. Runs before bspc, because the AAS stores a
    checksum of the whole BSP file.
    """
    with open(path, "rb") as f:
        data = bytearray(f.read())
    start = 8 + 8 * BSP_HEADER_LUMPS
    if data[:4] != b"IBSP" or data[start:start + len(MARKER)] != MARKER:
        raise CookError(f"{path}: no q3map2 marker after the header")
    end = data.find(b")\0", start, start + 256)
    on = data.rfind(b" on ", start, end) + 4 if end > 0 else 0
    if end < 0 or on < 4:
        raise CookError(f"{path}: unexpected q3map2 marker {bytes(data[start:start + 64])!r}")
    if end - on != len(FIXED_TIME):
        raise CookError(f"{path}: unexpected q3map2 marker {bytes(data[start:end])!r}")
    for i in range(BSP_HEADER_LUMPS):
        ofs, length = int.from_bytes(data[8 + 8 * i:12 + 8 * i], "little"), int.from_bytes(data[12 + 8 * i:16 + 8 * i], "little")
        if length and ofs < end + 2 and ofs + length > start:
            raise CookError(f"{path}: lump {i} overlaps the q3map2 marker")
    data[on:end] = FIXED_TIME
    with open(path, "wb") as f:
        f.write(data)


def stage(cmd, label, log, cwd, env, fail_on=()):
    with open(log, "w", encoding="utf-8", errors="replace") as f:
        p = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           stdin=subprocess.DEVNULL, text=True, errors="replace")
        f.write(p.stdout)
    if p.returncode != 0:
        raise CookError(f"{label} failed with status {p.returncode}; see {log}")
    for text in fail_on:
        if text in p.stdout.lower():
            raise CookError(f"{label}: '{text}' in {log}")
    return p.stdout


def cook(content, mapname, out, tools_dir=DEFAULT_TOOLS, bspc="upstream", prepare=None):
    """Cooks <content>/baseq3/maps/<mapname>.map into <out>; returns the cook.json record.

    bspc is "upstream" (the pinned tool) or "engine" (make bspc's, #143).
    prepare(work_baseq3) runs on the work copy before q3map2 (cook_level.py writes the generated
    .map and the props' models there) and returns (record entries, {file name: bytes} to write
    beside the BSP).
    """
    if bspc not in BSPC_CHOICES:
        raise CookError(f"bspc must be one of {BSPC_CHOICES}, not {bspc!r}")
    tools = tool_paths(tools_dir)
    commits = {name: TOOLS[name]["commit"] for name in sorted(TOOLS)}
    built_with = compilers(tools_dir)
    bspc_build = {"source": "upstream"}
    if bspc == "engine":
        tools["bspc"], built_with["bspc"], bspc_build = engine_bspc()
        commits["bspc"] = "engine"  # the commit is in bspc_build; goldens key on the source
    content = os.path.abspath(content)
    out = os.path.abspath(out)
    src_map = os.path.join(content, "baseq3", "maps", mapname + ".map")
    if prepare is None and not os.path.isfile(src_map):
        raise FileNotFoundError(f"no {src_map}")

    work = os.path.join(out, "work")
    logs = os.path.join(out, "logs")
    maps_out = os.path.join(out, "maps")
    record_path = os.path.join(out, "cook.json")
    pending = os.path.join(out, "cook.pending")  # a cook started here and hasn't finished
    if os.path.isdir(maps_out) and os.listdir(maps_out) and not os.path.isfile(record_path) and \
            not os.path.isfile(pending):
        raise CookError(f"{maps_out} exists and wasn't made by a cook (no cook.json beside it); not replacing it")
    if len(work) > 180:  # q3map2 copies <work>/<game path> into 255-byte buffers
        raise CookError(f"{out} is too long a path for q3map2; use a shorter --out")
    os.makedirs(out, exist_ok=True)
    with open(pending, "w", encoding="utf-8") as f:
        f.write("a cook started here; cook.json is written when it finishes\n")
    if os.path.isfile(record_path):
        os.remove(record_path)  # written again last: a cook that fails leaves no record of the old one
    for d in (work, logs, maps_out):
        shutil.rmtree(d, ignore_errors=True)
    shutil.copytree(os.path.join(content, "baseq3"), os.path.join(work, "baseq3"))
    home = os.path.join(work, "home")
    os.makedirs(home)
    os.makedirs(logs)
    os.makedirs(maps_out)
    env = dict(os.environ, HOME=home)
    extra_record, extra_files = prepare(os.path.join(work, "baseq3")) if prepare else ({}, {})

    work_maps = os.path.join(work, "baseq3", "maps")
    map_path = os.path.join(work_maps, mapname + ".map")
    bsp = os.path.join(work_maps, mapname + ".bsp")
    aas = os.path.join(work_maps, mapname + ".aas")
    for i, extra in enumerate(Q3MAP2_STAGES):
        cmd = [tools["q3map2"], "-fs_basepath", work, "-game", "quake3", "-threads", "1", *extra, map_path]
        # a leak is printed as "******* leaked *******", and the exit status stays 0
        stage(cmd, f"q3map2 {' '.join(extra)}", os.path.join(logs, f"{i + 1}-q3map2{extra[0]}.log"), work, env,
              fail_on=("leaked",))
        if i == 0 and not os.path.isfile(os.path.join(work_maps, mapname + ".prt")):
            raise CookError(f"q3map2 {extra[0]} wrote no portal file; does the map leak?")
    normalise_bsp(bsp)
    cmd =[tools["bspc"], "-threads", "1", *BSPC_ARGS, "-output", work_maps, "-bsp2aas", bsp]
    stage(cmd, "bspc -bsp2aas", os.path.join(logs, f"{len(Q3MAP2_STAGES) + 1}-bspc.log"), work, env)
    for path in (bsp, aas):
        if not os.path.isfile(path):
            raise CookError(f"{path} was not written")
    for path in (bsp, aas):
        shutil.copy2(path, maps_out)
    for name, data in sorted(extra_files.items()):
        with open(os.path.join(maps_out, name), "wb") as f:
            f.write(data)
    extra_paths = [os.path.join(maps_out, name) for name in sorted(extra_files)]

    record = {
        "map": mapname,
        "tools": commits,
        "compilers": built_with,
        "bspc_build": bspc_build,
        "q3map2_stages": Q3MAP2_STAGES,
        "bspc_args": BSPC_ARGS,
        "files": {os.path.basename(p): sha256(p) for p in (bsp, aas, *extra_paths)},
    }
    record.update(extra_record)
    with open(os.path.join(out, "cook.json"), "w", encoding="utf-8") as f:
        json.dump(record, f, indent=2, sort_keys=True)
        f.write("\n")
    os.remove(pending)
    return record


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--content", required=True, help="game-data root holding baseq3/maps/<map>.map")
    ap.add_argument("--map", required=True, help="map name, without .map")
    ap.add_argument("--out", required=True, help="output folder (its work, logs and maps folders are replaced)")
    ap.add_argument("--tools", default=DEFAULT_TOOLS, help="the --prefix given to build_maptools.py")
    ap.add_argument("--bspc", choices=BSPC_CHOICES, default="upstream",
                    help="the pinned upstream bspc, or the engine repo's (make bspc)")
    args = ap.parse_args()
    try:
        record = cook(args.content, args.map, args.out, args.tools, args.bspc)
    except FileNotFoundError as e:
        print(e, file=sys.stderr)
        return 2
    except CookError as e:
        print(f"cook failed: {e}", file=sys.stderr)
        return 1
    for name, digest in record["files"].items():
        print(f"{digest}  {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
