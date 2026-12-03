# SPDX-License-Identifier: MIT
"""
A small glTF 2.0 reader for the model cooker (#144): enough of the format to
cook meshes, skins and animations. Written from the Khronos glTF 2.0
specification; no third-party code.

Reads .gltf (JSON, with buffers in .bin files beside it or in base64 data
URIs) and .glb (binary container). Everything is plain Python numbers:
vectors are tuples, matrices are 4x4 row-major lists of rows, quaternions are
(x, y, z, w) as glTF stores them.

Not supported, and refused rather than misread: sparse accessors, CUBICSPLINE
animation, morph targets, and the KHR_* extensions listed in
extensionsRequired.
"""

import base64
import json
import math
import os
import struct
import urllib.parse


class GltfError(Exception):
    pass


COMPONENTS = {5120: ("b", 1), 5121: ("B", 1), 5122: ("h", 2), 5123: ("H", 2), 5125: ("I", 4), 5126: ("f", 4)}
WIDTH = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT2": 4, "MAT3": 9, "MAT4": 16}
# normalized integers, glTF 2.0 section 3.11
NORMALIZE = {5120: lambda c: max(c / 127.0, -1.0), 5121: lambda c: c / 255.0,
             5122: lambda c: max(c / 32767.0, -1.0), 5123: lambda c: c / 65535.0}
TRIANGLES = 4

IDENTITY = [[1.0, 0.0, 0.0, 0.0], [0.0, 1.0, 0.0, 0.0], [0.0, 0.0, 1.0, 0.0], [0.0, 0.0, 0.0, 1.0]]


# ---------------------------------------------------------------- maths

def mat_mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def mat_point(m, p):
    return tuple(m[i][0] * p[0] + m[i][1] * p[1] + m[i][2] * p[2] + m[i][3] for i in range(3))


def mat_dir(m, d):
    return tuple(m[i][0] * d[0] + m[i][1] * d[1] + m[i][2] * d[2] for i in range(3))


def mat_inverse(m):
    """Inverse of an affine 4x4 (bottom row 0 0 0 1)."""
    a = [row[:3] for row in m[:3]]
    det = (a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1])
           - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
           + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]))
    if abs(det) < 1e-12:
        raise GltfError("a transform can't be inverted (zero scale?)")
    inv = [[(a[(j + 1) % 3][(i + 1) % 3] * a[(j + 2) % 3][(i + 2) % 3]
             - a[(j + 1) % 3][(i + 2) % 3] * a[(j + 2) % 3][(i + 1) % 3]) / det for j in range(3)] for i in range(3)]
    t = [m[0][3], m[1][3], m[2][3]]
    out = [inv[i] + [-sum(inv[i][k] * t[k] for k in range(3))] for i in range(3)]
    return out + [[0.0, 0.0, 0.0, 1.0]]


def quat_normalise(q):
    n = math.sqrt(sum(c * c for c in q))
    if n == 0:
        raise GltfError("a rotation quaternion is zero")
    return tuple(c / n for c in q)


def trs_matrix(t, q, s):
    x, y, z, w = quat_normalise(q)
    r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
         [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
         [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
    return [[r[i][0] * s[0], r[i][1] * s[1], r[i][2] * s[2], t[i]] for i in range(3)] + [[0.0, 0.0, 0.0, 1.0]]


def matrix_quat(r):
    """Unit quaternion (x, y, z, w) of a 3x3 rotation matrix, w >= 0."""
    tr = r[0][0] + r[1][1] + r[2][2]
    if tr > 0:
        s = math.sqrt(tr + 1.0) * 2
        q = ((r[2][1] - r[1][2]) / s, (r[0][2] - r[2][0]) / s, (r[1][0] - r[0][1]) / s, 0.25 * s)
    elif r[0][0] > r[1][1] and r[0][0] > r[2][2]:
        s = math.sqrt(1.0 + r[0][0] - r[1][1] - r[2][2]) * 2
        q = (0.25 * s, (r[0][1] + r[1][0]) / s, (r[0][2] + r[2][0]) / s, (r[2][1] - r[1][2]) / s)
    elif r[1][1] > r[2][2]:
        s = math.sqrt(1.0 + r[1][1] - r[0][0] - r[2][2]) * 2
        q = ((r[0][1] + r[1][0]) / s, 0.25 * s, (r[1][2] + r[2][1]) / s, (r[0][2] - r[2][0]) / s)
    else:
        s = math.sqrt(1.0 + r[2][2] - r[0][0] - r[1][1]) * 2
        q = ((r[0][2] + r[2][0]) / s, (r[1][2] + r[2][1]) / s, 0.25 * s, (r[1][0] - r[0][1]) / s)
    q = quat_normalise(q)
    return q if q[3] >= 0 else tuple(-c for c in q)


def decompose(m, what="a transform"):
    """(translation, rotation quaternion, scale) of an affine matrix without shear."""
    t = (m[0][3], m[1][3], m[2][3])
    cols = [[m[i][j] for i in range(3)] for j in range(3)]
    s = [math.sqrt(sum(c * c for c in col)) for col in cols]
    if min(s) < 1e-12:
        raise GltfError(f"{what} has a zero scale")
    det = (m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
           + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]))
    if det < 0:
        s[0] = -s[0]
    r = [[m[i][j] / s[j] for j in range(3)] for i in range(3)]
    for a in range(3):
        for b in range(a + 1, 3):
            if abs(sum(r[i][a] * r[i][b] for i in range(3))) > 1e-4:
                raise GltfError(f"{what} has shear, which IQM can't store")
    return t, matrix_quat(r), tuple(s)


