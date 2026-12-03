#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Cooks a glTF 2.0 model into the formats the engine reads (#144, part of #41):
IQM version 2 for skinned and static models, and MD3 for static models with
tags.

    python3 tools/assets/cook_model.py --in model.gltf --out models/thing.iqm
    python3 tools/assets/cook_model.py --in prop.gltf --out models/prop.md3 --scale 32

Written from the glTF 2.0 specification and the IQM and MD3 file layouts; no
code from q3map2, bspc or the engine's loaders. Pure Python, no packages.

What it reads (tools/assets/gltf.py): the default scene's mesh nodes
(triangle primitives with POSITION, NORMAL, optional TEXCOORD_0, and
JOINTS_0/WEIGHTS_0 when skinned), at most one skin, and the animations.

Conventions:
  - Axes: glTF is +Y up, +Z forward, +X left; the engine is +Z up, +X
    forward, +Y left. A glTF point (x, y, z) becomes (z, x, y) * scale.
  - --scale converts glTF units (metres) to game units; the default 1 keeps
    the numbers as they are.
  - Each primitive is one surface; its shader is the glTF material's name
    (e.g. "models/props/crate"), which must be set.
  - Triangles are written in the engine's winding (the reverse of glTF's
    counter-clockwise front faces).
  - Triangles under a mirroring transform (negative determinant) keep their
    order, since glTF's fronts are then clockwise already.
  - IQM: one skin's joints, parents before children. Each glTF animation is
    one IQM animation named as in glTF, sampled at --fps frames a second from
    0 (frame k at k / fps seconds, the last clamped to the last key, so a
    length that isn't a whole number of frames stretches the last one). It
    loops if the animation's extras has "loop": true; a looping animation
    leaves out the sample at its end, which should equal its start, since
    the engine wraps from the last frame to the first. Weights are four
    bytes summing to 255, heaviest first.
  - Static models cooked to IQM carry no joints, animations or tags; skinned
    ones carry the skin's joints only (attach things to joints, not tag_*
    nodes).
  - MD3: static models only, one frame; nodes named tag_* become tags (they
    must not be mirrored).

The output depends only on the input and the options: two cooks are
byte-identical.

Exit status 0 cooked, 1 the model can't be cooked, 2 bad arguments.
"""

import argparse
import hashlib
import math
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gltf  # noqa: E402
from gltf import GltfError, decompose, mat_dir, mat_inverse, mat_mul, mat_point  # noqa: E402

# glTF (x, y, z) -> engine (z, x, y)
AXES = [[0.0, 0.0, 1.0], [1.0, 0.0, 0.0], [0.0, 1.0, 0.0]]

IQM_MAGIC = b"INTERQUAKEMODEL\0"
IQM_VERSION = 2
IQM_POSITION, IQM_TEXCOORD, IQM_NORMAL, IQM_BLENDINDEXES, IQM_BLENDWEIGHTS = 0, 1, 2, 4, 5
IQM_UBYTE, IQM_FLOAT = 1, 7
IQM_LOOP = 1
IQM_MAX_JOINTS = 128      # the renderers' limit
MAX_SURFACE_VERTS = 999   # SHADER_MAX_VERTEXES - 1: the loaders refuse 1000
MAX_SURFACE_TRIS = 1999   # (SHADER_MAX_INDEXES / 3) - 1
IQM_MAX_FILE = 16 << 20   # R_LoadIQM refuses larger files
IQM_MAX_FRAMES = 65536    # code/skeleton's limits
IQM_MAX_ANIMS = 1024

MD3_IDENT = b"IDP3"
MD3_VERSION = 15
MD3_MAX_SURFACES = 32
MD3_MAX_TAGS = 16
MD3_SCALE = 64.0


class CookError(Exception):
    pass


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def conversion(scale):
    """The 4x4 that takes glTF space to engine space, and its inverse."""
    c = [[AXES[i][j] * scale for j in range(3)] + [0.0] for i in range(3)] + [[0.0, 0.0, 0.0, 1.0]]
    return c, mat_inverse(c)


def normalise(v):
    n = math.sqrt(sum(c * c for c in v))
    return tuple(c / n for c in v) if n > 0 else (0.0, 0.0, 1.0)


def normal_matrix(m):
    """The inverse transpose of an affine matrix's 3x3 part, for transforming normals."""
    inv = mat_inverse(m)
    return [[inv[j][i] for j in range(3)] + [0.0] for i in range(3)] + [[0.0, 0.0, 0.0, 1.0]]


