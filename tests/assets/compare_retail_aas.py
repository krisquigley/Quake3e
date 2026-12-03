#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Compares bspc's AAS with the AAS files in the retail paks (#142), or the
engine repo's bspc with the pinned upstream one (#143).
Local only: it reads pak0.pk3 to pak8.pk3 from --basepath into a temporary
folder and copies nothing into the repository.

    python3 tests/assets/compare_retail_aas.py
    python3 tests/assets/compare_retail_aas.py --maps q3dm17 --no-bots

For each map (by default every BSP in the retail paks; a later pak replaces an
earlier pak's file, as in the game), bspc -bsp2aas runs with each option set
in OPTION_SETS, and the result is compared with the retail AAS:
  - byte-identical, or not;
  - the header: BSP checksum, and the count of each lump (areas, planes,
    nodes, clusters...), with reachabilities counted by travel type.

With bots (the default), on --bot-maps a real-time dedicated-server match
(never timescale, no com_deterministic) is played twice, once with the retail
AAS and once with ours (the first option set), and bot_speedstats is compared.
One match per side is a single noisy sample: it shows gross breakage (bots
stuck or standing), not small differences.

--bspc engine runs the engine repo's bspc (make bspc, #143) instead of the
pinned upstream one. --against upstream compares it with the pinned upstream
bspc's AAS for the same map and options, instead of with the retail AAS: the
bot matches are then upstream's AAS against the engine bspc's. Either way only
maps that have a retail AAS are compared. --json writes {"bspc", "against",
"maps": {map: results}} (the #142 results used the bare {map: results}).

Prints a table and, with --json, writes the results. Exit status 0 when it
ran (the comparison is a report, not a pass or fail), 2 on missing setup.
"""

import argparse
import collections
import concurrent.futures
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tools", "assets"))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cook_map  # noqa: E402
import run_asset_tests as harness  # noqa: E402

OPTION_SETS = {
    "optimize": ["-optimize"],
    "forcesidesvisible+optimize": ["-forcesidesvisible", "-optimize"],  # what cook_map.py uses for q3map2 maps
}

# aasfile.h: lump order and the size of one element of each
LUMPS = [("bboxes", 32), ("vertexes", 12), ("planes", 20), ("edges", 8), ("edgeindex", 4), ("faces", 24),
         ("faceindex", 4), ("areas", 48), ("areasettings", 28), ("reachability", 44), ("nodes", 12),
         ("portals", 20), ("portalindex", 4), ("clusters", 16)]
TRAVEL = {2: "walk", 3: "crouch", 4: "barrierjump", 5: "jump", 6: "ladder", 7: "walkoffledge", 8: "swim",
          9: "waterjump", 10: "teleport", 11: "elevator", 12: "rocketjump", 13: "bfgjump", 14: "grapple",
          15: "doublejump", 16: "rampjump", 17: "strafejump", 18: "jumppad", 19: "funcbob"}


def aas_info(path):
    """Header facts of an AAS file: BSP checksum, element counts per lump, reachabilities by travel type."""
    with open(path, "rb") as f:
        data = f.read()
    ident, version = struct.unpack_from("<4si", data, 0)
    if ident != b"EAAS" or version not in (4, 5):
        raise ValueError(f"{path}: not an AAS file ({ident!r}, version {version})")
    header = bytearray(data[8:8 + 4 + 8 * len(LUMPS)])
    if version == 5:  # be_aas_file.c AAS_DData: the header after ident and version is XORed
        for i in range(len(header)):
            header[i] ^= (i * 119) & 0xff
    info = {"checksum": struct.unpack_from("<i", header, 0)[0]}
    for i, (name, size) in enumerate(LUMPS):
        ofs, length = struct.unpack_from("<ii", header, 4 + 8 * i)
        info[name] = length // size
        if name == "reachability":
            types = collections.Counter()
            for k in range(length // size):
                travel = struct.unpack_from("<i", data, ofs + k * size + 36)[0] & 0xFFFFFF
                types[TRAVEL.get(travel, str(travel))] += 1
            info["travel"] = dict(sorted(types.items()))
    return info


def extract_retail(basepath, dest):
    """BSPs and AASes from pak0..pak8, a later pak replacing an earlier one's file. Returns map names."""
    names = set()
    for i in range(9):
        pak = os.path.join(basepath, "baseq3", f"pak{i}.pk3")
        if not os.path.isfile(pak):
            continue
        with zipfile.ZipFile(pak) as z:
            for member in z.namelist():
                low = member.lower()
                if low.startswith("maps/") and low.endswith((".bsp", ".aas")) and "/" not in low[5:]:
                    with z.open(member) as src, open(os.path.join(dest, os.path.basename(low)), "wb") as out:
                        shutil.copyfileobj(src, out)
                    if low.endswith(".bsp"):
                        names.add(os.path.basename(low)[:-4])
    return sorted(names)


def run_bspc(bspc, bsp, outdir, options):
    os.makedirs(outdir, exist_ok=True)
    cmd = [bspc, "-threads", "1", *options, "-output", outdir, "-bsp2aas", bsp]
    p = subprocess.run(cmd, cwd=outdir, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                       text=True, errors="replace")
    with open(os.path.join(outdir, "bspc-console.log"), "w", encoding="utf-8") as f:
        f.write(p.stdout)
    aas = os.path.join(outdir, os.path.basename(bsp)[:-4] + ".aas")
    if p.returncode != 0 or not os.path.isfile(aas):
        raise RuntimeError(f"bspc failed on {bsp} (status {p.returncode}); see {outdir}")
    return aas


def bot_match(args, engine, work, name, mapname, bsp, aas):
    """A real-time bot match on a retail map with the given AAS; returns (avg ups, % stopped, reports)."""
    home = os.path.join(work, name)
    maps = os.path.join(home, "baseq3", "maps")
    os.makedirs(maps)
    shutil.copy(bsp, maps)  # same BSP as in the pak, so the AAS checksum test applies
    shutil.copy(aas, os.path.join(maps, mapname + ".aas"))
    reports = []

    def stop(line):
        m = harness.SPEED_RE.search(line)
        if m:
            reports.append(tuple(int(x) for x in m.groups()))
        return len(reports) >= args.speed_reports

    cmd = harness.server_cmd(args, engine, home, args.bots.split(",")[:])
    cmd[cmd.index("+map") + 1] = mapname
    text, timed_out, _ = harness.run_engine(cmd, os.path.join(home, "console.log"), args.timeout, stop=stop)
    errors = harness.engine_errors(text)
    if f"loaded maps/{mapname}.aas" not in text or "AAS initialized." not in text:
        errors.append("the AAS didn't load")
    if timed_out and len(reports) < args.speed_reports:
        errors.append(f"timed out with {len(reports)} reports")
    if not reports:
        return None, None, 0, errors
    return (sum(r[0] for r in reports) / len(reports), sum(r[2] for r in reports) / len(reports), len(reports),
            errors)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"))
    ap.add_argument("--tools", default=cook_map.DEFAULT_TOOLS)
    ap.add_argument("--bspc", choices=cook_map.BSPC_CHOICES, default="upstream",
                    help="whose AAS to test: the pinned upstream bspc's or the engine repo's (make bspc)")
    ap.add_argument("--against", choices=("retail", "upstream"), default="retail",
                    help="compare with the retail AAS, or with the pinned upstream bspc's")
    ap.add_argument("--maps", help="comma-separated (default: every retail map)")
    ap.add_argument("--no-bots", action="store_true", help="skip the bot matches")
    ap.add_argument("--bot-maps", default="q3dm6,q3dm7,q3dm12,q3dm17")
    ap.add_argument("--bots", default="sarge,doom,xaero")
    ap.add_argument("--speed-interval", type=int, default=30, help="seconds per bot_speedstats report")
    ap.add_argument("--speed-reports", type=int, default=3)
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--json", help="write the results here")
    ap.add_argument("--keep", action="store_true", help="keep the work folder")
    args = ap.parse_args()
    args.basepath = os.path.abspath(os.path.expanduser(args.basepath))
    try:
        if args.bspc == "upstream" and args.against == "upstream":
            print("--against upstream compares the engine's bspc with upstream's: pass --bspc engine",
                  file=sys.stderr)
            return 2
        upstream = cook_map.tool_paths(args.tools)["bspc"] if "upstream" in (args.bspc, args.against) else None
        bspc = cook_map.engine_bspc()[0] if args.bspc == "engine" else upstream
    except (FileNotFoundError, cook_map.CookError) as e:
        print(e, file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath.", file=sys.stderr)
        return 2
    engine = None if args.no_bots else harness.find_engine(dedicated=True)
    if not args.no_bots and not engine:
        print("No dedicated server build; run make release, or pass --no-bots.", file=sys.stderr)
        return 2

    work = tempfile.mkdtemp(prefix="q3retailaas-")
    retail = os.path.join(work, "retail")
    os.makedirs(retail)
    maps = extract_retail(args.basepath, retail)
    if args.maps:
        wanted = [m for m in args.maps.split(",") if m]
        unknown = [m for m in wanted if m not in maps]
        if unknown:
            print(f"Not in the retail paks: {', '.join(unknown)}", file=sys.stderr)
            return 2
        maps = wanted
    results = {}
    reference = {}  # (map, option set) -> the AAS ours is compared with
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            sides = {"ours": bspc}
            if args.against == "upstream":
                sides["upstream"] = upstream
            jobs = {(m, o, side): pool.submit(run_bspc, exe, os.path.join(retail, m + ".bsp"),
                                              os.path.join(work, side, o, m), opts)
                    for m in maps for o, opts in OPTION_SETS.items() for side, exe in sides.items()
                    if os.path.isfile(os.path.join(retail, m + ".aas"))}
            built = {}
            for (m, o, side), f in jobs.items():
                try:
                    built[(m, o, side)] = f.result()
                except RuntimeError as e:
                    entry = results.setdefault(m, {}).setdefault(o, {"error": ""})
                    entry["error"] = "; ".join(x for x in (entry["error"], f"{side}: {e}") if x)
        ours = {}
        for (m, o, side), aas in built.items():
            ref = (built.get((m, o, "upstream")) if args.against == "upstream"
                   else os.path.join(retail, m + ".aas"))
            if side == "ours" and ref and "error" not in results.get(m, {}).get(o, {}):
                ours[(m, o)], reference[(m, o)] = aas, ref
        for (m, o), aas in sorted(ours.items()):
            mine, theirs = aas_info(aas), aas_info(reference[(m, o)])
            with open(aas, "rb") as a, open(reference[(m, o)], "rb") as b:
                identical = a.read() == b.read()
            differs = {k: [theirs[k], mine[k]] for k in mine if mine[k] != theirs[k]}
            results.setdefault(m, {})[o] = {"identical": identical, "differs": differs}

        if not args.no_bots:
            first = next(iter(OPTION_SETS))
            bot_maps = [m for m in args.bot_maps.split(",") if (m, first) in ours]
            with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
                jobs = {}
                for m in bot_maps:
                    bsp = os.path.join(retail, m + ".bsp")
                    jobs[(m, args.against)] = pool.submit(bot_match, args, engine, os.path.join(work, "bots"),
                                                          f"{m}-{args.against}", m, bsp, reference[(m, first)])
                    jobs[(m, "ours")] = pool.submit(bot_match, args, engine, os.path.join(work, "bots"),
                                                    f"{m}-ours", m, bsp, ours[(m, first)])
                for (m, side), f in jobs.items():
                    avg, stopped, n, errors = f.result()
                    results[m].setdefault("bots", {})[side] = {"average_ups": avg, "stopped_percent": stopped,
                                                               "reports": n, "errors": errors}
    finally:
        if args.keep:
            print(f"work folder: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)

    for m in sorted(results):
        for o in OPTION_SETS:
            r = results[m].get(o)
            if r is None:
                continue
            if "error" in r:
                verdict = f"bspc failed: {r['error']}"
            elif r["identical"]:
                verdict = "identical"
            elif not r["differs"]:
                verdict = "same header and counts, different bytes"
            else:
                verdict = "differs: " + "; ".join(f"{k} {v[0]} -> {v[1]}" for k, v in r["differs"].items()
                                                  if k != "travel")
                if "travel" in r["differs"]:
                    t0, t1 = r["differs"]["travel"]
                    verdict += "; travel " + ", ".join(f"{k} {t0.get(k, 0)} -> {t1.get(k, 0)}"
                                                       for k in sorted(set(t0) | set(t1)) if t0.get(k) != t1.get(k))
            print(f"{m:14} {o:27} {verdict}")
        bots = results[m].get("bots")
        if bots:
            def fmt(s):
                b = bots.get(s, {})
                errors = f" {b['errors']}" if b.get("errors") else ""
                if b.get("average_ups") is None:
                    return f"{s}: no reports{errors}"
                return f"{s} {b['average_ups']:.0f} ups, {b['stopped_percent']:.0f}% stopped{errors}"
            print(f"{m:14} {'bots (' + args.against + ' vs ours)':27} {fmt(args.against)}; {fmt('ours')}")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump({"bspc": args.bspc, "against": args.against, "maps": results}, f, indent=2)
            f.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
