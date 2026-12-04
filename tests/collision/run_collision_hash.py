#!/usr/bin/env python3
"""
Collision hash test (#168): client and server must get bit-identical
collision answers, because the client predicts movement with the same
queries the server runs. The engine's col_hash command (code/qcommon/col_hash.c)
runs a seeded set of traces and contents queries over the loaded map through
the collision provider, checks each against CM_* directly, and prints a hash
per kind of query and one over them all.

    python3 tests/collision/run_collision_hash.py
    python3 tests/collision/run_collision_hash.py --only processes --maps q3dm17
    python3 tests/collision/run_collision_hash.py --update-golden

Groups:
  processes    a dedicated server, and a client connected to it over the
               loopback network (so it loads the map through the cgame's own
               CM_LoadMap), on each map: the same hashes, the same in two runs
               of the server, and no mismatch with CM_*.
  builds       dedicated servers built with each available compiler (gcc,
               clang) at -O0 (make debug) and -O2 (make release), into
               --build-dir: every build gives the same hashes on every map.
  kqcook1      the asset tests' map, cooked with the pinned tools
               (tools/assets/build_maptools.py), on server and client. Skipped
               when the tools aren't built.
  sensitivity  a copy of q3dm17 with one plane moved up 8 units (the
               up-facing plane the most brush sides use, so floors of
               several brushes move) must change the geometry hash and the
               hashes of the queries (so the queries see the map).
  golden       this platform's hashes against tests/collision/golden.json
               (key <os>-<arch>, e.g. linux-x86_64). --update-golden records
               the maps this run hashed, keeping the others, and refuses when
               another check failed. The goal is the same
               hashes on every platform; the kinds are kept apart so that a
               difference shows where it comes from ("rotated" goes through
               the C library's sin and cos).

Needs the engine (make release) and retail data (--basepath, default
~/Downloads/q3a); the client runs headless where SDL's offscreen video driver
works (else in a small window, as on macOS: #304), with sound off. Never pass timescale (nothing here depends on time anyway).
Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import glob
import json
import os
import platform
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, headless_client  # noqa: E402  (tests/common: every harness starts the engine through it)
GOLDEN = os.path.join(REPO, "tests", "collision", "golden.json")
KINDS = ["point", "box", "capsule", "position", "model", "rotated", "contents", "tempbox", "tempcapsule", "geometry", "all"]
QUERY_KINDS = ["point", "box", "capsule", "position", "model", "rotated", "contents", "tempbox", "tempcapsule"]
COMPILERS = ["gcc", "clang"]

results = []


def report(ok, name, detail=""):
    results.append({"check": name, "ok": bool(ok), "detail": detail})
    print(f"{'pass' if ok else 'FAIL'} {name}" + (f": {detail}" if detail else ""))
    return ok


def build_key():
    machine = platform.machine().lower()
    machine = {"amd64": "x86_64", "arm64": "aarch64"}.get(machine, machine)
    return f"{platform.system().lower()}-{machine}"


def find_engine(dedicated, root=os.path.join(REPO, "build")):
    for d in sorted(glob.glob(os.path.join(root, "release-*"))) + sorted(glob.glob(os.path.join(root, "debug-*"))):
        for p in sorted(glob.glob(os.path.join(d, "quake3e*"))):
            name = os.path.basename(p)
            if os.path.isfile(p) and os.access(p, os.X_OK) and not name.endswith((".so", ".dll", ".dylib")) \
                    and dedicated == (".ded" in name):
                return p
    return None


def parse_hash(text):
    """The last col_hash line's fields as a dict, or None."""
    found = None
    for line in text.splitlines():
        if line.startswith("col_hash: provider "):
            words = line.split()[1:]
            found = dict(zip(words[0::2], words[1::2]))
    return found


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def base_cmd(engine, args, home):
    return engine_command(engine, args.basepath, home) + ["+set", "sv_pure", "0", "+set", "s_initsound", "0"]


def run(cmd, log, timeout, env=None):
    with open(log, "w") as f:
        try:
            p = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT,
                               timeout=timeout, env=env)
            status = p.returncode
        except subprocess.TimeoutExpired:
            status = "timeout"
    with open(log, encoding="utf-8", errors="replace") as f:
        return f.read(), status


def server_hash(engine, args, home, mapname, log):
    """col_hash run twice in a dedicated server right after the map loads."""
    os.makedirs(home, exist_ok=True)
    hc = ["+col_hash", str(args.seed), str(args.count)]
    cmd = base_cmd(engine, args, home) + ["+set", "dedicated", "1", "+set", "net_enabled", "0",
                                          "+map", mapname] + hc + hc + ["+quit"]
    text, status = run(cmd, log, args.timeout, engine_env())
    lines = [parse_hash(l) for l in text.splitlines() if l.startswith("col_hash: provider ")]
    return lines, status