def quantise_weights(weights):
    """Four weights as bytes summing to 255 (largest remainders first, ties by position)."""
    total = sum(weights)
    if total <= 0:
        raise CookError("a vertex has no joint weight")
    exact = [w / total * 255.0 for w in weights]
    out = [int(math.floor(e)) for e in exact]
    for k in sorted(range(4), key=lambda k: (-(exact[k] - out[k]), k))[:255 - sum(out)]:
        out[k] += 1
    return out


class Model:
    """The cooker's view of a glTF file: surfaces in engine space, joints and frames."""

    def __init__(self, path, scale=1.0, fps=30.0):
        self.g = g = gltf.Gltf(path)
        self.scale, self.fps = scale, fps
        self.c, self.c_inv = conversion(scale)
        nodes = g.scene_nodes()
        mesh_nodes = [n for n in nodes if "mesh" in g.nodes[n]]
        if not mesh_nodes:
            raise CookError(f"{path}: no meshes in the scene")
        skins = sorted({g.nodes[n]["skin"] for n in mesh_nodes if "skin" in g.nodes[n]})
        if len(skins) > 1:
            raise CookError(f"{path}: meshes use {len(skins)} skins; one model has one skeleton")
        if skins and any("skin" not in g.nodes[n] for n in mesh_nodes):
            raise CookError(f"{path}: some meshes are skinned and some aren't; give the rigid ones a skin too")
        self.skin = g.doc["skins"][skins[0]] if skins else None
        self.joints, self.parents, self.bind = [], [], []
        if self.skin:
            self._read_skeleton(nodes)
        self.surfaces = []
        for n in mesh_nodes:
            self._read_mesh(n)
        self.tags = [(g.nodes[n]["name"], self.to_engine(g.world_matrix(n))) for n in nodes
                     if g.nodes[n].get("name", "").startswith("tag_")]

    def to_engine(self, m):
        """A glTF-space transform as an engine-space one."""
        return mat_mul(mat_mul(self.c, m), self.c_inv)

    def _read_skeleton(self, nodes):
        g, skin = self.g, self.skin
        skin_joints = skin["joints"]
        if len(set(skin_joints)) != len(skin_joints):
            raise CookError("the skin lists a joint twice")
        if len(skin_joints) > IQM_MAX_JOINTS:
            raise CookError(f"the skin has {len(skin_joints)} joints; the engine takes {IQM_MAX_JOINTS}")
        order = [n for n in nodes if n in set(skin_joints)]  # parents before children
        if len(order) != len(skin_joints):
            raise CookError("a skin joint isn't in the scene")
        self.joint_nodes = order
        index = {n: i for i, n in enumerate(order)}
        self.skin_to_iqm = [index[n] for n in skin_joints]
        ibms = g.accessor(skin["inverseBindMatrices"]) if "inverseBindMatrices" in skin else \
            [gltf.IDENTITY] * len(skin_joints)
        bind_by_node = {n: self.to_engine(mat_inverse(ibms[k])) for k, n in enumerate(skin_joints)}
        for n in order:
            parent = g.parent.get(n)
            while parent is not None and parent not in index:
                parent = g.parent.get(parent)
            name = g.nodes[n].get("name") or f"joint{index[n]}"
            self.joints.append(name)
            self.parents.append(index[parent] if parent is not None else -1)
            self.bind.append(bind_by_node[n])
        if len(set(self.joints)) != len(self.joints):
            raise CookError("two joints have the same name")

    def _read_mesh(self, node):
        g = self.g
        mesh_index = g.nodes[node]["mesh"]
        mesh = g.doc["meshes"][mesh_index]
        skinned = self.skin is not None
        # glTF: a skinned mesh's node transform is ignored; joint matrices place it
        place = self.c if skinned else mat_mul(self.c, g.world_matrix(node))
        turn = normal_matrix(place)
        for p, prim in enumerate(mesh["primitives"]):
            name = mesh.get("name") or f"mesh{mesh_index}"
            if len(mesh["primitives"]) > 1:
                name = f"{name}_{p}"
            if prim.get("mode", gltf.TRIANGLES) != gltf.TRIANGLES:
                raise CookError(f"mesh {name}: only triangle primitives are supported")
            if "targets" in prim:
                raise CookError(f"mesh {name}: morph targets aren't supported")
            attrs = prim["attributes"]
            for need in ("POSITION", "NORMAL"):
                if need not in attrs:
                    raise CookError(f"mesh {name} has no {need}")
            material = g.doc["materials"][prim["material"]].get("name") if "material" in prim else None
            if not material:
                raise CookError(f"mesh {name}: its material needs a name, the shader to draw it with")
            pos = [mat_point(place, v) for v in g.accessor(attrs["POSITION"])]
            nrm = [normalise(mat_dir(turn, v)) for v in g.accessor(attrs["NORMAL"])]
            uv = g.accessor(attrs["TEXCOORD_0"]) if "TEXCOORD_0" in attrs else [(0.0, 0.0)] * len(pos)
            blend = None
            if skinned:
                if "JOINTS_0" not in attrs or "WEIGHTS_0" not in attrs:
                    raise CookError(f"mesh {name} is skinned but has no JOINTS_0 and WEIGHTS_0")
                if "JOINTS_1" in attrs:
                    raise CookError(f"mesh {name} has more than four joints a vertex")
                blend = []
                for js, ws in zip(g.accessor(attrs["JOINTS_0"]), g.accessor(attrs["WEIGHTS_0"])):
                    if any(j >= len(self.skin_to_iqm) for j in js):
                        raise CookError(f"mesh {name}: a vertex names a joint the skin doesn't have")
                    if any(w < 0 for w in ws):
                        raise CookError(f"mesh {name}: a vertex has a negative joint weight")
                    q = quantise_weights(ws)
                    # heaviest first: the renderer stops at the first zero weight
                    pairs = sorted(((w, self.skin_to_iqm[j] if w else 0) for j, w in zip(js, q)),
                                   key=lambda p: (-p[0], p[1]))
                    blend.append((tuple(p[1] for p in pairs), tuple(p[0] for p in pairs)))
            n = len(pos)
            if len(nrm) != n or len(uv) != n or (blend and len(blend) != n):
                raise CookError(f"mesh {name}: its attributes have different lengths")
            idx = [i[0] for i in g.accessor(prim["indices"])] if "indices" in prim else list(range(n))
            if len(idx) % 3 or any(i >= n for i in idx):
                raise CookError(f"mesh {name}: bad triangle indices")
            # glTF fronts are counter-clockwise; the engine's are the other way
            if not idx:
                raise CookError(f"mesh {name} has no triangles")
            # a mirroring transform (negative determinant) turns glTF's fronts clockwise already
            mirrored = determinant(place) < 0
            tris = [(idx[k], idx[k + 1], idx[k + 2]) if mirrored else (idx[k], idx[k + 2], idx[k + 1])
                    for k in range(0, len(idx), 3)]
            if n > MAX_SURFACE_VERTS or len(tris) > MAX_SURFACE_TRIS:
                raise CookError(f"mesh {name}: {n} vertices and {len(tris)} triangles; the engine takes "
                                f"{MAX_SURFACE_VERTS} and {MAX_SURFACE_TRIS} a surface")
            self.surfaces.append({"name": name, "material": material, "pos": pos, "nrm": nrm,
                                  "uv": [tuple(t[:2]) for t in uv], "blend": blend, "tris": tris})

    # animation

    def animations(self):
        """[(name, frame count, loop)] in file order."""
        out = []
        for a, anim in enumerate(self.g.doc.get("animations", [])):
            name = anim.get("name") or f"anim{a}"
            loop = bool((anim.get("extras") or {}).get("loop"))
            frames = int(round(self.g.animation_length(a) * self.fps))
            # a looping animation's last key is its first again: the loop wraps to frame 0 instead
            count = max(1, frames) if loop else frames + 1
            out.append((name, count, loop))
        if len({a[0] for a in out}) != len(out):
            raise CookError("two animations have the same name")
        return out

    def frame_pose(self, anim, frame):
        """Each joint's engine-space model matrix at one frame of an animation."""
        t = min(frame / self.fps, self.g.animation_length(anim))
        pose = self.g.animation_pose(anim, t)
        return [self.to_engine(self.g.world_matrix(n, pose)) for n in self.joint_nodes]

    def local(self, mats):
        """Joint-relative (t, q, s) from model matrices."""
        out = []
        for j, m in enumerate(mats):
            p = self.parents[j]
            rel = m if p < 0 else mat_mul(mat_inverse(mats[p]), m)
            out.append(decompose(rel, f"joint {self.joints[j]}"))
        return out

    def skinned_bounds(self, mats):
        """(mins, maxs, xy radius, radius) of every vertex posed by the given joint matrices."""
        skin = [mat_mul(mats[j], mat_inverse(self.bind[j])) for j in range(len(mats))]
        pts = []
        for s in self.surfaces:
            for v, (js, ws) in zip(s["pos"], s["blend"]):
                acc = [0.0, 0.0, 0.0]
                for j, w in zip(js, ws):
                    if w:
                        q = mat_point(skin[j], v)
                        for i in range(3):
                            acc[i] += q[i] * w / 255.0
                pts.append(acc)
        return bounds(pts)


