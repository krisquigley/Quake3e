#!/usr/bin/env python3
"""
trap_PhysicsBatch_KQ end to end: runs the physics self test (BG_PhysicsSelfTest
in code/game/bg_physics.c) inside this repo's QVMs and compares the results.

  - game QVM in a dedicated server, interpreted (vm_game 1) and compiled (2):
    the world is kept between two runs, and new after a map change and after
    map_restart (which reloads a QVM in place)
  - cgame and game QVMs in a headless client with a local server, at both VM levels

Every run must report setup, rollback, ray and player checks ok, and all of them
must give the same state hash.

Each run also turns the map's brushes and curved surfaces into a physics body
(PB_ADD_MAP_GEOMETRY) and casts 2000 rays against it and against the engine's
collision map. No brush or curve piece may be skipped, no ray may hit physics
geometry clearly before the collision map does, and at least 97% of the rays that
hit something in either world must agree. Every run on a map must give the same
fingerprint of the physics results.

Each run also checks per-surface materials (PB_SET_MAP_MATERIALS): a box slid
along a flat stretch of the map's floor goes more than twice as far with every
shader frictionless ("*", and "TEXTURES/*" to check case is ignored) as with no
table, and exactly as far as with no table when nothing matches ("nonesuch/*",
or a surface flag no shader has). Every run must give the same distances.

Physics may stop a ray early, and that's fine, at the back of a curved surface
(traces pass through curves from behind; physics makes them slabs) and at a curve
in the void outside the map (traces miss it there, because no leaf there lists
it). The game module can test for the void; the cgame can't, so the game's runs
must have no extra geometry (and every map needs one), and the cgame's at most
1% of the hitting rays, void hits included. Back-of-curve hits may be at most
5% (hollow curved pillars give a few).

    make release qvm-pk3
    tests/physics/run_qvm_physics.py [--basepath ~/Downloads/q3a]

Needs retail baseq3 (pak0.pk3) for a map. Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, find_engine, headless_client  # noqa: E402  (tests/common: every harness starts the engine through it)
LINE = re.compile(r"phystest: (.*?) frames (\d+) hash ([0-9a-f]{16}) rollback (\S+) ray (\S+) players (\S+) world (\S+)")
MATLINE = re.compile(r"physmat: (.*)")
MAPLINE = re.compile(r"physmap: brushes (\d+) curves (\d+) pieces (\d+) skipped (\d+) rays (\d+) hits (\d+) agree (\d+) missed (\d+) behind (\d+) outside (-?\d+) extra (\d+) fingerprint ([0-9a-f]{8}) budget (\S+)")


def find(pattern):
    found = sorted(glob.glob(os.path.join(REPO, "build", "release-*", pattern)))
    return found[-1] if found else None


def run(cmd, env=None, timeout=120):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env)
        out = r.stdout + r.stderr
    except subprocess.TimeoutExpired as e:
        out = (e.stdout or b"").decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        out += "\nTIMEOUT"
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--basepath", default="~/Downloads/q3a")
    ap.add_argument("--map", default="q3dm17")
    args = ap.parse_args()
    basepath = os.path.expanduser(args.basepath)

    ded, client, pk3 = find_engine(dedicated=True), find_engine(), find("baseq3/zz-quake3e-game.pk3")
    if not ded or not pk3:
        print("Build the engine and QVMs first: make release qvm-pk3", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {basepath}; pass --basepath.", file=sys.stderr)
        return 2

    work = tempfile.mkdtemp(prefix="q3phys-")
    home = os.path.join(work, "home")
    os.makedirs(os.path.join(home, "baseq3"))
    shutil.copy(pk3, os.path.join(home, "baseq3"))
    with open(os.path.join(home, "baseq3", "ded.cfg"), "w") as f:
        # the world is kept within a module, and new after a map change or map_restart
        f.write("phystest\nphystest\nmap q3dm6\nwait 5\nphystest\nmap_restart 0\nwait 5\nphystest\nquit\n")
    with open(os.path.join(home, "baseq3", "client.cfg"), "w") as f:
        f.write("wait 300\ncg_phystest\nphystest\nquit\n")

    common = ["+set", "sv_pure", "0"]
    ded_cmd = engine_command(ded, basepath, home) + common
    client_cmd = engine_command(client, basepath, home) + common
    results = []
    for vm in ("1", "2"):
        out = run(ded_cmd + ["+set", "dedicated", "1", "+set", "vm_game", vm,
                             "+map", args.map, "+wait", "5", "+exec", "ded.cfg"], env=engine_env())
        results.append((f"dedicated vm_game {vm}", out, ["new", "kept", "new", "new"]))
        if client:
            env, video = headless_client(client, basepath, os.path.join(home, "video-probe"), SDL_AUDIODRIVER="dummy")
            out = run(client_cmd + ["+set", "vm_game", vm, "+set", "vm_cgame", vm, "+set", "vm_ui", "2",
                                    "+set", "r_mode", "-1", "+set", "r_customwidth", "320",
                                    "+set", "r_customheight", "240", "+set", "s_initsound", "0",
                                    "+map", args.map, "+exec", "client.cfg"] + video, env=env)
            results.append((f"client cgame+game vm {vm}", out, ["new", "new"]))

    failed = False
    hashes = set()
    for name, out, expected in results:
        lines = LINE.findall(out)
        ok = [l[6] for l in lines] == expected and all(
            l[0] == "setup ok" and l[3] == "ok" and l[4] == "ok" and l[5] == "ok" for l in lines)
        for l in lines:
            hashes.add(l[2])
        print(f"{'pass' if ok else 'FAIL'} {name}: {len(lines)} of {len(expected)} self tests, worlds {' '.join(l[6] for l in lines)}"
              + (f", hash {lines[0][2]}" if lines else ""))
        if not ok:
            failed = True
            print("\n".join(l for l in out.splitlines() if "phystest" in l or "rror" in l or "TIMEOUT" in l))

    if len(hashes) > 1:
        print(f"FAIL runs disagree: {sorted(hashes)}")
        failed = True
    elif hashes:
        print(f"pass every run gives hash {hashes.pop()}")

    # the map's brushes and curves as physics collision, against the engine's traces
    maps = {}
    materials = set()
    for name, out, expected in results:
        mats = MATLINE.findall(out)
        if len(mats) != len(expected) or not all(m.endswith(" ok") for m in mats):
            print(f"FAIL {name}: materials: {mats}")
            failed = True
        materials.update(mats)
        lines = MAPLINE.findall(out)
        if len(lines) != len(expected):
            print(f"FAIL {name}: {len(lines)} of {len(expected)} map tests")
            failed = True
        for brushes, curves, pieces, skipped, rays, hits, agree, missed, behind, outside, extra, fp, budget in lines:
            brushes, skipped, hits, agree, outside, extra = (int(brushes), int(skipped), int(hits), int(agree),
                                                             int(outside), int(extra))
            maps.setdefault(brushes, {"fps": set(), "stats": set(), "strict": set()})
            maps[brushes]["fps"].add(fp)
            # the cgame has no outside test (-1), so its void hits count as extra: the
            # game's line on the same map is the one judged for extra geometry
            maps[brushes]["stats"].add(f"{curves} curves in {pieces} pieces; {agree} of {hits} hitting rays agree, "
                                       f"{missed} missed, {behind} hit the back of a curve, "
                                       f"{extra + max(outside, 0)} curve hits in the void or extra")
            if outside >= 0:
                maps[brushes]["strict"].add(outside)
            elif extra > 0.01 * hits:
                # the cgame's extras are the void hits; more than a few means
                # geometry where the game's traces don't look (behind a mover)
                print(f"FAIL {name}: map with {brushes} brushes: {extra} of {hits} hitting rays hit "
                      f"geometry that isn't there or in the void (at most 1%)")
                failed = True
                extra = 0
            else:
                extra = 0  # the void hits: judged by the game's line on the same map
            if int(behind) > 0.05 * hits:
                # a slab behind a curve, or a start inside one, is rare: up to 0.6% on
                # the stock maps, 2% on cpm32_b1 with its hollow curved pillars. Many
                # more would mean slabs poking through thin walls into the playable space
                print(f"FAIL {name}: map with {brushes} brushes: {behind} of {hits} hitting rays "
                      f"hit the back of a curve (at most 5%)")
                failed = True
            if budget != "ok":
                print(f"FAIL {name}: map with {brushes} brushes: the map model budget didn't hold")
                failed = True
            if skipped > 0 or extra > 0 or hits < 200 or agree < 0.97 * hits:
                print(f"FAIL {name}: map with {brushes} brushes ({skipped} skipped): {agree} of {hits} hitting rays agree, "
                      f"{missed} missed, {extra} hit geometry that isn't there")
                failed = True
    for brushes, m in sorted(maps.items()):
        fps = m["fps"]
        if len(fps) > 1:
            print(f"FAIL map with {brushes} brushes: runs disagree: {sorted(fps)}")
            failed = True
        elif not m["strict"]:
            print(f"FAIL map with {brushes} brushes: no run from the game module, which can test for the void")
            failed = True
        else:
            print(f"pass map with {brushes} brushes, {'; '.join(sorted(m['stats']))}: no ray hits geometry "
                  f"that isn't there, fingerprint {next(iter(fps))} in every run")

    # one materials line per map, the same in every run
    if len(materials) > len(maps):
        print(f"FAIL materials: runs disagree: {sorted(materials)}")
        failed = True
    else:
        for m in sorted(materials):
            print(f"pass materials: {m}")

    shutil.rmtree(work, ignore_errors=True)
    print("FAILED" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
