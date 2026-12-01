#!/usr/bin/env python3
"""
Skeleton and pose tests for code/skeleton (#47).

Builds tests/skeleton/skel_test.c with code/skeleton/skel.c using gcc and clang
(whichever are installed) at -O0 and -O2, plus one AddressSanitizer and
UndefinedBehaviorSanitizer build. Then, with a generated IQM model (iqm.py):

  1. it loads, with the right joints, parents and animations
  2. poses (single animations, looping and clamped frames, NaN and infinite
     frames, layered blends, joint subtrees, refused arguments) match a
     double-precision reference in iqm.py
  3. damaged files are refused with the right reason
  4. every truncation and thousands of random corruptions load or are refused
     without a memory error (sanitizer build)
  5. every build gives the same bit-for-bit hash over a sweep of poses

    tests/skeleton/run_skeleton_tests.py [--fuzz 20000]

Exit status 0 pass, 1 fail, 2 no compiler.
"""

import argparse
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import iqm  # noqa: E402

SOURCES = [os.path.join(HERE, "skel_test.c"), os.path.join(REPO, "code", "skeleton", "skel.c")]
FLAGS = ["-std=c99", "-Wall", "-Wextra", "-Werror", "-I", os.path.join(REPO, "code", "skeleton")]
# the Makefile's SKEL_CFLAGS, after the engine's own flags
SKEL = ["-fno-fast-math", "-ffp-contract=off"]
SKEL_X86 = SKEL + ["-msse2", "-mfpmath=sse"]
# release flags from the Makefile: MinGW x86-64, and 32-bit x86 (x87 by default)
FAST64 = ["-O2", "-ffast-math"]
X87 = ["-m32", "-O2", "-march=i586", "-mtune=i686", "-ffast-math"]


def compile_(cc, flags, out, check=True):
    r = subprocess.run([cc] + flags + SOURCES + ["-o", out, "-lm"], capture_output=True, text=True)
    if r.returncode and check:
        raise SystemExit(f"{cc} {' '.join(flags)} failed:\n{r.stderr}")
    return r.returncode == 0