def client_hash(server, client, args, home, mapname, log):
    """A dedicated server on the loopback network, and a client connected to it that runs col_hash
    when it enters the game (activeAction), after its cgame has loaded the map."""
    shome, chome = os.path.join(home, "server"), os.path.join(home, "client")
    os.makedirs(shome, exist_ok=True)
    os.makedirs(chome, exist_ok=True)
    port = free_port()
    # the client's video driver, found before the server starts
    env, video = headless_client(client, args.basepath, os.path.join(home, "video-probe"), window=(320, 240))
    scmd = base_cmd(server, args, shome) + ["+set", "dedicated", "1", "+set", "net_ip", "127.0.0.1",
                                            "+set", "net_port", str(port), "+map", mapname]
    slog = open(log + ".server", "w")
    sp = subprocess.Popen(scmd, stdin=subprocess.DEVNULL, stdout=slog, stderr=subprocess.STDOUT, env=engine_env())
    try:
        time.sleep(2)
        ccmd = base_cmd(client, args, chome) + [
            "+set", "r_mode", "-2", "+set", "com_maxfps", "125",
            "+set", "activeAction", f"col_hash {args.seed} {args.count}; quit",
            "+connect", f"127.0.0.1:{port}"] + video
        text, status = run(ccmd, log, args.timeout, env)
    finally:
        sp.terminate()
        try:
            sp.wait(10)
        except subprocess.TimeoutExpired:
            sp.kill()
        slog.close()
    return parse_hash(text), status


def describe(h):
    if not h:
        return "no col_hash line"
    hits = ", ".join(f"{k} {n}" for k, n in zip(QUERY_KINDS, h["hits"].split(",")))
    return f"all {h['all']}, mismatch {h['mismatch']}, startsolid {h['startsolid']}; hits: {hits}"


def differing(a, b):
    return [k for k in KINDS if a.get(k) != b.get(k)]


def check_processes(args, work, maps, server, client, tag=""):
    """Server twice and a connected client agree; returns {map: hash dict} from the server."""
    out = {}
    for m in maps:
        lines, status = server_hash(server, args, os.path.join(work, f"srv-{m}{tag}"), m,
                                    os.path.join(work, f"srv-{m}{tag}.log"))
        if len(lines) != 2 or None in lines:
            report(False, f"processes/{m}{tag}/server", f"{len(lines)} col_hash lines, exit {status} "
                   f"(see {work}/srv-{m}{tag}.log)")
            continue
        report(lines[0] == lines[1], f"processes/{m}{tag}/repeat", "two runs in one server agree"
               if lines[0] == lines[1] else f"differ in {differing(lines[0], lines[1])}")
        report(lines[0]["mismatch"] == "0", f"processes/{m}{tag}/provider", describe(lines[0]))
        out[m] = lines[0]
        if client:
            ch, status = client_hash(server, client, args, os.path.join(work, f"cl-{m}{tag}"), m,
                                     os.path.join(work, f"cl-{m}{tag}.log"))
            if not ch:
                report(False, f"processes/{m}{tag}/client", f"no col_hash line, exit {status} "
                       f"(see {work}/cl-{m}{tag}.log)")
            else:
                diff = differing(lines[0], ch)
                report(not diff and ch["mismatch"] == "0", f"processes/{m}{tag}/client",
                       f"connected client matches the server, {describe(ch)}" if not diff
                       else f"client differs in {diff}")
    return out


def build_variant(args, cc, config):
    """Builds a dedicated server with cc at config (release -O2, debug -O0) into --build-dir/cc.
    make reuses what is there. Returns the binary (None if the build failed) and the build log."""
    bdir = os.path.join(os.path.expanduser(args.build_dir), cc_tag(cc))
    log = os.path.join(os.path.expanduser(args.build_dir), f"{cc_tag(cc)}-{config}.log")
    os.makedirs(bdir, exist_ok=True)
    cmd = ["make", f"-j{os.cpu_count() or 4}", config, "BUILD_CLIENT=0", "USE_JOLT=0",
           f"BUILD_DIR={bdir}", f"CC={cc}"]
    with open(log, "w") as f:
        status = subprocess.run(cmd, cwd=REPO, stdout=f, stderr=subprocess.STDOUT).returncode
    return (None if status else _find_config(bdir, config)), log


