"""
IQM test models and a reference pose implementation for the skeleton tests (#47).

write_iqm() builds an IQM version 2 file (skeleton and animations, no meshes)
the way the IQM SDK lays it out. test_model() is the model every skeleton test
uses: a small biped-ish chain with a branch, three animations (looping,
non-looping, single frame), a joint whose channels are all constant (mask 0),
and a frame stored with negated quaternions to exercise the sign flip.

reference_pose() and model_space() follow the rules in
code/skeleton/skel_public.h in double precision, from the frame values as the
engine decodes them (float32 offset + u16 * scale), so the engine's floats are
compared with an independent implementation.
"""

import math
import random
import struct

MAGIC = b"INTERQUAKEMODEL\0"
HEADER = 124
JOINT = 48
POSE = 88
ANIM = 20
LOOP = 1


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def quat_axis_angle(axis, degrees):
    n = math.sqrt(sum(a * a for a in axis))
    s = math.sin(math.radians(degrees) / 2) / n
    return (axis[0] * s, axis[1] * s, axis[2] * s, math.cos(math.radians(degrees) / 2))


def quat_mul(a, b):
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return (aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw,
            aw * bw - ax * bx - ay * by - az * bz)


class Model:
    def __init__(self):
        self.joints = []     # (name, parent, (t, q, s))
        self.frames = []     # list of per-joint (t, q, s)
        self.anims = []      # (name, first, count, framerate, loop)


def test_model(seed=47):
    rng = random.Random(seed)
    m = Model()
    ident = (0.0, 0.0, 0.0, 1.0)
    one = (1.0, 1.0, 1.0)
    m.joints = [
        ("root", -1, ((0.0, 0.0, 0.0), ident, one)),
        ("spine", 0, ((0.0, 0.0, 24.0), quat_axis_angle((0, 1, 0), 5), one)),
        ("shoulder_r", 1, ((0.0, -10.0, 20.0), quat_axis_angle((1, 0, 0), -10), one)),
        ("tag_weapon", 2, ((16.0, 0.0, 0.0), ident, one)),
        ("shoulder_l", 1, ((0.0, 10.0, 20.0), quat_axis_angle((1, 0, 0), 10), one)),
        ("leg", 0, ((0.0, 0.0, -4.0), ident, (1.0, 1.0, 1.25))),
        ("blade_tip", 3, ((40.0, 0.0, 2.0), quat_axis_angle((0, 0, 1), 15), one)),
    ]

    def frame(t):
        """the pose at time t in [0, 1]; joint 4 never changes (mask 0)"""
        out = []
        for i, (name, parent, (bt, bq, bs)) in enumerate(m.joints):
            if i == 4:
                out.append((bt, bq, bs))
                continue
            a = 70.0 * math.sin(2 * math.pi * t + i)
            axis = [(1, 0, 0), (0, 1, 0), (0, 0, 1), (1, 1, 0), (0, 1, 1), (1, 0, 1), (1, 1, 1)][i]
            q = quat_mul(bq, quat_axis_angle(axis, a + rng.uniform(-3, 3)))
            tr = (bt[0] + 3 * math.cos(2 * math.pi * t + i), bt[1] + rng.uniform(-1, 1), bt[2] + 2 * math.sin(4 * math.pi * t))
            sc = bs if i != 5 else (1.0, 1.0 + 0.2 * math.sin(2 * math.pi * t), 1.25)
            out.append((tr, q, sc))
        return out

    # idle: 4 frames, looping; swing: 8 frames, once; still: 1 frame
    for k in range(4):
        m.frames.append(frame(k / 4.0))
    for k in range(8):
        m.frames.append(frame(0.1 + k / 9.0))
    m.frames.append(frame(0.37))
    # stored with the opposite sign: the same rotation, so blending must flip it back
    t, q, s = m.frames[6][3]
    m.frames[6][3] = (t, tuple(-c for c in q), s)
    t, q, s = m.frames[1][0]
    m.frames[1][0] = (t, tuple(-c for c in q), s)
    m.anims = [("idle", 0, 4, 15.0, True), ("swing", 4, 8, 20.0, False), ("still", 12, 1, 1.0, False)]
    return m


def base_only_model():
    """joints and their base pose, no poses or frames"""
    m = test_model()
    m.frames = []
    m.anims = []
    return m


def long_name_model():
    """a joint and an animation with names longer than the engine keeps"""
    m = test_model()
    name, parent, base = m.joints[3]
    m.joints[3] = ("tag_weapon_" + "x" * 70, parent, base)
    a = m.anims[1]
    m.anims[1] = ("swing_" + "y" * 80,) + a[1:]
    return m


