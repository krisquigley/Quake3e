#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Writes the glTF test models for the model cooker (#144) into
tests/assets/content/models/. They are our own, made here from numbers:

  kqprop.gltf  static: a one-sided square panel facing glTF -Z (the engine's
               -X, towards a viewer in front of it), on a node with its own
               transform, and an empty node tag_top above it.
  kqrig.gltf   skinned: a one-sided strip, 0.5 x 1 m, of three segments,
               skinned to a chain of three joints (base, mid, tip) that hang
               under an Armature node with its own translation and rotation.
               Vertices between segments blend two joints. Two animations:
               "bend" (looping, 1 s, linear) bends mid and tip sideways and
               back; "rise" (not looping, 1 s, step and linear, with a step
               key on a frame's time) lifts and scales the base. The top
               row's weights come after a zero weight.

    python3 tests/assets/make_test_models.py     # rewrites the two files

The files are committed; run this only to change them.
"""

import base64
import json
import math
import os
import struct

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "content", "models")


def quat(axis, degrees):
    n = math.sqrt(sum(a * a for a in axis))
    s = math.sin(math.radians(degrees) / 2) / n
    return [axis[0] * s, axis[1] * s, axis[2] * s, math.cos(math.radians(degrees) / 2)]


class Builder:
    def __init__(self):
        self.data = bytearray()
        self.views, self.accessors = [], []

    def add(self, fmt, rows, kind, ctype, target=None, minmax=False):
        while len(self.data) % 4:
            self.data.append(0)
        start = len(self.data)
        for r in rows:
            self.data += struct.pack("<" + fmt, *r)
        view = {"buffer": 0, "byteOffset": start, "byteLength": len(self.data) - start}
        if target:
            view["target"] = target
        self.views.append(view)
        acc = {"bufferView": len(self.views) - 1, "componentType": ctype, "count": len(rows), "type": kind}
        if minmax:
            acc["min"] = [min(r[i] for r in rows) for i in range(len(rows[0]))]
            acc["max"] = [max(r[i] for r in rows) for i in range(len(rows[0]))]
        self.accessors.append(acc)
        return len(self.accessors) - 1

    def doc(self, **parts):
        d = {"asset": {"version": "2.0", "generator": "tests/assets/make_test_models.py"},
             "buffers": [{"byteLength": len(self.data),
                          "uri": "data:application/octet-stream;base64," + base64.b64encode(bytes(self.data)).decode()}],
             "bufferViews": self.views, "accessors": self.accessors}
        d.update(parts)
        return d


FLOAT, UBYTE, USHORT = 5126, 5121, 5123
ARRAY, ELEMENTS = 34962, 34963


def prop():
    b = Builder()
    # panel in the node's XY plane; its front (counter-clockwise) faces -Z
    pos = [(-0.5, 0.0, 0.0), (0.5, 0.0, 0.0), (0.5, 1.0, 0.0), (-0.5, 1.0, 0.0)]
    nrm = [(0.0, 0.0, -1.0)] * 4
    uv = [(0.0, 1.0), (1.0, 1.0), (1.0, 0.0), (0.0, 0.0)]
    idx = [(0,), (2,), (1,), (0,), (3,), (2,)]  # counter-clockwise seen from -Z
    p = b.add("3f", pos, "VEC3", FLOAT, ARRAY, minmax=True)
    n = b.add("3f", nrm, "VEC3", FLOAT, ARRAY)
    t = b.add("2f", uv, "VEC2", FLOAT, ARRAY)
    i = b.add("H", idx, "SCALAR", USHORT, ELEMENTS)
    return b.doc(
        scene=0, scenes=[{"nodes": [0]}],
        nodes=[{"name": "prop", "children": [1, 2], "translation": [0.0, 0.0, 0.0]},
               {"name": "panel", "mesh": 0, "scale": [1.0, 1.0, 1.0], "rotation": quat((0, 1, 0), 0.0)},
               {"name": "tag_top", "translation": [0.0, 1.0, 0.0], "rotation": quat((0, 0, 1), 30.0)}],
        meshes=[{"name": "panel", "primitives": [{"attributes": {"POSITION": p, "NORMAL": n, "TEXCOORD_0": t},
                                                   "indices": i, "material": 0}]}],
        materials=[{"name": "kqmodel/red"}])


RIG_ROWS = [0.0, 1.0 / 3.0, 2.0 / 3.0, 1.0]
RIG_JOINTS = [0.0, 0.4, 0.75]          # joint heights along the strip, in the armature
ARMATURE_T = [0.0, 0.05, 0.0]
ARMATURE_R = quat((0, 1, 0), 10.0)     # a small turn, so the bind matrices aren't just translations


def rig():
    b = Builder()
    pos, nrm, uv, joints, weights = [], [], [], [], []
    # rows: base (joint 0 only), 1/3 (base 0.5, mid 0.5), 2/3 (mid 0.25, tip 0.75, the lighter first),
    # top (tip, given in the second slot after a zero weight, which the cooker must move first)
    blend = [((0, 0, 0, 0), (1.0, 0.0, 0.0, 0.0)), ((0, 1, 0, 0), (0.5, 0.5, 0.0, 0.0)),
             ((1, 2, 0, 0), (0.25, 0.75, 0.0, 0.0)), ((0, 2, 0, 0), (0.0, 1.0, 0.0, 0.0))]
    # the strip is modelled in the armature's space: put it into the scene the way the armature is
    arm = trs(ARMATURE_T, ARMATURE_R, [1, 1, 1])
    for r, y in enumerate(RIG_ROWS):
        for x in (-0.25, 0.25):
            pos.append(tuple(apply(arm, (x, y, 0.0))))
            nrm.append(tuple(rotate(arm, (0.0, 0.0, -1.0))))
            uv.append((x + 0.25, 1.0 - y))
            joints.append(blend[r][0])
            weights.append(blend[r][1])
    idx = []
    for r in range(3):
        a, c = 2 * r, 2 * r + 2
        idx += [(a,), (c + 1,), (a + 1,), (a,), (c,), (c + 1,)]  # counter-clockwise seen from -Z
    p = b.add("3f", pos, "VEC3", FLOAT, ARRAY, minmax=True)
    n = b.add("3f", nrm, "VEC3", FLOAT, ARRAY)
    t = b.add("2f", uv, "VEC2", FLOAT, ARRAY)
    j = b.add("4B", joints, "VEC4", UBYTE, ARRAY)
    w = b.add("4f", weights, "VEC4", FLOAT, ARRAY)
    i = b.add("H", idx, "SCALAR", USHORT, ELEMENTS)
    # joints: base at 0, mid 0.4 above base, tip 0.35 above mid (local translations)
    local = [[0.0, RIG_JOINTS[0], 0.0], [0.0, RIG_JOINTS[1] - RIG_JOINTS[0], 0.0], [0.0, RIG_JOINTS[2] - RIG_JOINTS[1], 0.0]]
    world, ibm = arm, []
    for k in range(3):
        world = mul(world, trs(local[k], [0, 0, 0, 1], [1, 1, 1]))
        ibm.append(column_major(inverse(world)))
    m = b.add("16f", ibm, "MAT4", FLOAT)
    # animations
    bend_t = b.add("f", [(0.0,), (0.5,), (1.0,)], "SCALAR", FLOAT, minmax=True)
    bend_mid = b.add("4f", [tuple(quat((0, 0, 1), a)) for a in (0, 35, 0)], "VEC4", FLOAT)
    bend_tip = b.add("4f", [tuple(quat((0, 0, 1), a)) for a in (0, 50, 0)], "VEC4", FLOAT)
    rise_t = b.add("f", [(0.0,), (0.5,), (1.0,)], "SCALAR", FLOAT, minmax=True)  # 0.5 s is frame 15 at 30 fps
    rise_tr = b.add("3f", [(0.0, 0.0, 0.0), (0.0, 0.1, 0.0), (0.05, 0.2, 0.0)], "VEC3", FLOAT)
    rise_s = b.add("3f", [(1.0, 1.0, 1.0), (1.2, 1.2, 1.2), (1.0, 1.1, 1.0)], "VEC3", FLOAT)
    return b.doc(
        scene=0, scenes=[{"nodes": [0, 4]}],
        nodes=[{"name": "Armature", "children": [1], "translation": ARMATURE_T, "rotation": ARMATURE_R},
               {"name": "base", "children": [2], "translation": local[0]},
               {"name": "mid", "children": [3], "translation": local[1]},
               {"name": "tip", "translation": local[2]},
               {"name": "strip", "mesh": 0, "skin": 0}],
        skins=[{"joints": [1, 2, 3], "inverseBindMatrices": m, "skeleton": 1}],
        meshes=[{"name": "strip", "primitives": [{"attributes": {"POSITION": p, "NORMAL": n, "TEXCOORD_0": t,
                                                                  "JOINTS_0": j, "WEIGHTS_0": w},
                                                   "indices": i, "material": 0}]}],
        materials=[{"name": "kqmodel/green"}],
        animations=[
            {"name": "bend", "extras": {"loop": True},
             "samplers": [{"input": bend_t, "output": bend_mid, "interpolation": "LINEAR"},
                          {"input": bend_t, "output": bend_tip, "interpolation": "LINEAR"}],
             "channels": [{"sampler": 0, "target": {"node": 2, "path": "rotation"}},
                          {"sampler": 1, "target": {"node": 3, "path": "rotation"}}]},
            {"name": "rise",
             "samplers": [{"input": rise_t, "output": rise_tr, "interpolation": "STEP"},
                          {"input": rise_t, "output": rise_s, "interpolation": "LINEAR"}],
             "channels": [{"sampler": 0, "target": {"node": 1, "path": "translation"}},
                          {"sampler": 1, "target": {"node": 1, "path": "scale"}}]}])


# small matrix helpers, kept here so the test models don't depend on the cooker's maths

def trs(t, q, s):
    x, y, z, w = q
    r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
         [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
         [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
    return [[r[i][0] * s[0], r[i][1] * s[1], r[i][2] * s[2], t[i]] for i in range(3)] + [[0, 0, 0, 1]]


def mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def apply(m, p):
    return [m[i][0] * p[0] + m[i][1] * p[1] + m[i][2] * p[2] + m[i][3] for i in range(3)]


def rotate(m, d):
    return [m[i][0] * d[0] + m[i][1] * d[1] + m[i][2] * d[2] for i in range(3)]


def inverse(m):
    """Inverse of a rotation-and-translation matrix."""
    r = [[m[j][i] for j in range(3)] for i in range(3)]
    t = [-sum(r[i][k] * m[k][3] for k in range(3)) for i in range(3)]
    return [r[i] + [t[i]] for i in range(3)] + [[0, 0, 0, 1]]


def column_major(m):
    return tuple(m[r][c] for c in range(4) for r in range(4))


def main():
    os.makedirs(OUT, exist_ok=True)
    for name, doc in (("kqprop", prop()), ("kqrig", rig())):
        with open(os.path.join(OUT, name + ".gltf"), "w", encoding="utf-8") as f:
            json.dump(doc, f, indent=1, sort_keys=True)
            f.write("\n")
        print(os.path.join(OUT, name + ".gltf"))


if __name__ == "__main__":
    main()