def determinant(m):
    return (m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
            + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]))


def bounds(pts):
    mins = [min(p[i] for p in pts) for i in range(3)]
    maxs = [max(p[i] for p in pts) for i in range(3)]
    xy = max(math.sqrt(p[0] * p[0] + p[1] * p[1]) for p in pts)
    r = max(math.sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]) for p in pts)
    return mins, maxs, xy, r


# ---------------------------------------------------------------- IQM

class Text:
    def __init__(self):
        self.data = bytearray(b"\0")
        self.at = {"": 0}

    def add(self, s):
        if s not in self.at:
            self.at[s] = len(self.data)
            self.data += s.encode("utf-8") + b"\0"
        return self.at[s]


def write_iqm(model):
    text = Text()
    surfaces = model.surfaces
    skinned = model.skin is not None

    meshes = bytearray()
    first_vert = first_tri = 0
    for s in surfaces:
        meshes += struct.pack("<6I", text.add(s["name"]), text.add(s["material"]), first_vert, len(s["pos"]),
                              first_tri, len(s["tris"]))
        first_vert += len(s["pos"])
        first_tri += len(s["tris"])
    num_verts, num_tris = first_vert, first_tri

    arrays = [(IQM_POSITION, IQM_FLOAT, 3, b"".join(struct.pack("<3f", *v) for s in surfaces for v in s["pos"])),
              (IQM_TEXCOORD, IQM_FLOAT, 2, b"".join(struct.pack("<2f", *t) for s in surfaces for t in s["uv"])),
              (IQM_NORMAL, IQM_FLOAT, 3, b"".join(struct.pack("<3f", *n) for s in surfaces for n in s["nrm"]))]
    if skinned:
        arrays.append((IQM_BLENDINDEXES, IQM_UBYTE, 4,
                       b"".join(struct.pack("<4B", *js) for s in surfaces for js, _ in s["blend"])))
        arrays.append((IQM_BLENDWEIGHTS, IQM_UBYTE, 4,
                       b"".join(struct.pack("<4B", *ws) for s in surfaces for _, ws in s["blend"])))
    tris = bytearray()
    base = 0
    for s in surfaces:
        for a, b, c in s["tris"]:
            tris += struct.pack("<3I", base + a, base + b, base + c)
        base += len(s["pos"])

    joints = bytearray()
    poses = frames = bounds_data = b""
    anims = bytearray()
    num_frames = num_channels = 0
    if skinned:
        for j, name in enumerate(model.joints):
            p = model.parents[j]
            rel = model.bind[j] if p < 0 else mat_mul(mat_inverse(model.bind[p]), model.bind[j])
            t, q, s = decompose(rel, f"joint {name}'s bind pose")
            joints += struct.pack("<Ii10f", text.add(name), p, *t, *q, *s)
        frame_list, bound_list = [], []
        for a, (name, count, loop) in enumerate(model.animations()):
            anims += struct.pack("<3IfI", text.add(name), len(frame_list), count, model.fps, IQM_LOOP if loop else 0)
            for k in range(count):
                mats = model.frame_pose(a, k)
                frame_list.append(model.local(mats))
                bound_list.append(model.skinned_bounds(mats))
        num_frames = len(frame_list)
        if num_frames > IQM_MAX_FRAMES or len(anims) // 20 > IQM_MAX_ANIMS:
            raise CookError(f"{num_frames} frames in {len(anims) // 20} animations; the engine takes "
                            f"{IQM_MAX_FRAMES} and {IQM_MAX_ANIMS}")
        if num_frames:
            poses, frames, num_channels = encode_frames(model.parents, frame_list)
            bounds_data = b"".join(struct.pack("<8f", *mn, *mx, xy, r) for mn, mx, xy, r in bound_list)

    out = bytearray(124)

    def place(blob):
        while len(out) % 4:
            out.append(0)
        at = len(out)
        out.extend(blob)
        return at if blob else 0

    ofs_text = place(bytes(text.data))  # every name was added above
    ofs_meshes = place(meshes)
    va_at = place(bytes(20 * len(arrays)))
    for k, (kind, fmt, size, data) in enumerate(arrays):
        struct.pack_into("<5I", out, va_at + 20 * k, kind, 0, fmt, size, place(data))
    ofs_tris = place(tris)
    ofs_joints = place(joints)
    ofs_poses = place(poses)
    ofs_anims = place(anims)
    ofs_frames = place(frames)
    ofs_bounds = place(bounds_data)
    while len(out) % 4:
        out.append(0)
    if len(out) > IQM_MAX_FILE:
        raise CookError(f"the IQM would be {len(out)} bytes; the engine loads at most {IQM_MAX_FILE}")
    njoints = len(model.joints)
    struct.pack_into("<16s27I", out, 0, IQM_MAGIC, IQM_VERSION, len(out), 0,
                     len(text.data), ofs_text, len(surfaces), ofs_meshes,
                     len(arrays), num_verts, va_at, num_tris, ofs_tris, 0,
                     njoints, ofs_joints, njoints if num_frames else 0, ofs_poses,
                     len(anims) // 20, ofs_anims, num_frames, num_channels, ofs_frames, ofs_bounds,
                     0, 0, 0, 0)
    return bytes(out)