def empty_frames_iqm(joints=128, frames=8192):
    """frames whose channels never change: no frame data in the file at all, so
    a small file declares many frames (the loader must not decode them up front)"""
    m = Model()
    m.joints = [(f"j{i}", i - 1, ((0.0, 0.0, 1.0), (0.0, 0.0, 0.0, 1.0), (1.0, 1.0, 1.0))) for i in range(joints)]
    m.frames = [[j[2] for j in m.joints]] * 2
    m.anims = [("all", 0, frames, 30.0, True)]
    data = bytearray(write_iqm(m))
    struct.pack_into("<I", data, 16 + 4 * 19, frames)     # num_frames
    return bytes(data)


class Text:
    def __init__(self):
        self.data = bytearray(b"\0")
        self.offsets = {}

    def add(self, s):
        if s not in self.offsets:
            self.offsets[s] = len(self.data)
            self.data += s.encode() + b"\0"
        return self.offsets[s]


def encode_frames(m):
    """(poses bytes, frame data bytes, channel count, decoded frames as the engine sees them)"""
    nj = len(m.joints)
    poses = bytearray()
    channels = 0
    infos = []
    for j in range(nj):
        values = [list(f[j][0]) + list(f[j][1]) + list(f[j][2]) for f in m.frames]
        mask, offs, scales = 0, [], []
        for c in range(10):
            col = [v[c] for v in values]
            lo, hi = min(col), max(col)
            if hi - lo > 1e-9:
                mask |= 1 << c
                channels += 1
                offs.append(f32(lo))
                scales.append(f32((hi - lo) / 65535.0))
            else:
                offs.append(f32(lo))
                scales.append(0.0)
        infos.append((mask, offs, scales))
        poses += struct.pack("<iI10f10f", m.joints[j][1], mask, *offs, *scales)

    data = bytearray()
    decoded = []
    for fi, f in enumerate(m.frames):
        df = []
        for j in range(nj):
            mask, offs, scales = infos[j]
            v = list(f[j][0]) + list(f[j][1]) + list(f[j][2])
            d = []
            for c in range(10):
                if mask & (1 << c):
                    u = int(round((v[c] - offs[c]) / scales[c])) if scales[c] else 0
                    u = max(0, min(65535, u))
                    data += struct.pack("<H", u)
                    d.append(f32(offs[c] + f32(f32(float(u)) * scales[c])))
                else:
                    d.append(offs[c])
            df.append((tuple(d[0:3]), normalise(d[3:7]), tuple(d[7:10])))
        decoded.append(df)
    return bytes(poses), bytes(data), channels, decoded


def normalise(q):
    n = sum(c * c for c in q)
    if n == 0:
        return (0.0, 0.0, 0.0, -1.0)
    n = math.sqrt(n)
    return tuple(c / n for c in q)


def write_iqm(m, poses_override=None):
    """the file's bytes; also sets m.decoded (frames) and m.base (normalised base pose)"""
    text = Text()
    joints = bytearray()
    for name, parent, (t, q, s) in m.joints:
        joints += struct.pack("<Ii3f4f3f", text.add(name), parent, *t, *q, *s)
    anims = bytearray()
    for name, first, count, rate, loop in m.anims:
        anims += struct.pack("<IIIfI", text.add(name), first, count, rate, LOOP if loop else 0)
    if m.frames:
        poses, frames, channels, m.decoded = encode_frames(m)
    else:
        poses, frames, channels, m.decoded = b"", b"", 0, []
    m.base = [(tuple(f32(c) for c in t), normalise([f32(c) for c in q]), tuple(f32(c) for c in s))
              for _, _, (t, q, s) in m.joints]

    body = bytearray()
    ofs = {}

    def place(key, blob):
        while len(body) % 4:
            body.append(0)
        ofs[key] = HEADER + len(body) if blob else 0
        body.extend(blob)

    place("text", bytes(text.data))
    place("joints", bytes(joints))
    place("poses", poses)
    place("anims", bytes(anims))
    place("frames", frames)
    size = HEADER + len(body)
    nposes = len(m.joints) if m.frames else 0
    header = MAGIC + struct.pack("<27I",
                                 2, size, 0, len(text.data), ofs["text"],
                                 0, 0, 0, 0, 0,
                                 0, 0, 0,
                                 len(m.joints), ofs["joints"], nposes, ofs["poses"], len(m.anims), ofs["anims"],
                                 len(m.frames), channels, ofs["frames"], 0,
                                 0, 0, 0, 0)
    return header + bytes(body)


# ---- reference poses (double precision) ----