def cc_tag(cc):
    """cc plus a short hash of its version, so an upgraded compiler gets a fresh build folder."""
    import hashlib
    out = subprocess.run([cc, "--version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True).stdout
    return f"{cc}-{hashlib.sha256(out.encode()).hexdigest()[:8]}"


def _find_config(bdir, config):
    for p in sorted(glob.glob(os.path.join(bdir, f"{config}-*", "quake3e.ded*"))):
        if os.path.isfile(p) and os.access(p, os.X_OK):
            return p
    return None


def check_builds(args, work, maps, reference):
    seen = set()
    for cc in COMPILERS:
        if not shutil.which(cc):
            print(f"skip builds/{cc}: not installed")
            continue
        version = subprocess.run([cc, "--version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 text=True).stdout
        if version in seen:
            print(f"skip builds/{cc}: the same compiler as one already built (macOS's gcc is clang)")
            continue
        seen.add(version)
        for config in ("release", "debug"):
            name = f"builds/{cc}-{config}"
            engine, log = build_variant(args, cc, config)
            if not engine:
                report(False, name, f"build failed (see {log})")
                continue
            for m in maps:
                lines, status = server_hash(engine, args, os.path.join(work, f"{cc}-{config}-{m}"), m,
                                            os.path.join(work, f"{cc}-{config}-{m}.log"))
                if len(lines) != 2 or None in lines:
                    report(False, f"{name}/{m}", f"{len(lines)} col_hash lines, exit {status}")
                elif m not in reference:
                    report(False, f"{name}/{m}", "no hash from the main build to compare with")
                else:
                    diff = differing(reference[m], lines[0])
                    ok = not diff and lines[0] == lines[1] and lines[0]["mismatch"] == "0"
                    report(ok, f"{name}/{m}", "same as the main build" if ok else
                           f"differs in {diff}, repeat {'agrees' if lines[0] == lines[1] else 'differs'}, "
                           f"mismatch {lines[0]['mismatch']}")


def check_kqcook1(args, work, server, client):
    sys.path.insert(0, os.path.join(REPO, "tools", "assets"))
    try:
        import cook_map
        cook_map.tool_paths(args.tools)
    except Exception as e:  # tools not built
        print(f"skip kqcook1: {e}")
        args.skipped.append("kqcook1")
        return {}
    cooked = os.path.join(work, "cooked")
    cook_map.cook(os.path.join(REPO, "tests", "assets", "content"), "kqcook1", cooked, args.tools)
    # the cooked map as a loose file in each home the processes group makes
    for sub in ("srv-kqcook1", os.path.join("cl-kqcook1", "server"), os.path.join("cl-kqcook1", "client")):
        maps = os.path.join(work, sub, "baseq3", "maps")
        os.makedirs(maps, exist_ok=True)
        shutil.copy(os.path.join(cooked, "maps", "kqcook1.bsp"), maps)
    return check_processes(args, work, ["kqcook1"], server, client)


def bsp_from_pak(basepath, mapname):
    for pak in sorted(glob.glob(os.path.join(basepath, "baseq3", "pak*.pk3")), reverse=True):
        with zipfile.ZipFile(pak) as z:
            name = f"maps/{mapname}.bsp"
            if name in z.namelist():
                return bytearray(z.read(name))
    return None


def check_sensitivity(args, work, server, reference):
    data = bsp_from_pak(args.basepath, "q3dm17")
    if data is None or "q3dm17" not in reference:
        report(False, "sensitivity", "needs q3dm17 from the retail paks, and q3dm17 in --maps")
        return
    lump = lambda i: struct.unpack_from("<ii", data, 8 + 8 * i)
    planes_ofs = lump(2)[0]
    sides_ofs, sides_len = lump(9)
    # the up-facing plane (normal 0 0 1) that the most brush sides use
    uses = {}
    for i in range(sides_len // 8):
        plane = struct.unpack_from("<i", data, sides_ofs + 8 * i)[0]
        if struct.unpack_from("<3f", data, planes_ofs + 16 * plane) == (0.0, 0.0, 1.0):
            uses[plane] = uses.get(plane, 0) + 1
    plane = max(sorted(uses), key=lambda p: uses[p])
    at = planes_ofs + 16 * plane + 12                                     # the plane's dist
    struct.pack_into("<f", data, at, struct.unpack_from("<f", data, at)[0] + 8.0)
    home = os.path.join(work, "sensitivity")
    os.makedirs(os.path.join(home, "baseq3", "maps"))
    with open(os.path.join(home, "baseq3", "maps", "kqmoved.bsp"), "wb") as f:
        f.write(data)
    lines, status = server_hash(server, args, home, "kqmoved", os.path.join(work, "sensitivity.log"))
    if not lines or None in lines:
        report(False, "sensitivity", f"no col_hash line, exit {status}")
        return
    diff = differing(reference["q3dm17"], lines[0])
    queries = [k for k in diff if k in QUERY_KINDS]
    report("geometry" in diff and queries, "sensitivity",
           f"moving the plane {uses[plane]} brush sides use up 8 units changed {', '.join(diff) or 'nothing'}")


def check_golden(args, hashes):
    golden = {}
    if os.path.isfile(GOLDEN):
        with open(GOLDEN, encoding="utf-8") as f:
            golden = json.load(f)
    key = f"{build_key()} seed {args.seed} count {args.count}"
    mine = {m: {k: h[k] for k in KINDS} for m, h in sorted(hashes.items())}
    if args.update_golden:
        failed = [r["check"] for r in results if not r["ok"]]
        if failed:
            report(False, "golden", f"not recorded: other checks failed ({', '.join(failed[:5])})")
            return
        golden.setdefault(key, {}).update(mine)
        with open(GOLDEN, "w", encoding="utf-8") as f:
            json.dump(golden, f, indent=1, sort_keys=True)
            f.write("\n")
        report(True, "golden", f"recorded {key} for {', '.join(mine)}"
               + (f"; skipped {', '.join(args.skipped)}" if args.skipped else ""))
        return
    want = golden.get(key)
    if not want:
        report(False, "golden", f"no golden for '{key}' (record with --update-golden)")
        return
    for m, h in mine.items():
        if m not in want:
            report(False, f"golden/{m}", "not in the golden file")
            continue
        diff = [k for k in KINDS if want[m].get(k) != h[k]]
        report(not diff, f"golden/{m}", "matches" if not diff else f"differs in {diff}")
    for m in sorted(set(want) - set(mine)):
        print(f"skip golden/{m}: not hashed in this run" + (" (tools not built)" if m in args.skipped else ""))
    # the other platforms, for information: which kinds agree
    for other, theirs in sorted(golden.items()):
        if other == key or not other.endswith(f"seed {args.seed} count {args.count}"):
            continue
        same = [m for m in mine if m in theirs and theirs[m]["all"] == mine[m]["all"]]
        print(f"info {other}: same 'all' hash on {len(same)} of {len(mine)} maps")


def main():
    ap = argparse.ArgumentParser(description="Client/server collision hash test (#168).")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"))
    ap.add_argument("--maps", default="q3dm17,q3dm7,q3tourney2,q3dm11,q3ctf2",
                    help="retail maps (comma-separated)")
    ap.add_argument("--seed", type=int, default=1, help="0 to 4294967295")
    ap.add_argument("--count", type=int, default=50000, help="queries per map")
    ap.add_argument("--only", choices=["processes", "builds", "kqcook1", "sensitivity", "golden"])
    ap.add_argument("--build-dir", default="~/.cache/quake3e-tests/collision",
                    help="where the builds group builds (reused between runs)")
    ap.add_argument("--tools", default="~/workspace/maptools", help="the --prefix given to build_maptools.py")
    ap.add_argument("--timeout", type=float, default=120, help="seconds per engine run")
    ap.add_argument("--update-golden", action="store_true", help="record this platform's hashes")
    ap.add_argument("--keep", action="store_true", help="keep the work folder")
    ap.add_argument("--json", help="write the results here")
    args = ap.parse_args()
    args.basepath = os.path.expanduser(args.basepath)
    args.skipped = []
    if not 0 <= args.seed < 2 ** 32:
        ap.error("--seed must be 0 to 4294967295")

    server, client = find_engine(True), find_engine(False)
    if not server:
        print("No dedicated server in build/; run 'make release'.", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath.", file=sys.stderr)
        return 2
    work = tempfile.mkdtemp(prefix="q3colhash-")
    if "+" in work:
        print(f"The temporary folder {work} contains '+', which the engine's command line can't take.",
              file=sys.stderr)
        return 2
    maps = [m for m in args.maps.split(",") if m]
    want = lambda g: args.only in (None, g)

    hashes = {}
    if want("processes") or want("golden") or want("sensitivity") or want("builds"):
        hashes = check_processes(args, work, maps, server, client if want("processes") else None)
    if want("builds"):
        check_builds(args, work, maps, hashes)
    if want("kqcook1") or want("golden"):
        hashes.update(check_kqcook1(args, work, server, client if want("kqcook1") else None))
    if want("sensitivity"):
        check_sensitivity(args, work, server, hashes)
    if want("golden"):
        check_golden(args, hashes)

    failed = [r for r in results if not r["ok"]]
    print(f"{'all passed' if not failed else f'{len(failed)} FAILED'} ({len(results)} checks)")
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"key": build_key(), "results": results, "hashes": hashes}, f, indent=1)
    if args.keep or failed:
        print(f"Work folder: {work}")
    else:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