def slerp(a, b, f):
    d = sum(x * y for x, y in zip(a, b))
    if d < 0:
        b, d = tuple(-c for c in b), -d
    if d > 0.9995:
        return quat_normalise(tuple(x + (y - x) * f for x, y in zip(a, b)))
    th = math.acos(min(1.0, d))
    s = math.sin(th)
    wa, wb = math.sin((1 - f) * th) / s, math.sin(f * th) / s
    return tuple(wa * x + wb * y for x, y in zip(a, b))


# ---------------------------------------------------------------- the file

class Gltf:
    def __init__(self, path):
        self.path = os.path.abspath(path)
        with open(path, "rb") as f:
            data = f.read()
        self.glb_bin = None
        if data[:4] == b"glTF":
            self.doc = self._read_glb(data)
        else:
            try:
                self.doc = json.loads(data.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError) as e:
                raise GltfError(f"{path}: not glTF JSON ({e})")
        asset = self.doc.get("asset", {})
        if not str(asset.get("version", "")).startswith("2."):
            raise GltfError(f"{path}: glTF version {asset.get('version')!r}, not 2.x")
        unsupported = set(self.doc.get("extensionsRequired", []))
        if unsupported:
            raise GltfError(f"{path}: needs extensions {sorted(unsupported)}")
        self._buffers = {}
        self._accessors = {}
        self.nodes = self.doc.get("nodes", [])
        self.parent = {}
        for i, n in enumerate(self.nodes):
            for c in n.get("children", []):
                if c in self.parent or c == i:
                    raise GltfError(f"{path}: node {c} has more than one parent")
                self.parent[c] = i

    def _read_glb(self, data):
        magic, version, length = struct.unpack_from("<4sII", data, 0)
        if version != 2 or length > len(data):
            raise GltfError(f"{self.path}: GLB version {version}, or truncated")
        ofs, doc = 12, None
        while ofs + 8 <= length:
            n, kind = struct.unpack_from("<I4s", data, ofs)
            chunk = data[ofs + 8:ofs + 8 + n]
            if kind == b"JSON":
                doc = json.loads(chunk.decode("utf-8"))
            elif kind == b"BIN\0" and self.glb_bin is None:
                self.glb_bin = chunk
            ofs += 8 + n + (-n % 4)
        if doc is None:
            raise GltfError(f"{self.path}: GLB has no JSON chunk")
        return doc

    def buffer(self, i):
        if i not in self._buffers:
            b = self.doc["buffers"][i]
            uri = b.get("uri")
            if uri is None:
                if self.glb_bin is None or i != 0:
                    raise GltfError(f"{self.path}: buffer {i} has no data")
                raw = self.glb_bin
            elif uri.startswith("data:"):
                head, _, payload = uri.partition(",")
                if not head.endswith(";base64"):
                    raise GltfError(f"{self.path}: buffer {i} data URI isn't base64")
                raw = base64.b64decode(payload)
            else:
                folder = os.path.dirname(self.path)
                target = os.path.realpath(os.path.join(folder, urllib.parse.unquote(uri)))
                if os.path.commonpath([target, os.path.realpath(folder)]) != os.path.realpath(folder):
                    raise GltfError(f"{self.path}: buffer {i} points outside the model's folder")
                with open(target, "rb") as f:
                    raw = f.read()
            if len(raw) < b.get("byteLength", 0):
                raise GltfError(f"{self.path}: buffer {i} is shorter than its byteLength")
            self._buffers[i] = raw
        return self._buffers[i]

    def accessor(self, i):
        """The accessor's elements: a list of tuples (or of 4x4 matrices for MAT4). Cached: don't change them."""
        if i not in self._accessors:
            self._accessors[i] = self._read_accessor(i)
        return self._accessors[i]

    def _read_accessor(self, i):
        a = self.doc["accessors"][i]
        if "sparse" in a:
            raise GltfError(f"{self.path}: accessor {i} is sparse, which isn't supported")
        fmt, size = COMPONENTS[a["componentType"]]
        width = WIDTH[a["type"]]
        count = a["count"]
        if "bufferView" not in a:
            values = [(0,) * width] * count
        else:
            view = self.doc["bufferViews"][a["bufferView"]]
            data = self.buffer(view["buffer"])
            start = view.get("byteOffset", 0) + a.get("byteOffset", 0)
            if a["type"].startswith("MAT") and size < 4:
                raise GltfError(f"{self.path}: accessor {i}: small-component matrices aren't supported")
            stride = view.get("byteStride") or size * width
            end = start + stride * (count - 1) + size * width if count else start
            if end > view.get("byteOffset", 0) + view["byteLength"] or end > len(data):
                raise GltfError(f"{self.path}: accessor {i} runs past its buffer")
            values = [struct.unpack_from(f"<{width}{fmt}", data, start + k * stride) for k in range(count)]
        if a.get("normalized"):
            conv = NORMALIZE.get(a["componentType"])
            if conv is None:
                raise GltfError(f"{self.path}: accessor {i} is normalized with a component type that can't be")
            values = [tuple(conv(c) for c in v) for v in values]
        if a["type"] == "MAT4":  # column-major in the file
            values = [[[v[c * 4 + r] for c in range(4)] for r in range(4)] for v in values]
        return values

    # nodes

    def node_trs(self, i):
        n = self.nodes[i]
        if "matrix" in n:
            m = n["matrix"]
            return decompose([[m[c * 4 + r] for c in range(4)] for r in range(4)], f"node {i}'s matrix")
        return (tuple(n.get("translation", (0.0, 0.0, 0.0))), quat_normalise(tuple(n.get("rotation", (0.0, 0.0, 0.0, 1.0)))),
                tuple(n.get("scale", (1.0, 1.0, 1.0))))

    def node_matrix(self, i, trs=None):
        """The node's local matrix; trs overrides its rest TRS (for an animated pose)."""
        n = self.nodes[i]
        if trs is None and "matrix" in n:
            m = n["matrix"]
            return [[float(m[c * 4 + r]) for c in range(4)] for r in range(4)]
        return trs_matrix(*(trs or self.node_trs(i)))

    def world_matrix(self, i, pose=None):
        """The node's matrix in the scene; pose maps node index -> TRS for animated nodes."""
        pose = pose or {}
        m = self.node_matrix(i, pose.get(i))
        while i in self.parent:
            i = self.parent[i]
            m = mat_mul(self.node_matrix(i, pose.get(i)), m)
        return m

    def scene_nodes(self):
        """Every node in the default scene (or every node, without scenes), parents before children."""
        scenes = self.doc.get("scenes")
        if scenes:
            roots = scenes[self.doc.get("scene", 0)].get("nodes", [])
        else:
            roots = [i for i in range(len(self.nodes)) if i not in self.parent]
        out, seen, stack = [], set(), list(reversed(roots))
        while stack:
            i = stack.pop()
            if i in seen:
                raise GltfError(f"{self.path}: node {i} is reached twice from the scene (a cycle, or a root "
                                "that is also a child)")
            seen.add(i)
            out.append(i)
            stack.extend(reversed(self.nodes[i].get("children", [])))
        return out

    # animations

    def animation_pose(self, anim, time):
        """{node: (t, q, s)} for the nodes the animation moves, at the given time in seconds."""
        a = self.doc["animations"][anim]
        pose = {}
        done = set()
        for ch in a["channels"]:
            target = ch["target"]
            if "node" not in target:
                continue
            path = target["path"]
            if (target["node"], path) in done:
                raise GltfError(f"{self.path}: animation {anim} animates node {target['node']}'s {path} twice")
            done.add((target["node"], path))
            if path == "weights":
                raise GltfError(f"{self.path}: animation {anim} animates morph weights, which aren't supported")
            sampler = a["samplers"][ch["sampler"]]
            interp = sampler.get("interpolation", "LINEAR")
            if interp not in ("LINEAR", "STEP"):
                raise GltfError(f"{self.path}: animation {anim} uses {interp} interpolation, which isn't supported")
            times = [t[0] for t in self.accessor(sampler["input"])]
            values = self.accessor(sampler["output"])
            if len(times) != len(values) or any(b <= a for a, b in zip(times, times[1:])):
                raise GltfError(f"{self.path}: animation {anim}: a sampler's key times aren't increasing, "
                                "or don't match its values")
            v = sample(times, values, time, interp, path == "rotation")
            node = target["node"]
            if node not in pose:
                pose[node] = list(self.node_trs(node))
            pose[node][{"translation": 0, "rotation": 1, "scale": 2}[path]] = v
        return {k: tuple(v) for k, v in pose.items()}

    def animation_length(self, anim):
        a = self.doc["animations"][anim]
        end = 0.0
        for s in a["samplers"]:
            times = self.accessor(s["input"])
            if times:
                end = max(end, times[-1][0])
        return end


def sample(times, values, t, interp, rotation):
    if not times:
        raise GltfError("an animation sampler has no keys")
    if t <= times[0]:
        v = values[0]
    elif t >= times[-1]:
        v = values[-1]
    else:
        k = 0
        while times[k + 1] <= t:  # the last key at or before t
            k += 1
        if interp == "STEP" or t == times[k]:
            v = values[k]
        else:
            f = (t - times[k]) / (times[k + 1] - times[k])
            a, b = values[k], values[k + 1]
            v = slerp(quat_normalise(a), quat_normalise(b), f) if rotation else tuple(x + (y - x) * f for x, y in zip(a, b))
    return quat_normalise(v) if rotation else tuple(v)