def build(cache):
    """(builds that must agree, sanitizer build, control builds without SKEL_CFLAGS)"""
    builds, controls = {}, {}
    for cc in ("gcc", "clang"):
        if not shutil.which(cc):
            continue
        for opt in ("-O0", "-O2"):
            out = os.path.join(cache, f"skel_test_{cc}{opt}")
            compile_(cc, [opt] + FLAGS + SKEL, out)
            builds[f"{cc} {opt}"] = out
    if not builds:
        return None, None, None
    cc = "gcc" if shutil.which("gcc") else "clang"
    out = os.path.join(cache, "skel_test_fast64")
    compile_(cc, FAST64 + FLAGS + SKEL, out)
    builds["x86-64 release (-ffast-math)"] = out
    out = os.path.join(cache, "skel_test_fast64_control")
    compile_(cc, FAST64 + FLAGS, out)
    controls["x86-64 -ffast-math without SKEL_CFLAGS"] = out
    out = os.path.join(cache, "skel_test_x87")
    if compile_(cc, X87 + FLAGS + SKEL_X86, out, check=False):
        builds["32-bit x86 release (i586, -ffast-math)"] = out
        out = os.path.join(cache, "skel_test_x87_control")
        compile_(cc, X87 + FLAGS + ["-ffp-contract=off"], out)
        controls["32-bit x86 x87 without SKEL_CFLAGS"] = out
    else:
        print(f"skip 32-bit x86 build: {cc} -m32 doesn't work here (no multilib)")
    cc = "clang" if shutil.which("clang") else "gcc"
    asan = os.path.join(cache, "skel_test_asan")
    compile_(cc, ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"] + FLAGS + SKEL, asan)
    builds["sanitizers"] = asan
    return builds, asan, controls


def run(exe, *args, stdin=None):
    r = subprocess.run([exe] + list(args), input=stdin, capture_output=True, text=True, timeout=600)
    return r.returncode, r.stdout, r.stderr


def pose_cases(m):
    nan, inf = float("nan"), float("inf")
    frames = [-1.5, 0.0, 0.25, 0.5, 1.0, 2.5, 3.0, 3.9, 4.0, 5.5, 7.3, 11.99, 100.0, -100.0, nan, inf, -inf,
              -1e-9, 2147483648.0, -3e9, 2.70587814e16, 1e30, -3.4e38]
    cases = [[]]
    for a in range(-1, len(m.anims)):
        for f in frames:
            cases.append([(a, f, 1.0, -1)])
    cases += [
        [(1, 2.5, 1.0, -1), (0, 1.3, 0.5, 2)],
        [(0, 1.0, 0.0, 1)],                          # first layer's subtree only, base elsewhere
        [(0, 1.0, 0.3, 3)],                          # its weight is ignored
        [(1, 6.2, 1.0, -1), (0, 2.75, 0.0, -1)],     # weight 0: no effect
        [(1, 6.2, 1.0, -1), (0, 2.75, nan, -1)],
        [(1, 6.2, 1.0, -1), (0, 2.75, -1.0, -1)],
        [(1, 6.2, 1.0, -1), (0, 2.75, 1.5, 1)],      # clamped to 1: a replace
        [(1, 6.2, 1.0, -1), (0, 2.75, 1.0, 0)],
        [(-1, 5.5, 1.0, -1), (2, 0.0, 0.25, 2), (0, 3.6, 0.75, 5)],
        [(0, 0.5, 1.0, -1)] * 8,
        # refused
        [(len(m.anims), 0.0, 1.0, -1)],
        [(-2, 0.0, 1.0, -1)],
        [(0, 0.0, 1.0, len(m.joints))],
        [(0, 0.0, 1.0, -1), (0, 0.0, 0.5, -2)],
    ]
    return cases


def check_poses(exe, path, m, label):
    cases = pose_cases(m)
    lines = [f"{len(c)} " + " ".join(f"{a} {f!r} {w!r} {r}" for a, f, w, r in c) for c in cases]
    code, out, err = run(exe, "pose", path, stdin="\n".join(lines) + "\n")
    got = out.splitlines()
    if code or len(got) != len(cases):
        print(f"FAIL {label}: pose run gave {len(got)} of {len(cases)} lines (exit {code}) {err.strip()}")
        return False
    worst, bad = 0.0, 0
    for case, line in zip(cases, got):
        layers = [(a, iqm.f32(f), iqm.f32(w), r) for a, f, w, r in case]
        ref = iqm.reference_pose(m, layers)
        if ref is None or line == "refused":
            if (ref is None) != (line == "refused"):
                print(f"FAIL {label}: {case}: engine {'refused' if line == 'refused' else 'posed'}, reference "
                      f"{'refuses' if ref is None else 'poses'}")
                bad += 1
            continue
        mats = iqm.model_space(m, ref)
        values = [float(v) for v in line.split()]
        expected = [v for mat in mats for v in mat]
        if len(values) != len(expected):
            print(f"FAIL {label}: {case}: {len(values)} values, expected {len(expected)}")
            bad += 1
            continue
        for v, e in zip(values, expected):
            err_ = abs(v - e) / (1.0 + abs(e))
            worst = max(worst, err_)
            if not err_ < 2e-5:
                print(f"FAIL {label}: {case}: {v} vs reference {e}")
                bad += 1
                break
    if not bad:
        print(f"pass {label}: {len(cases)} poses match the reference (worst relative error {worst:.1e})")
    return not bad


def damaged(good):
    """(name, bytes, expected error) for files that must be refused"""
    h = lambda b, field, v: b[:16 + 4 * field] + struct.pack("<I", v) + b[20 + 4 * field:]  # noqa: E731
    F = {name: i for i, name in enumerate([
        "version", "filesize", "flags", "num_text", "ofs_text", "num_meshes", "ofs_meshes", "num_vertexarrays",
        "num_vertexes", "ofs_vertexarrays", "num_triangles", "ofs_triangles", "ofs_adjacency", "num_joints",
        "ofs_joints", "num_poses", "ofs_poses", "num_anims", "ofs_anims", "num_frames", "num_framechannels",
        "ofs_frames", "ofs_bounds", "num_comment", "ofs_comment", "num_extensions", "ofs_extensions"])}
    get = lambda field: struct.unpack_from("<I", good, 16 + 4 * field)[0]  # noqa: E731
    ofs_joints = get(F["ofs_joints"])
    out = [
        ("short", good[:100], "too short"),
        ("magic", b"X" + good[1:], "not an IQM file"),
        ("version", h(good, F["version"], 1), "not IQM version 2"),
        ("filesize", h(good, F["filesize"], len(good) + 1), "file size"),
        ("truncated", good[:-1], "file size"),
        ("no joints", h(good, F["num_joints"], 0), "no joints"),
        ("joints", h(good, F["num_joints"], 129), "too many joints"),
        ("joints outside", h(good, F["ofs_joints"], len(good) - 10), "outside the file"),
        ("poses count", h(good, F["num_poses"], 3), "poses and joints differ"),
        ("channels", h(good, F["num_framechannels"], get(F["num_framechannels"]) + 1), "frame channels"),
        ("frames outside", h(good, F["num_frames"], 5000), "frames outside the file"),
        ("text unterminated", h(good, F["num_text"], 3), "bad joint name"),
    ]
    # joint 2 names joint 5 as its parent; joint 0 names itself
    j2 = ofs_joints + 2 * iqm.JOINT + 4
    out.append(("forward parent", good[:j2] + struct.pack("<i", 5) + good[j2 + 4:], "parent"))
    out.append(("self parent", good[:ofs_joints + 4] + struct.pack("<i", 0) + good[ofs_joints + 8:], "parent"))
    # animation 1 runs past the last frame
    a1 = get(F["ofs_anims"]) + iqm.ANIM + 8
    out.append(("anim frames", good[:a1] + struct.pack("<I", 10) + good[a1 + 4:], "outside the frame list"))
    return out


def good_bytes(path):
    with open(path, "rb") as f:
        return f.read()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--fuzz", type=int, default=20000, help="random corruptions to try")
    args = ap.parse_args()

    cache = os.path.expanduser("~/.cache/quake3e-tests/skeleton")
    os.makedirs(cache, exist_ok=True)
    builds, asan, controls = build(cache)
    if not builds:
        print("No gcc or clang.", file=sys.stderr)
        return 2

    work = tempfile.mkdtemp(prefix="q3skel-")
    model = iqm.test_model()
    path = os.path.join(work, "test.iqm")
    with open(path, "wb") as f:
        f.write(iqm.write_iqm(model))
    base = iqm.base_only_model()
    base_path = os.path.join(work, "base.iqm")
    with open(base_path, "wb") as f:
        f.write(iqm.write_iqm(base))

    failed = False
    exe = builds["sanitizers"]

    # 1. loading
    _, out, _ = run(exe, "load", path)
    want = f"ok joints {len(model.joints)} frames {len(model.frames)} anims {len(model.anims)}"
    _, out2, _ = run(exe, "load", base_path)
    want2 = f"ok joints {len(base.joints)} frames 0 anims 0"
    out, out2 = out.split(" bytes")[0], out2.split(" bytes")[0]
    _, info, _ = run(exe, "info", path)
    want_info = [f"joint {i} {n} {p}" for i, (n, p, _) in enumerate(model.joints)]
    want_info += [f"anim {i} {n} {a} {c} {r:g} {int(l)}" for i, (n, a, c, r, l) in enumerate(model.anims)]
    want_info += [f"lookup tag_weapon 3 nothing -1"]
    if out.strip() != want or out2.strip() != want2 or info.splitlines() != want_info:
        print(f"FAIL load: {out.strip()!r} / {out2.strip()!r}\n{info}")
        failed = True
    else:
        print(f"pass load: {want}; base-pose-only model loads; names, parents and animations right")

    # long names are cut to 63 characters, as the engine keeps them
    long_ = iqm.long_name_model()
    long_path = os.path.join(work, "long.iqm")
    with open(long_path, "wb") as f:
        f.write(iqm.write_iqm(long_))
    _, info, _ = run(exe, "info", long_path)
    if f"joint 3 {long_.joints[3][0][:63]} 2" not in info.splitlines() or \
            not any(l.startswith(f"anim 1 {long_.anims[1][0][:63]} ") for l in info.splitlines()):
        print(f"FAIL long names: {info}")
        failed = True
    else:
        print("pass long joint and animation names load, cut to 63 characters")

    # memory in proportion to the file: frames are kept quantised, not decoded
    empty = iqm.empty_frames_iqm()
    empty_path = os.path.join(work, "empty.iqm")
    with open(empty_path, "wb") as f:
        f.write(empty)
    code, out, _ = run(exe, "load", empty_path)
    used = int(out.split("bytes")[1]) if code == 0 and "bytes" in out else None
    if used is None or used > 64 * 1024:
        print(f"FAIL memory: a {len(empty)} byte file with 128 joints and 8192 frames: {out.strip()}")
        failed = True
    else:
        _, out, _ = run(exe, "load", path)
        print(f"pass memory: a {len(empty)} byte file declaring 128 joints x 8192 frames takes {used} bytes; "
              f"the test model's {len(good_bytes(path))} bytes take {out.split('bytes')[1].strip()}")

    # 2. poses against the reference, in every build
    for label, b in builds.items():
        failed |= not check_poses(b, path, model, f"poses ({label})")
    failed |= not check_poses(exe, base_path, base, "base-pose-only model")

    # 3. damaged files
    with open(path, "rb") as f:
        good = f.read()
    bad = 0
    cases = damaged(good)
    for name, data, reason in cases:
        p = os.path.join(work, "damaged.iqm")
        with open(p, "wb") as f:
            f.write(data)
        code, out, err = run(exe, "load", p)
        if code != 1 or reason not in out:
            print(f"FAIL damaged file '{name}': {out.strip()} {err.strip()} (wanted error containing '{reason}')")
            bad += 1
    if bad:
        failed = True
    else:
        print(f"pass damaged files: {len(cases)} refused with the right reason")

    # 4. fuzzing under the sanitizers
    code, out, err = run(exe, "fuzz", path, str(args.fuzz), "47")
    if code or not out.startswith("fuzz"):
        print(f"FAIL fuzz: exit {code}\n{err[-3000:]}")
        failed = True
    else:
        print(f"pass {out.strip()}: no memory errors")

    # 5. the same poses in every build
    hashes = {}
    for label, b in builds.items():
        code, out, _ = run(b, "hash", path)
        hashes[label] = out.strip()
    if len(set(hashes.values())) != 1:
        print("FAIL builds disagree:\n" + "\n".join(f"  {k}: {v}" for k, v in hashes.items()))
        failed = True
    else:
        print(f"pass all {len(hashes)} builds ({', '.join(hashes)}) give {next(iter(hashes.values()))}")
    # without SKEL_CFLAGS the release builds give other bits: the check can tell
    same = next(iter(hashes.values()))
    for label, b in controls.items():
        _, out, _ = run(b, "hash", path)
        print(f"     control, {label}: {out.strip()}" + (" (differs, as expected)" if out.strip() != same else
                                                       " (same: this control shows nothing here)"))

    shutil.rmtree(work, ignore_errors=True)
    print("FAILED" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