def encode_frames(parents, frame_list):
    """(poses, frame data, channels a frame): each channel quantised to 16 bits over its range."""
    poses = bytearray()
    columns = []
    for j, parent in enumerate(parents):
        values = [list(f[j][0]) + list(f[j][1]) + list(f[j][2]) for f in frame_list]
        mask, offs, scales = 0, [], []
        for c in range(10):
            lo, hi = min(v[c] for v in values), max(v[c] for v in values)
            offs.append(f32(lo))
            if hi - lo > 1e-6:
                mask |= 1 << c
                scales.append(f32((hi - lo) / 65535.0))
                columns.append((j, c, offs[-1], scales[-1]))
            else:
                scales.append(0.0)
        poses += struct.pack("<iI10f10f", parent, mask, *offs, *scales)
    data = bytearray()
    for f in frame_list:
        for j, c, off, sc in columns:
            v = (list(f[j][0]) + list(f[j][1]) + list(f[j][2]))[c]
            data += struct.pack("<H", max(0, min(65535, int(round((v - off) / sc)))))
    return bytes(poses), bytes(data), len(columns)


# ---------------------------------------------------------------- MD3

def md3_normal(n):
    """The renderer's encoding: high byte the angle around Z, low byte the angle from +Z, 256ths of a turn."""
    x, y, z = n
    if x == 0 and y == 0:
        return 0 if z > 0 else 128
    around = int(round(math.atan2(y, x) * 256 / (2 * math.pi))) & 255
    down = int(round(math.acos(max(-1.0, min(1.0, z))) * 256 / (2 * math.pi))) & 255
    return (around << 8) | down


