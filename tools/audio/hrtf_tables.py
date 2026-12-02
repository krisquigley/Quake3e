"""
The HRTF tables file (.hrtf) that hrtf_cook.py writes for the engine's own
renderers (#9 onwards). tools/audio/README.md describes the layout; this
module writes and reads it.

Little-endian throughout. A header, then chunks:

    char   magic[4]      "Q3HT"
    uint32 version       1
    uint32 rate          sample rate in Hz
    uint32 chunks        number of chunks that follow

    chunk:
    char   id[4]
    uint32 size          bytes that follow in this chunk, a multiple of 4
    uint32 type          1 float32, 2 int32, 3 UTF-8 text
    uint32 ndim
    uint32 dims[ndim]    row-major; for text, dims[0] is the byte count
    data                 text is padded with zero bytes to a multiple of 4

A reader skips chunks whose id it does not know, so later chunks are added
without a new version.
"""

import os
import struct

import numpy as np

MAGIC = b"Q3HT"
VERSION = 1
TYPES = {1: np.dtype("<f4"), 2: np.dtype("<i4")}
TEXT = 3

# Chunks this version writes: id -> (type, shape, meaning). Names in a shape
# are counts that agree across chunks: n directions, t triangles, b bands.
CHUNKS = {
    "NOTE": (TEXT, None, "where the file comes from, and the measured set's licence"),
    "DIRS": (1, ("n", 3), "measured directions as unit vectors: forward, left, up"),
    "HRIR": (1, ("n", 2, "taps"), "minimum-phase HRIRs, left then right, with no delay"),
    "DLAY": (1, ("n", 2), "per-ear delay in samples at the file's rate, left then right; the smallest is 0"),
    "TRIS": (2, ("t", 3), "triangles of directions, counter-clockwise seen from outside"),
    "TNBR": (2, ("t", 3), "the triangle across the edge opposite each vertex"),
    "TINV": (1, ("t", 3, 3), "inverse of the matrix whose columns are the triangle's directions"),
    "CELL": (2, ("el", "az"), "a triangle containing the centre of each 1 x 1 degree cell"),
    "DEC1": (1, (4, 2, "dtaps"), "order-1 Ambisonics binaural decoder: channel (ACN, N3D; sh.py), ear, tap"),
    "DEC3": (1, (16, 2, "dtaps"), "order-3 decoder, as DEC1"),
    "DEC5": (1, (36, 2, "dtaps"), "order-5 decoder, as DEC1"),
    "DLAT": (2, (1,), "samples the decoders add: a plane wave from a measured direction comes out DLAY + DLAT late"),
    "COHR": (1, ("b", 3), "diffuse-field interaural coherence per ERB band: low edge Hz, high edge Hz, coherence"),
    "NFRD": (1, ("nr",), "near field (#13, nearfield.py): source distances in m from the head's centre; the last is the set's own"),
    "NFTH": (1, ("nt",), "near field: angles in degrees between the source and the ear's axis, seen from the head's centre"),
    "NFLD": (1, ("nr", "nt", 3), "near field: each ear's first-order shelf for a source at that distance and angle, against the set's "
             "distance: gain at low frequencies (dB), at high frequencies (dB), corner (Hz) where the dB gain is half way"),
}


def _check(chunks):
    """Refuses unknown ids, wrong types and counts that disagree between chunks."""
    counts = {}
    for cid, value in chunks.items():
        if cid not in CHUNKS:
            raise ValueError(f"chunk {cid}: not in CHUNKS")
        ctype, shape, _ = CHUNKS[cid]
        if ctype == TEXT:
            if not isinstance(value, str):
                raise ValueError(f"chunk {cid}: expected text")
            continue
        if np.asarray(value).ndim != len(shape):
            raise ValueError(f"chunk {cid}: {np.asarray(value).ndim} dimensions, expected {len(shape)}")
        for name, size in zip(shape, np.shape(value)):
            want = counts.setdefault(name, size) if isinstance(name, str) else name
            if size != want:
                raise ValueError(f"chunk {cid}: {name} is {size}, expected {want}")


def write(path, rate, chunks):
    """Writes chunks (id -> array or text, in order) to path, through a temporary file."""
    _check(chunks)
    out = [MAGIC, struct.pack("<3I", VERSION, int(round(rate)), len(chunks))]
    for cid, value in chunks.items():
        ctype = CHUNKS[cid][0]
        if ctype == TEXT:
            data = value.encode("utf-8")
            dims = (len(data),)
            data += b"\0" * (-len(data) % 4)
        else:
            arr = np.ascontiguousarray(value, TYPES[ctype])
            dims, data = arr.shape, arr.tobytes()
        body = struct.pack("<2I", ctype, len(dims)) + struct.pack(f"<{len(dims)}I", *dims) + data
        out += [cid.encode("ascii"), struct.pack("<I", len(body)), body]
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(b"".join(out))
    os.replace(tmp, path)


def read(path):
    """Returns (rate, chunks): id -> numpy array or text, for every chunk in the file."""
    with open(path, "rb") as f:
        raw = f.read()
    if raw[:4] != MAGIC:
        raise ValueError(f"{path}: not an HRTF tables file")
    version, rate, count = struct.unpack_from("<3I", raw, 4)
    if version != VERSION:
        raise ValueError(f"{path}: version {version}, expected {VERSION}")
    chunks, at = {}, 16
    for _ in range(count):
        cid = raw[at:at + 4].decode("ascii")
        size, ctype, ndim = struct.unpack_from("<3I", raw, at + 4)
        dims = struct.unpack_from(f"<{ndim}I", raw, at + 16)
        start, end = at + 16 + 4 * ndim, at + 8 + size
        if size % 4 or end > len(raw):
            raise ValueError(f"{path}: chunk {cid} runs past the end of the file")
        if ctype == TEXT:
            chunks[cid] = raw[start:start + dims[0]].decode("utf-8")
        elif ctype in TYPES:
            count_ = int(np.prod(dims))
            chunks[cid] = np.frombuffer(raw, TYPES[ctype], count_, start).reshape(dims)
        else:
            raise ValueError(f"{path}: chunk {cid} has type {ctype}")
        at = end
    if at != len(raw):
        raise ValueError(f"{path}: {len(raw) - at} bytes after the last chunk")
    return rate, chunks
