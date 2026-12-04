#!/usr/bin/env python3
"""
trap_SkeletonBatch_KQ end to end: runs the skeleton self test (BG_SkeletonSelfTest
in code/game/bg_skeleton.c) inside this repo's QVMs and compares the results.

The test model from iqm.py is installed as models/skeltest/skeltest.iqm. Then:

  - game QVM in a dedicated server, interpreted (vm_game 1) and compiled (2),
    twice, then again after a map change (the module's models are freed and
    loaded again)
  - cgame and game QVMs in a headless client, at both VM levels. The cgame also
    asks the renderer for the same joints with trap_R_LerpTag: at whole frames,
    and placed in the world, they must agree to float precision. Between
    frames the renderer uses slerp and the module nlerp; the test model swings
    joints by up to 130 degrees a frame to make that visible, and the largest
    difference must be the one iqm.py predicts from the two methods

Every run must report setup ok and partial ok, and all runs must give the same
pose hash: on one machine, the server's and the client's modules, interpreted
or compiled, see the same bones. (Across machines, the bits depend on how
skel.c is compiled; run_skeleton_tests.py compares the release builds.)

    make release qvm-pk3
    tests/skeleton/run_qvm_skeleton.py [--basepath ~/Downloads/q3a]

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

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, headless_client  # noqa: E402  (tests/common: every harness starts the engine through it)
sys.path.insert(0, HERE)
import iqm  # noqa: E402

LINE = re.compile(r"skeltest: setup (.*?) partial (\S+) hash ([0-9a-f]{8}) lerptag (none|\d+)"
                  r"(?: frames (\S+) (\S+) between (\S+) (\S+) world (\S+) (\S+))?")
TAG_POSES = (13 * 4 - 3 + 13) * 7   # model-space sweep plus whole frames in the world, 7 joints each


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

    clients = [p for p in glob.glob(os.path.join(REPO, "build", "release-*", "quake3e.*")) if ".ded." not in p]
    ded, pk3 = find("quake3e.ded.*"), find("baseq3/zz-quake3e-game.pk3")
    client = sorted(clients)[-1] if clients else None
    if not ded or not client or not pk3:
        print("Build the engine, client and QVMs first: make release qvm-pk3", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {basepath}; pass --basepath.", file=sys.stderr)
        return 2

    work = tempfile.mkdtemp(prefix="q3skel-")
    home = os.path.join(work, "home")
    os.makedirs(os.path.join(home, "baseq3", "models", "skeltest"))
    shutil.copy(pk3, os.path.join(home, "baseq3"))
    with open(os.path.join(home, "baseq3", "models", "skeltest", "skeltest.iqm"), "wb") as f:
        f.write(iqm.write_iqm(iqm.test_model()))
    with open(os.path.join(home, "baseq3", "ded.cfg"), "w") as f:
        f.write("skeltest\nskeltest\nmap q3dm6\nwait 5\nskeltest\nquit\n")
    with open(os.path.join(home, "baseq3", "client.cfg"), "w") as f:
        f.write("wait 300\ncg_skeltest\nskeltest\nquit\n")

    common = ["+set", "sv_pure", "0"]
    ded_cmd = engine_command(ded, basepath, home) + common
    client_cmd = engine_command(client, basepath, home) + common
    results = []
    for vm in ("1", "2"):
        out = run(ded_cmd + ["+set", "dedicated", "1", "+set", "vm_game", vm,
                             "+map", args.map, "+wait", "5", "+exec", "ded.cfg"], env=engine_env())
        results.append((f"dedicated vm_game {vm}", out, 3, 0))
        if True:
            env, video = headless_client(client, basepath, os.path.join(home, "video-probe"), SDL_AUDIODRIVER="dummy")
            out = run(client_cmd + ["+set", "vm_game", vm, "+set", "vm_cgame", vm, "+set", "vm_ui", "2",
                                    "+set", "r_mode", "-1", "+set", "r_customwidth", "320",
                                    "+set", "r_customheight", "240", "+set", "s_initsound", "0",
                                    "+map", args.map, "+exec", "client.cfg"] + video, env=env)
            results.append((f"client cgame+game vm {vm}", out, 2, 1))

    # between frames the renderer slerps and the module nlerps: the tags must
    # differ by what the reference predicts, no more
    model = iqm.test_model()
    iqm.write_iqm(model)
    gap_pos, gap_axis = iqm.renderer_gap(model, [k / 4 for k in range(13 * 4 - 3) if k % 4])

    failed = False
    hashes = set()
    for name, out, expected, tagged in results:
        lines = LINE.findall(out)
        ok = len(lines) == expected and all(l[0] == "ok" and l[1] == "ok" for l in lines)
        notes = []
        tag_lines = [l for l in lines if l[3] != "none"]
        if len(tag_lines) != tagged:
            ok = False
        for l in tag_lines:
            int_pos, int_axis, frac_pos, frac_axis, world_pos, world_axis = (float(v) for v in l[4:10])
            if int(l[3]) != TAG_POSES or not (int_pos < 1e-3 and int_axis < 1e-5 and world_pos < 1e-3
                                              and world_axis < 1e-5 and abs(frac_pos - gap_pos) < 1e-3
                                              and abs(frac_axis - gap_axis) < 1e-4):
                ok = False
            notes.append(f"renderer tags: {l[3]} joints, whole frames within {max(int_pos, world_pos):.1e} units "
                         f"and {max(int_axis, world_axis):.1e} axis; between frames (slerp vs nlerp) "
                         f"{frac_pos:.3f} units, {frac_axis:.4f} axis (predicted {gap_pos:.3f}, {gap_axis:.4f})")
        for l in lines:
            hashes.add(l[2])
        print(f"{'pass' if ok else 'FAIL'} {name}: {len(lines)} of {expected} self tests"
              + (f", hash {lines[0][2]}" if lines else "") + "".join(f"\n     {n}" for n in notes))
        if not ok:
            failed = True
            print("\n".join(l for l in out.splitlines() if "skeltest" in l.lower() or "rror" in l or "TIMEOUT" in l))

    if len(hashes) > 1:
        print(f"FAIL runs disagree: {sorted(hashes)}")
        failed = True
    elif hashes:
        print(f"pass every run, game and cgame, gives hash {hashes.pop()}")

    shutil.rmtree(work, ignore_errors=True)
    print("FAILED" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