def lerp(a, b, frac, slerp=False):
    """nlerp, as the engine; slerp=True as the renderer's QuatSlerp"""
    ta, qa, sa = a
    tb, qb, sb = b
    cos = sum(x * y for x, y in zip(qa, qb))
    sign = -1.0 if cos < 0 else 1.0
    t = tuple(x * (1 - frac) + y * frac for x, y in zip(ta, tb))
    s = tuple(x * (1 - frac) + y * frac for x, y in zip(sa, sb))
    if slerp and abs(cos) < 0.999999:
        angle = math.acos(min(1.0, abs(cos)))
        back, fwd = math.sin((1 - frac) * angle) / math.sin(angle), math.sin(frac * angle) / math.sin(angle)
        q = tuple(x * back + sign * y * fwd for x, y in zip(qa, qb))
    else:
        q = normalise([x * (1 - frac) + sign * y * frac for x, y in zip(qa, qb)])
    return (t, q, s)


def sample(m, anim, frame, joint, slerp=False):
    if anim < 0:
        first, count, loop = 0, len(m.decoded), False
    else:
        _, first, count, _, loop = m.anims[anim]
    if count <= 0:
        return m.base[joint]
    if math.isnan(frame) or math.isinf(frame):
        frame = 0.0
    frame = f32(frame)
    if loop:
        frame = math.fmod(frame, count)     # exact, as fmodf
        if frame < 0:
            frame = f32(frame + count)
        f0 = int(math.floor(frame))
        frac = frame - f0
        if f0 >= count:
            f0, frac = count - 1, 1.0
        f1 = f0 + 1 if f0 + 1 < count else 0
    else:
        frame = max(frame, 0.0)
        if frame >= count - 1:
            f0 = f1 = count - 1
            frac = 0.0
        else:
            f0 = int(math.floor(frame))
            frac = frame - f0
            f1 = f0 + 1
    a = m.decoded[first + f0][joint]
    if frac == 0 or f0 == f1:
        return a
    return lerp(a, m.decoded[first + f1][joint], frac, slerp)


def reference_pose(m, layers, slerp=False):
    """layers: (anim, frame, weight, rootJoint); None when the engine must refuse.
    slerp=True interpolates frames as the renderer does (for one layer)"""
    nj = len(m.joints)
    for anim, frame, weight, root in layers:
        if anim < -1 or anim >= len(m.anims) or root < -1 or root >= nj:
            return None
    if not layers or not m.decoded:
        return list(m.base)
    out = [None] * nj
    for i, (anim, frame, weight, root) in enumerate(layers):
        if i == 0:
            weight = 1.0
        elif not (weight > 0):
            continue
        weight = min(weight, 1.0)
        covered = [False] * nj
        for j in range(nj):
            parent = m.joints[j][1]
            covered[j] = root < 0 or j == root or (parent >= 0 and covered[parent])
            if i == 0:
                out[j] = sample(m, anim, frame, j, slerp) if covered[j] else m.base[j]
            elif covered[j]:
                t = sample(m, anim, frame, j)
                out[j] = t if weight >= 1 else lerp(out[j], t, weight)
    return out


def joint_matrix(t, q, s):
    x, y, z, w = q
    xx, yy, zz = 2 * x * x, 2 * y * y, 2 * z * z
    xy, xz, yz = 2 * x * y, 2 * x * z, 2 * y * z
    wx, wy, wz = 2 * w * x, 2 * w * y, 2 * w * z
    return [s[0] * (1 - (yy + zz)), s[0] * (xy - wz), s[0] * (xz + wy), t[0],
            s[1] * (xy + wz), s[1] * (1 - (xx + zz)), s[1] * (yz - wx), t[1],
            s[2] * (xz - wy), s[2] * (yz + wx), s[2] * (1 - (xx + yy)), t[2]]


def renderer_gap(m, frames):
    """the largest difference between nlerp and slerp poses of the whole frame list
    at these frames: (position, axis element), as BG_SkeletonSelfTest reports it"""
    pos = axis = 0.0
    for f in frames:
        a = model_space(m, reference_pose(m, [(-1, f, 1.0, -1)]))
        b = model_space(m, reference_pose(m, [(-1, f, 1.0, -1)], slerp=True))
        for ma, mb in zip(a, b):
            for i in range(12):
                d = abs(ma[i] - mb[i])
                if i % 4 == 3:
                    pos = max(pos, d)
                else:
                    axis = max(axis, d)
    return pos, axis


def mul34(a, b):
    out = []
    for r in range(3):
        for c in range(4):
            v = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] + a[r * 4 + 2] * b[2 * 4 + c]
            if c == 3:
                v += a[r * 4 + 3]
            out.append(v)
    return out


def model_space(m, pose):
    mats = []
    for j, (t, q, s) in enumerate(pose):
        local = joint_matrix(t, q, s)
        parent = m.joints[j][1]
        mats.append(mul34(mats[parent], local) if parent >= 0 else local)
    return mats
