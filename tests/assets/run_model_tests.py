#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Model cooker tests (#144): our own glTF test models (tests/assets/content/models,
written by make_test_models.py) cooked by tools/assets/cook_model.py.

    python3 tests/assets/run_model_tests.py
    python3 tests/assets/run_model_tests.py --only skeleton
    python3 tests/assets/run_model_tests.py --update-golden

Groups:
  cook      cooks kqprop to IQM and MD3 and kqrig to IQM, twice, into two
            folders; the two cooks must be byte-identical and match this
            build's goldens in tests/assets/golden.json (key: <os>-<arch>,
            entry "models"). The MD3's tags, read back from the file, must be
            where the glTF file's tag_* nodes are.
  skeleton  builds tests/skeleton/skel_test.c with code/skeleton/skel.c and
            loads the cooked kqrig.iqm: its joints, parents and animations
            (names, frame counts, rate, looping) must be the glTF file's, and
            every frame of every animation, posed by code/skeleton, must give
            each joint's model-space matrix as this script works it out from
            the glTF file directly (its own reader, not the cooker's), within
            1e-3 for the rotation and 0.02 units for the position.
  load      cooks the test map kqmodel1 (three func_statics showing kqprop.iqm,
            kqrig.iqm and kqprop.md3 in a row in front of the spawn point) and
            loads it in the client with each renderer, headless, with no
            sound. The renderer must load each model without a warning, and
            the screenshot must show the three in their places: a red panel
            left and right and a green strip in the middle, centred, as tall
            as the panels. One-sided shaders mean a wrong triangle winding
            draws nothing. A control run without the models installed must
            show no red or green at all.

load needs the engine (make release), the pinned map tools
(tools/assets/build_maptools.py) and the retail data (--basepath, default
~/Downloads/q3a) for the game code; nothing from it is copied into the repo.

Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import base64
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tools", "assets"))
sys.path.insert(0, HERE)
import cook_map  # noqa: E402
import cook_model  # noqa: E402
import run_asset_tests as harness  # noqa: E402

MODELS = os.path.join(HERE, "content", "models")
SCALE, FPS = 64.0, 30.0
# (glTF source, output): what the tests cook
COOKS = [("kqprop", "kqprop.iqm"), ("kqprop", "kqprop.md3"), ("kqrig", "kqrig.iqm")]
MAP = "kqmodel1"
ROT_TOL, POS_TOL = 1e-3, 0.02


def cook_all(out):
    os.makedirs(out, exist_ok=True)
    return {name: cook_model.cook(os.path.join(MODELS, src + ".gltf"), os.path.join(out, name), SCALE, FPS)
            for src, name in COOKS}


def test_cook(args, work, results):
    first = cook_all(os.path.join(work, "a"))
    second = cook_all(os.path.join(work, "b", "deeper"))
    identical = first == second
    for name in sorted(first):
        same = first[name] == second[name]
        results.append({"case": f"cook/identical/{name}", "pass": same,
                        "detail": first[name] if same else f"{first[name]} vs {second[name]}"})
    results.append(check_md3_tags(os.path.join(work, "a", "kqprop.md3")))
    key = harness.build_key()
    golden = harness.load_golden()
    if args.update_golden:
        if not identical:
            results.append({"case": "cook/golden", "pass": False, "detail": "two cooks differ; goldens not recorded"})
            return
        golden.setdefault(key, {})["models"] = {"scale": SCALE, "fps": FPS, "files": first}
        with open(harness.GOLDEN, "w", encoding="utf-8") as f:
            json.dump(golden, f, indent=2, sort_keys=True)
            f.write("\n")
        results.append({"case": "cook/golden", "pass": True, "detail": f"recorded {key} models"})
        return
    want = golden.get(key, {}).get("models")
    if want is None:
        results.append({"case": "cook/golden", "pass": False,
                        "detail": f"no model goldens for {key}; record them with --update-golden"})
        return
    for name, digest in sorted(first.items()):
        ok = want["files"].get(name) == digest
        results.append({"case": f"cook/golden/{name}", "pass": ok,
                        "detail": digest if ok else f"{digest}, golden {want['files'].get(name)}"})


def check_md3_tags(path):
    """The MD3's tags, read from the file, against the glTF file's tag_* nodes."""
    with open(path, "rb") as f:
        d = f.read()
    ident, version = struct.unpack_from("<4si", d, 0)
    frames, tags, surfaces = struct.unpack_from("<3i", d, 76)
    ofs_tags = struct.unpack_from("<I", d, 96)[0]
    got = {}
    for i in range(tags):
        name = d[ofs_tags + 112 * i:ofs_tags + 112 * i + 64].split(b"\0")[0].decode()
        got[name] = struct.unpack_from("<12f", d, ofs_tags + 112 * i + 64)
    with open(os.path.join(MODELS, "kqprop.gltf"), encoding="utf-8") as f:
        doc = json.load(f)
    want = {}
    # the test prop's tags hang directly under the scene root node, which doesn't move them
    for n in doc["nodes"]:
        if n.get("name", "").startswith("tag_"):
            t, (x, y, z, w) = n.get("translation", [0, 0, 0]), n.get("rotation", [0, 0, 0, 1])
            r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                 [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                 [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
            perm = [2, 0, 1]  # engine (x, y, z) = glTF (z, x, y)
            origin = [t[perm[i]] * SCALE for i in range(3)]
            axes = [[r[perm[i]][perm[k]] for i in range(3)] for k in range(3)]  # columns: the tag's own axes
            want[n["name"]] = tuple(origin + axes[0] + axes[1] + axes[2])
    ok = ident == b"IDP3" and version == 15 and frames == 1 and surfaces == 1 and set(got) == set(want) and all(
        max(abs(a - b) for a, b in zip(got[k], want[k])) < 1e-5 for k in want)
    return {"case": "cook/md3-tags", "pass": ok,
            "detail": f"{sorted(got)} where the glTF file puts them" if ok else f"MD3 has {got}, the glTF file says {want}"}


# ---------------------------------------------------------------- an independent glTF reference

class Reference:
    """Joint matrices straight from the glTF JSON, in engine space, without the cooker's code."""

    def __init__(self, path):
        with open(path, encoding="utf-8") as f:
            self.d = json.load(f)
        uri = self.d["buffers"][0]["uri"]
        self.buf = base64.b64decode(uri.split(",", 1)[1])
        self.nodes = self.d["nodes"]
        self.parent = {c: i for i, n in enumerate(self.nodes) for c in n.get("children", [])}
        skin = self.d["skins"][0]
        self.joints = skin["joints"]

    def acc(self, i):
        a = self.d["accessors"][i]
        v = self.d["bufferViews"][a["bufferView"]]
        n = {"SCALAR": 1, "VEC3": 3, "VEC4": 4}[a["type"]]
        assert a["componentType"] == 5126 and "byteStride" not in v
        ofs = v.get("byteOffset", 0) + a.get("byteOffset", 0)
        return [struct.unpack_from(f"<{n}f", self.buf, ofs + 4 * n * k) for k in range(a["count"])]

    def length(self, anim):
        return max(self.acc(s["input"])[-1][0] for s in self.d["animations"][anim]["samplers"])

    def local(self, node, anim, t):
        n = self.nodes[node]
        trs = [list(n.get("translation", [0, 0, 0])), list(n.get("rotation", [0, 0, 0, 1])),
               list(n.get("scale", [1, 1, 1]))]
        a = self.d["animations"][anim]
        for ch in a["channels"]:
            if ch["target"]["node"] != node:
                continue
            s = a["samplers"][ch["sampler"]]
            times = [x[0] for x in self.acc(s["input"])]
            vals = self.acc(s["output"])
            k = max(i for i in range(len(times)) if times[i] <= t) if t > times[0] else 0
            if k >= len(times) - 1 or s.get("interpolation") == "STEP":
                v = list(vals[min(k, len(vals) - 1)])
            else:
                f = (t - times[k]) / (times[k + 1] - times[k])
                p, q = vals[k], vals[k + 1]
                if ch["target"]["path"] == "rotation":
                    if sum(x * y for x, y in zip(p, q)) < 0:
                        q = [-x for x in q]
                    th = math.acos(min(1.0, sum(x * y for x, y in zip(p, q))))
                    if th < 1e-6:
                        v = list(p)
                    else:
                        v = [(math.sin((1 - f) * th) * x + math.sin(f * th) * y) / math.sin(th) for x, y in zip(p, q)]
                else:
                    v = [x + (y - x) * f for x, y in zip(p, q)]
            trs[{"translation": 0, "rotation": 1, "scale": 2}[ch["target"]["path"]]] = v
        (tx, ty, tz), (x, y, z, w), (sx, sy, sz) = trs
        nq = math.sqrt(x * x + y * y + z * z + w * w)
        x, y, z, w = x / nq, y / nq, z / nq, w / nq
        r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
             [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
             [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
        return [[r[0][0] * sx, r[0][1] * sy, r[0][2] * sz, tx], [r[1][0] * sx, r[1][1] * sy, r[1][2] * sz, ty],
                [r[2][0] * sx, r[2][1] * sy, r[2][2] * sz, tz], [0, 0, 0, 1]]

    def engine_matrix(self, node, anim, t):
        m = self.local(node, anim, t)
        while node in self.parent:
            node = self.parent[node]
            m = mul(self.local(node, anim, t), m)
        # engine space: (x, y, z) -> (z, x, y) * SCALE, so M' = P M P^-1 with the translation scaled
        perm = [2, 0, 1]
        return [[m[perm[i]][perm[j]] for j in range(3)] + [m[perm[i]][3] * SCALE] for i in range(3)]


def mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def build_skel_test(work):
    cc = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
    if not cc:
        return None, "no C compiler"
    exe = os.path.join(work, "skel_test")
    p = subprocess.run([cc, "-std=c99", "-O2", "-I", os.path.join(REPO, "code", "skeleton"),
                        os.path.join(REPO, "tests", "skeleton", "skel_test.c"),
                        os.path.join(REPO, "code", "skeleton", "skel.c"), "-o", exe, "-lm"],
                       capture_output=True, text=True)
    if p.returncode:
        return None, p.stderr.strip()[-300:]
    return exe, None


def test_skeleton(args, work, results):
    os.makedirs(work, exist_ok=True)
    iqm = os.path.join(work, "kqrig.iqm")
    cook_model.cook(os.path.join(MODELS, "kqrig.gltf"), iqm, SCALE, FPS)
    exe, err = build_skel_test(work)
    if not exe:
        results.append({"case": "skeleton", "pass": False, "detail": f"can't build skel_test: {err}"})
        return
    ref = Reference(os.path.join(MODELS, "kqrig.gltf"))
    anims = ref.d.get("animations", [])
    counts = [int(round(ref.length(a) * FPS)) + 1 for a in range(len(anims))]

    info = subprocess.run([exe, "info", iqm], capture_output=True, text=True).stdout.split("\n")
    want = []
    order = list(ref.joints)  # the test rig's skin lists parents before children, as the cooker orders them
    for i, n in enumerate(order):
        p = ref.parent.get(n)
        want.append(f"joint {i} {ref.nodes[n]['name']} {order.index(p) if p in order else -1}")
    first = 0
    for a, anim in enumerate(anims):
        loop = 1 if (anim.get("extras") or {}).get("loop") else 0
        want.append(f"anim {a} {anim['name']} {first} {counts[a]} {FPS:g} {loop}")
        first += counts[a]
    got = [l for l in info if l.startswith(("joint ", "anim "))]
    results.append({"case": "skeleton/joints", "pass": got == want,
                    "detail": f"{len(order)} joints, {len(anims)} animations" if got == want
                    else f"skel_test info gave {got}, the glTF file says {want}"})

    lines = []
    for a in range(len(anims)):
        for k in range(counts[a]):
            lines.append(f"1 {a} {k} 1 -1")
    p = subprocess.run([exe, "pose", iqm], input="\n".join(lines) + "\n", capture_output=True, text=True)
    out = p.stdout.strip().split("\n")
    if p.returncode or len(out) != len(lines):
        results.append({"case": "skeleton/poses", "pass": False, "detail": f"skel_test pose: {p.stderr or out[:2]}"})
        return
    worst = {"rotation": (0.0, ""), "position": (0.0, "")}
    row = 0
    for a in range(len(anims)):
        for k in range(counts[a]):
            vals = [float(x) for x in out[row].split()]
            row += 1
            if len(vals) != 12 * len(order):
                results.append({"case": "skeleton/poses", "pass": False, "detail": f"bad pose line {out[row - 1]!r}"})
                return
            t = min(k / FPS, ref.length(a))
            for j, n in enumerate(order):
                m = ref.engine_matrix(n, a, t)
                for r in range(3):
                    for c in range(4):
                        e = abs(vals[12 * j + 4 * r + c] - m[r][c])
                        kind = "position" if c == 3 else "rotation"
                        if e > worst[kind][0]:
                            worst[kind] = (e, f"{anims[a]['name']} frame {k} joint {j}")
    ok = worst["rotation"][0] <= ROT_TOL and worst["position"][0] <= POS_TOL
    results.append({"case": "skeleton/poses", "pass": ok,
                    "detail": f"{len(lines)} frames; worst rotation error {worst['rotation'][0]:.2g} "
                    f"({worst['rotation'][1]}), position {worst['position'][0]:.2g} units ({worst['position'][1]})"})


# ---------------------------------------------------------------- the engine draws them

RED, GREEN = "red", "green"


def colour_boxes(path):
    """{(colour, side): [count, xmin, xmax, ymin, ymax]} of pure red and green pixels, y from the top.

    Only the middle band of the screen counts (the console's notify lines are at the top), and each
    colour is split into the left and right halves."""
    with open(path, "rb") as f:
        top_down = f.read(18)[17] & 0x20
    w, h, rgb = harness.read_tga(path)
    boxes = {}
    for y in range(h):
        for x in range(w):
            i = 3 * (y * w + x)
            b, g, r = rgb[i], rgb[i + 1], rgb[i + 2]
            k = RED if r > 200 and g < 60 and b < 60 else GREEN if g > 200 and r < 60 and b < 60 else None
            if k is None:
                continue
            yy = y if top_down else h - 1 - y
            if not 0.2 * h <= yy <= 0.8 * h:
                continue
            region = (k, 0 if x < w // 2 else 1)
            c = boxes.setdefault(region, [0, w, 0, h, 0])
            c[0] += 1
            c[1], c[2], c[3], c[4] = min(c[1], x), max(c[2], x), min(c[3], yy), max(c[4], yy)
    return w, h, boxes


MODEL_PIXELS = 500  # each model covers thousands; a missing model's axis marker, about a hundred


def merge(a, b):
    if not a or not b:
        return a or b
    return [a[0] + b[0], min(a[1], b[1]), max(a[2], b[2]), min(a[3], b[3]), max(a[4], b[4])]


def check_layout(w, h, boxes):
    """Problems with the three models' places on screen (red left and right, green in the middle)."""
    problems = []
    left, right = boxes.get((RED, 0)), boxes.get((RED, 1))
    mid = merge(boxes.get((GREEN, 0)), boxes.get((GREEN, 1)))
    for name, box in (("left red panel (kqprop.iqm)", left), ("green strip (kqrig.iqm)", mid),
                      ("right red panel (kqprop.md3)", right)):
        if not box or box[0] < MODEL_PIXELS:
            problems.append(f"no {name}")
    if problems:
        return problems
    centre = (mid[1] + mid[2]) / 2
    if abs(centre - w / 2) > 0.02 * w:
        problems.append(f"the strip is centred at x {centre:.0f}, not {w / 2:.0f}")
    if abs((left[1] + right[2]) / 2 - w / 2) > 0.02 * w:
        problems.append("the panels aren't placed symmetrically")
    ph, sh = left[4] - left[3], mid[4] - mid[3]
    if not 0.9 < sh / ph < 1.15:
        problems.append(f"the strip is {sh} pixels tall, the panels {ph}")
    if abs(left[4] - right[4]) > 3 or abs((left[2] - left[1]) - (right[2] - right[1])) > 3:
        problems.append("the IQM and MD3 panels differ in size")
    return problems


def stage(args, work, name, cooked, models):
    home = os.path.join(work, name)
    base = os.path.join(home, "baseq3")
    os.makedirs(os.path.join(base, "maps"))
    os.makedirs(os.path.join(base, "scripts"))
    for ext in (".bsp", ".aas"):
        shutil.copy(os.path.join(cooked, "maps", MAP + ext), os.path.join(base, "maps"))
    for f in os.listdir(os.path.join(HERE, "content", "baseq3", "scripts")):
        if f.endswith(".shader"):
            shutil.copy(os.path.join(HERE, "content", "baseq3", "scripts", f), os.path.join(base, "scripts"))
    if models:
        os.makedirs(os.path.join(base, "models", "kqmodel"))
        for f in os.listdir(models):
            shutil.copy(os.path.join(models, f), os.path.join(base, "models", "kqmodel"))
    with open(os.path.join(base, "kqshot.cfg"), "w", encoding="utf-8") as f:
        f.write(f"wait 100\nwait 100\nwait 100\nscreenshot {MAP}\nwait 10\nquit\n")
    return home


def test_load(args, work, results):
    engine = harness.find_engine(dedicated=False)
    if not engine:
        results.append({"case": "load", "pass": False, "detail": "no client build; run make release"})
        return
    os.makedirs(work, exist_ok=True)
    cooked = os.path.join(work, "map")
    cook_map.cook(os.path.join(HERE, "content"), MAP, cooked, args.tools)
    models = os.path.join(work, "models")
    cook_all(models)
    runs = [(r, True) for r in args.renderers.split(",")] + [(args.renderers.split(",")[0], False)]
    for renderer, with_models in runs:
        case = f"load/{renderer}" + ("" if with_models else "/control")
        if renderer not in harness.RENDERER_LINES:
            results.append({"case": case, "pass": False, "detail": "unknown renderer"})
            continue
        home = stage(args, work, case.replace("/", "-"), cooked, models if with_models else None)
        cmd = harness.engine_cmd(args, engine, home) + [
            "+set", "cl_renderer", renderer, "+set", "r_mode", "-1", "+set", "r_customwidth", "640",
            "+set", "r_customheight", "480", "+set", "com_maxfps", "125", "+set", "cg_drawGun", "0",
            "+set", "cg_draw2D", "0", "+map", MAP, "+exec", "kqshot.cfg"]
        env = dict(os.environ, SDL_VIDEODRIVER="offscreen")
        text, timed_out, status = harness.run_engine(cmd, os.path.join(home, "console.log"), args.timeout, env=env,
                                                     stop=lambda line: "ERROR:" in line)
        problems = harness.engine_errors(text)
        if timed_out:
            problems.append(f"timed out after {args.timeout} s")
        elif status != 0:
            problems.append(f"exit status {status}")
        if harness.RENDERER_LINES[renderer] not in text:
            problems.append(f"the {renderer} renderer didn't start")
        if "Sound disabled." not in text:
            problems.append("sound wasn't disabled")
        warnings = [l.strip() for l in text.splitlines() if "kqmodel/" in l and
                    ("WARNING" in l.upper() or "couldn't load" in l or "R_Load" in l)]
        if with_models and warnings:
            problems += warnings[:3]
        entered, wrote = text.find("entered the game"), text.find(f"Wrote screenshots/{MAP}.tga")
        if wrote < 0 or entered < 0 or wrote < entered:
            problems.append("the screenshot wasn't taken after entering the game")
        shot = os.path.join(home, "baseq3", "screenshots", MAP + ".tga")
        detail = ""
        if os.path.isfile(shot) and wrote >= 0:
            w, h, boxes = colour_boxes(shot)
            if with_models:
                problems += check_layout(w, h, boxes)
                detail = "; ".join(f"{k[0]} {['left', 'right'][k[1]]} half {v[2] - v[1] + 1}x{v[4] - v[3] + 1} px"
                                   for k, v in sorted(boxes.items()))
            else:
                if any(v[0] >= MODEL_PIXELS for v in boxes.values()):
                    problems.append(f"red or green areas without the models: {boxes}")
                detail = "no model-sized red or green"
        else:
            problems.append("no screenshot")
        results.append({"case": case, "pass": not problems, "detail": "; ".join(problems) or detail,
                        "log": os.path.join(home, "console.log")})


GROUPS = {"cook": test_cook, "skeleton": test_skeleton, "load": test_load}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--only", choices=sorted(GROUPS), help="run one group")
    ap.add_argument("--tools", default=cook_map.DEFAULT_TOOLS, help="the --prefix given to build_maptools.py (load)")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"),
                    help="retail data, for the game code (load)")
    ap.add_argument("--renderers", default="opengl,vulkan", help="comma-separated, for load")
    ap.add_argument("--timeout", type=int, default=120, help="real seconds allowed per engine run")
    ap.add_argument("--update-golden", action="store_true", help="record this build's model hashes")
    ap.add_argument("--json", help="write the results here")
    ap.add_argument("--keep", action="store_true", help="keep the work folder")
    args = ap.parse_args()
    args.basepath = os.path.abspath(os.path.expanduser(args.basepath))
    if args.only in (None, "load"):
        try:
            cook_map.tool_paths(args.tools)
        except (FileNotFoundError, cook_map.CookError) as e:
            print(f"{e} (needed by load; or run --only cook or skeleton)", file=sys.stderr)
            return 2
        if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
            print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath, or --only cook or skeleton.",
                  file=sys.stderr)
            return 2
        if not harness.find_engine(dedicated=False):
            print("No client build for load; run make release.", file=sys.stderr)
            return 2

    work = tempfile.mkdtemp(prefix="q3models-")
    results = []
    start = time.time()
    try:
        for name in [args.only] if args.only else list(GROUPS):
            try:
                GROUPS[name](args, os.path.join(work, name), results)
            except (cook_model.CookError, cook_map.CookError, OSError, ValueError) as e:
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
            json.dump({"build": harness.build_key(), "results": results}, f, indent=2)
            f.write("\n")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
