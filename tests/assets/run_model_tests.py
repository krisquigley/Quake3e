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
  readback  reads the cooked files back the way the engine reads them (this
            script's own IQM and MD3 readers) and compares them with the glTF
            files read by this script's own glTF reader: the prop's positions,
            normals (the MD3's decoded as tr_surface.c does) and winding; a
            mirrored copy of the prop keeping the engine's winding; the rig's
            bind pose, and every frame skinned as RB_IQMSurfaceAnim does
            (byte weights, stopping at the first zero) against glTF skinning
            within 0.15 units, with each frame's bounds.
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
        self.joints = self.d["skins"][0]["joints"] if self.d.get("skins") else []

    def acc(self, i):
        """An accessor of the test models: tightly packed float, unsigned byte or unsigned short."""
        a = self.d["accessors"][i]
        v = self.d["bufferViews"][a["bufferView"]]
        n = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}[a["type"]]
        fmt, size = {5126: ("f", 4), 5121: ("B", 1), 5123: ("H", 2)}[a["componentType"]]
        if "byteStride" in v:
            raise ValueError("the reference reader doesn't take strided accessors")
        ofs = v.get("byteOffset", 0) + a.get("byteOffset", 0)
        return [struct.unpack_from(f"<{n}{fmt}", self.buf, ofs + size * n * k) for k in range(a["count"])]

    def world(self, node, anim=None, t=0.0):
        """The node's glTF-space matrix, at rest or at time t of an animation."""
        m = self.local(node, anim, t)
        while node in self.parent:
            node = self.parent[node]
            m = mul(self.local(node, anim, t), m)
        return m

    def length(self, anim):
        return max(self.acc(s["input"])[-1][0] for s in self.d["animations"][anim]["samplers"])

    def local(self, node, anim, t):
        n = self.nodes[node]
        trs = [list(n.get("translation", [0, 0, 0])), list(n.get("rotation", [0, 0, 0, 1])),
               list(n.get("scale", [1, 1, 1]))]
        a = self.d["animations"][anim] if anim is not None else {"channels": []}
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
        m = self.world(node, anim, t)
        # engine space: (x, y, z) -> (z, x, y) * SCALE, so M' = P M P^-1 with the translation scaled
        perm = [2, 0, 1]
        return [[m[perm[i]][perm[j]] for j in range(3)] + [m[perm[i]][3] * SCALE] for i in range(3)]


def mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def apply(m, p, w=1.0):
    return [m[i][0] * p[0] + m[i][1] * p[1] + m[i][2] * p[2] + m[i][3] * w for i in range(3)]


def to_engine(p, scale=SCALE):
    """A glTF-space point or direction in engine space: (x, y, z) -> (z, x, y) * scale."""
    return [p[2] * scale, p[0] * scale, p[1] * scale]


def unit(v):
    n = math.sqrt(sum(c * c for c in v))
    return [c / n for c in v]


def cross(a, b):
    return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]


def sub(a, b):
    return [x - y for x, y in zip(a, b)]


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def inv_rigid_scaled(m):
    """Inverse of a 3x4 matrix with an invertible 3x3 part (general, by cofactors)."""
    a = [row[:3] for row in m[:3]]
    det = (a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
           + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]))
    inv = [[(a[(j + 1) % 3][(i + 1) % 3] * a[(j + 2) % 3][(i + 2) % 3]
             - a[(j + 1) % 3][(i + 2) % 3] * a[(j + 2) % 3][(i + 1) % 3]) / det for j in range(3)] for i in range(3)]
    t = [m[0][3], m[1][3], m[2][3]]
    return [inv[i] + [-sum(inv[i][k] * t[k] for k in range(3))] for i in range(3)] + [[0, 0, 0, 1]]