def md3_coord(x):
    v = int(round(x * MD3_SCALE))
    if not -32768 <= v <= 32767:
        raise CookError(f"a vertex at {x} is outside MD3's range (+-512 units)")
    return v


def padded(s, n, what):
    b = s.encode("utf-8")
    if len(b) >= n:
        raise CookError(f"{what} {s!r} is longer than {n - 1} bytes")
    return b + b"\0" * (n - len(b))


def write_md3(model, name):
    if model.skin is not None:
        raise CookError("MD3 holds rigid models; this one is skinned (cook it to IQM)")
    for tag, m in model.tags:
        if determinant(m) < 0:
            raise CookError(f"{tag} is mirrored; MD3 tags must be rotations")
    if len(model.surfaces) > MD3_MAX_SURFACES or len(model.tags) > MD3_MAX_TAGS:
        raise CookError(f"MD3 takes {MD3_MAX_SURFACES} surfaces and {MD3_MAX_TAGS} tags")
    pts = [v for s in model.surfaces for v in s["pos"]]
    mins, maxs, _, radius = bounds(pts)
    frame = struct.pack("<3f3f3ff16s", *mins, *maxs, 0.0, 0.0, 0.0, radius, padded("frame0", 16, "frame name"))
    tags = b""
    for tag, m in model.tags:
        decompose(m, tag)  # refuses shear
        axis = [normalise([m[i][k] for i in range(3)]) for k in range(3)]
        tags += padded(tag, 64, "tag name") + struct.pack("<3f9f", m[0][3], m[1][3], m[2][3], *axis[0], *axis[1], *axis[2])
    surfaces = b""
    for s in model.surfaces:
        shader = padded(s["material"], 64, "shader") + struct.pack("<i", 0)
        tris = b"".join(struct.pack("<3i", *t) for t in s["tris"])
        st = b"".join(struct.pack("<2f", *t) for t in s["uv"])
        xyzn = b"".join(struct.pack("<3hH", *(md3_coord(c) for c in v), md3_normal(n))
                        for v, n in zip(s["pos"], s["nrm"]))
        head = 108
        ofs_shaders = head
        ofs_tris = ofs_shaders + len(shader)
        ofs_st = ofs_tris + len(tris)
        ofs_xyz = ofs_st + len(st)
        end = ofs_xyz + len(xyzn)
        surfaces += (MD3_IDENT + padded(s["name"], 64, "surface name")
                     + struct.pack("<iiiiiIIIII", 0, 1, 1, len(s["pos"]), len(s["tris"]), ofs_tris, ofs_shaders,
                                   ofs_st, ofs_xyz, end)
                     + shader + tris + st + xyzn)
    ofs_frames = 108
    ofs_tags = ofs_frames + len(frame)
    ofs_surfaces = ofs_tags + len(tags)
    end = ofs_surfaces + len(surfaces)
    header = (MD3_IDENT + struct.pack("<i", MD3_VERSION) + padded(name, 64, "model name")
              + struct.pack("<IiiiiIIII", 0, 1, len(model.tags), len(model.surfaces), 0, ofs_frames, ofs_tags,
                            ofs_surfaces, end))
    return header + frame + tags + surfaces


# ---------------------------------------------------------------- main

def cook(src, out, scale=1.0, fps=30.0):
    """Cooks src (.gltf or .glb) to out (.iqm or .md3); returns the output's SHA-256."""
    kind = os.path.splitext(out)[1].lower()
    if kind not in (".iqm", ".md3"):
        raise CookError(f"{out}: the output must be .iqm or .md3")
    if not scale > 0 or not fps > 0:
        raise CookError("--scale and --fps must be positive")
    try:
        model = Model(src, scale, fps)
        data = write_iqm(model) if kind == ".iqm" else write_md3(model, os.path.basename(out))
    except GltfError as e:
        raise CookError(str(e))
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "wb") as f:
        f.write(data)
    return hashlib.sha256(data).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--in", dest="src", required=True, help="a .gltf or .glb file")
    ap.add_argument("--out", required=True, help="the .iqm or .md3 to write")
    ap.add_argument("--scale", type=float, default=1.0, help="game units per glTF unit (default 1)")
    ap.add_argument("--fps", type=float, default=30.0, help="IQM animation frames a second (default 30)")
    args = ap.parse_args()
    try:
        digest = cook(args.src, args.out, args.scale, args.fps)
    except (CookError, OSError, KeyError, IndexError, ValueError, TypeError, struct.error) as e:
        print(f"cook failed: {e}", file=sys.stderr)
        return 1
    print(f"{digest}  {os.path.basename(args.out)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