def trs_matrix(t, q, s):
    x, y, z, w = unit(q)
    r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
         [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
         [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
    return [[r[i][0] * s[0], r[i][1] * s[1], r[i][2] * s[2], t[i]] for i in range(3)] + [[0, 0, 0, 1]]


# ---------------------------------------------------------------- the cooked files, read back as the engine reads them

def read_iqm(path):
    with open(path, "rb") as f:
        d = f.read()
    h = struct.unpack_from("<27I", d, 16)
    (version, size, flags, n_text, o_text, n_mesh, o_mesh, n_va, n_vert, o_va, n_tri, o_tri, o_adj, n_joint, o_joint,
     n_pose, o_pose, n_anim, o_anim, n_frame, n_chan, o_frame, o_bounds) = h[:23]
    if d[:16] != b"INTERQUAKEMODEL\0" or version != 2 or size != len(d):
        raise ValueError(f"{path}: bad IQM header")
    text = lambda o: d[o_text + o:d.index(b"\0", o_text + o)].decode()
    arrays = {}
    for k in range(n_va):
        kind, _, fmt, width, ofs = struct.unpack_from("<5I", d, o_va + 20 * k)
        code = {7: "f", 1: "B"}[fmt]
        arrays[kind] = [struct.unpack_from(f"<{width}{code}", d, ofs + (4 if code == "f" else 1) * width * v)
                        for v in range(n_vert)]
    meshes = [struct.unpack_from("<6I", d, o_mesh + 24 * k) for k in range(n_mesh)]
    tris = [struct.unpack_from("<3I", d, o_tri + 12 * k) for k in range(n_tri)]
    joints = [struct.unpack_from("<Ii10f", d, o_joint + 48 * k) for k in range(n_joint)]
    poses = [struct.unpack_from("<iI10f10f", d, o_pose + 88 * k) for k in range(n_pose)]
    anims = [struct.unpack_from("<3IfI", d, o_anim + 20 * k) for k in range(n_anim)]
    frames = []
    ofs = o_frame
    for f in range(n_frame):
        frame = []
        for parent, mask, *rest in poses:
            offs, scales = rest[:10], rest[10:]
            vals = []
            for c in range(10):
                v = offs[c]
                if mask & (1 << c):
                    v += struct.unpack_from("<H", d, ofs)[0] * scales[c]
                    ofs += 2
                vals.append(v)
            frame.append(vals)
        frames.append(frame)
    bounds = [struct.unpack_from("<8f", d, o_bounds + 32 * k) for k in range(n_frame)] if o_bounds else []
    return {"arrays": arrays, "meshes": [(text(m[0]), text(m[1])) + m[2:] for m in meshes], "tris": tris,
            "joints": [(text(j[0]), j[1], j[2:5], j[5:9], j[9:12]) for j in joints], "frames": frames,
            "anims": [(text(a[0]),) + a[1:] for a in anims], "bounds": bounds}


def iqm_skinned(iqm, frame):
    """Every vertex posed at a frame, as the renderer skins it (frame None: the bind pose)."""
    parents = [j[1] for j in iqm["joints"]]

    def model(locals_):
        out = []
        for j, m in enumerate(locals_):
            out.append(m if parents[j] < 0 else mul(out[parents[j]], m))
        return out
    bind = model([trs_matrix(t, q, s) for _, _, t, q, s in iqm["joints"]])
    if frame is None:
        return [list(p) for p in iqm["arrays"][0]]
    pose = model([trs_matrix(v[0:3], v[3:7], v[7:10]) for v in iqm["frames"][frame]])
    skin = [mul(pose[j], inv_rigid_scaled(bind[j])) for j in range(len(bind))]
    out = []
    for p, js, ws in zip(iqm["arrays"][0], iqm["arrays"][4], iqm["arrays"][5]):
        acc = [0.0, 0.0, 0.0]
        for j, w in zip(js, ws):
            if w <= 0:
                break  # as RB_IQMSurfaceAnim: the first zero weight ends the list
            q = apply(skin[j], p)
            acc = [a + c * w / 255.0 for a, c in zip(acc, q)]
        out.append(acc)
    return out


def read_md3(path):
    with open(path, "rb") as f:
        d = f.read()
    n_surf = struct.unpack_from("<i", d, 84)[0]
    ofs = struct.unpack_from("<I", d, 100)[0]
    surfaces = []
    for _ in range(n_surf):
        n_vert, n_tri, o_tri, o_shader, o_st, o_xyz, o_end = struct.unpack_from("<2i5I", d, ofs + 80)
        tris = [struct.unpack_from("<3i", d, ofs + o_tri + 12 * k) for k in range(n_tri)]
        pos, nrm = [], []
        for v in range(n_vert):
            x, y, z, n = struct.unpack_from("<3hH", d, ofs + o_xyz + 8 * v)
            pos.append([x / 64.0, y / 64.0, z / 64.0])
            # tr_surface.c: high byte the angle around Z, low byte the angle from +Z
            a, b = (n >> 8) * 2 * math.pi / 256, (n & 255) * 2 * math.pi / 256
            nrm.append([math.cos(a) * math.sin(b), math.sin(a) * math.sin(b), math.cos(b)])
        surfaces.append({"pos": pos, "nrm": nrm, "tris": tris})
        ofs += o_end
    return surfaces


def gltf_vertices(ref, mesh_node, anim=None, t=0.0):
    """(positions, normals) of a mesh node's first primitive in engine space, skinned as glTF says."""
    prim = ref.d["meshes"][ref.nodes[mesh_node]["mesh"]]["primitives"][0]
    at = prim["attributes"]
    pos, nrm = ref.acc(at["POSITION"]), ref.acc(at["NORMAL"])
    if "skin" not in ref.nodes[mesh_node]:
        m = ref.world(mesh_node, anim, t)
        lin = inv_rigid_scaled(m)
        return ([to_engine(apply(m, p)) for p in pos],
                [unit(to_engine([sum(lin[k][i] * n[k] for k in range(3)) for i in range(3)], 1)) for n in nrm])
    skin = ref.d["skins"][ref.nodes[mesh_node]["skin"]]
    ibm = [[[v[c * 4 + r] for c in range(4)] for r in range(4)] for v in ref.acc(skin["inverseBindMatrices"])]
    mats = [mul(ref.world(n, anim, t), ibm[k]) for k, n in enumerate(skin["joints"])]
    out = []
    for p, js, ws in zip(pos, ref.acc(at["JOINTS_0"]), ref.acc(at["WEIGHTS_0"])):
        acc = [0.0, 0.0, 0.0]
        for j, w in zip(js, ws):
            acc = [a + c * w for a, c in zip(acc, apply(mats[j], p))]
        out.append(to_engine(acc))
    return out, [unit(to_engine(n, 1)) for n in nrm]


def winding_signs(pos, nrm, tris):
    """For each triangle, the sign of its geometric normal (in the file's order) against its vertex normal."""
    return {1 if dot(cross(sub(pos[b], pos[a]), sub(pos[c], pos[a])), nrm[a]) > 0 else -1 for a, b, c in tris}


# the engine's front faces: the order the load check shows drawn with one-sided shaders
FRONT = -1


def frame_count(ref, a):
    """Frames the cooker should make: a looping animation leaves out its end, which is its start."""
    n = int(round(ref.length(a) * FPS))
    return max(1, n) if (ref.d["animations"][a].get("extras") or {}).get("loop") else n + 1


def worst(a, b):
    return max(abs(x - y) for p, q in zip(a, b) for x, y in zip(p, q))


def test_readback(args, work, results):
    """The cooked files' vertex data, read back as the engine reads it, against the glTF files."""
    os.makedirs(work, exist_ok=True)
    cook_all(work)
    prop = Reference(os.path.join(MODELS, "kqprop.gltf"))
    panel = next(i for i, n in enumerate(prop.nodes) if "mesh" in n)
    want_pos, want_nrm = gltf_vertices(prop, panel)

    iqm = read_iqm(os.path.join(work, "kqprop.iqm"))
    pos, nrm = [list(p) for p in iqm["arrays"][0]], [list(n) for n in iqm["arrays"][2]]
    e_pos, e_nrm, signs = worst(pos, want_pos), worst(nrm, want_nrm), winding_signs(pos, nrm, iqm["tris"])
    ok = e_pos < 1e-4 and e_nrm < 1e-5 and signs == {FRONT}
    results.append({"case": "readback/kqprop.iqm", "pass": ok,
                    "detail": f"positions within {e_pos:.2g}, normals {e_nrm:.2g}, winding {signs}"})

    md3 = read_md3(os.path.join(work, "kqprop.md3"))[0]
    e_pos, e_nrm = worst(md3["pos"], want_pos), worst(md3["nrm"], want_nrm)
    signs = winding_signs(md3["pos"], md3["nrm"], md3["tris"])
    ok = e_pos <= 1 / 128 + 1e-6 and e_nrm < 0.03 and signs == {FRONT}
    results.append({"case": "readback/kqprop.md3", "pass": ok,
                    "detail": f"positions within {e_pos:.2g}, normals (decoded as tr_surface.c does) {e_nrm:.2g}, "
                              f"winding {signs}"})

    # a mirrored copy of the prop: its fronts must still be the engine's
    with open(os.path.join(MODELS, "kqprop.gltf"), encoding="utf-8") as f:
        doc = json.load(f)
    doc["nodes"][panel]["scale"] = [-1.0, 1.0, 1.0]
    mirror = os.path.join(work, "mirror.gltf")
    with open(mirror, "w", encoding="utf-8") as f:
        json.dump(doc, f)
    cook_model.cook(mirror, os.path.join(work, "mirror.iqm"), SCALE, FPS)
    m = read_iqm(os.path.join(work, "mirror.iqm"))
    signs = winding_signs([list(p) for p in m["arrays"][0]], m["arrays"][2], m["tris"])
    results.append({"case": "readback/mirrored", "pass": signs == {FRONT},
                    "detail": f"a panel with scale -1 keeps the engine's winding: {signs}"})

    rig = Reference(os.path.join(MODELS, "kqrig.gltf"))
    strip = next(i for i, n in enumerate(rig.nodes) if "mesh" in n)
    iqm = read_iqm(os.path.join(work, "kqrig.iqm"))
    rest_pos, rest_nrm = gltf_vertices(rig, strip)
    bind = [list(p) for p in iqm["arrays"][0]]
    problems = []
    if worst(bind, rest_pos) > 1e-4 or worst(iqm["arrays"][2], rest_nrm) > 1e-5:
        problems.append("the bind-pose vertices or normals aren't the glTF file's")
    signs = winding_signs(bind, iqm["arrays"][2], iqm["tris"])
    if signs != {FRONT}:
        problems.append(f"winding {signs}")
    e_skin = e_box = 0.0
    for a, (name, first, count, rate, loop) in enumerate(iqm["anims"]):
        if count != frame_count(rig, a):
            problems.append(f"{name} has {count} frames, not {frame_count(rig, a)}")
        for k in range(count):
            got = iqm_skinned(iqm, first + k)
            want, _ = gltf_vertices(rig, strip, a, min(k / FPS, rig.length(a)))
            e_skin = max(e_skin, worst(got, want))
            b = iqm["bounds"][first + k]
            lo = [min(p[i] for p in got) for i in range(3)]
            hi = [max(p[i] for p in got) for i in range(3)]
            e_box = max(e_box, worst([b[0:3], b[3:6]], [lo, hi]))
    # weights are bytes: a vertex 60 units from its joints can move about 60 * 0.5 / 255 = 0.12
    if e_skin > 0.15:
        problems.append(f"skinned vertices off by {e_skin:.3g} units")
    if e_box > 0.15:
        problems.append(f"bounds off by {e_box:.3g} units")
    results.append({"case": "readback/kqrig.iqm", "pass": not problems,
                    "detail": "; ".join(problems) or
                    f"bind pose as the glTF file; {sum(a[2] for a in iqm['anims'])} frames skinned as the renderer "
                    f"does within {e_skin:.2g} units of glTF skinning; bounds within {e_box:.2g}; winding {signs}"})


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
    counts = [frame_count(ref, a) for a in range(len(anims))]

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
        env, video = harness.headless_client(args, engine, os.path.join(work, "video-probe"))
        text, timed_out, status = harness.run_engine(cmd + video, os.path.join(home, "console.log"), args.timeout, env=env,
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


GROUPS = {"cook": test_cook, "readback": test_readback, "skeleton": test_skeleton, "load": test_load}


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
            except (cook_model.CookError, cook_map.CookError, OSError, ValueError, KeyError, struct.error) as e:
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
