#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Cooks a level: a .map and the manifest beside it, <content>/baseq3/maps/<level>.level.json
(#145, step 5 of #41).

    python3 tools/assets/cook_level.py --content tests/assets/content --level kqprops1 --out /tmp/level
    python3 tools/assets/cook_level.py --content tests/assets/content --level kqprops1 --out /tmp/level --check

The .map stays the brush source, edited in TrenchBroom or Radiant, and keeps
the point entities (spawns, items, lights). The manifest adds what a .map
can't hold: props cooked from glTF, their physics materials, and the cook's
settings. The cook writes a generated .map (the source, plus one misc_model
entity for each prop) into its work copy and cooks that with cook_map.py, so
a manifest without props cooks to the same bytes as its .map alone.

The manifest (JSON; every key below is the only one allowed where it is):

  {
    "format": 1,
    "map": "kqcook1.map",                  the source .map, beside the manifest
    "cook": {"models": {"scale": 64}},     optional; game units per glTF unit (default 64)
    "materials": {                         optional
      "wood": {"friction": 0.6, "restitution": 0.2, "density": 600, "sound": "wood"}
    },
    "surfaces": [                          optional; the first that matches wins
      {"shader": "textures/kqcook/floor*", "material": "wood"}
    ],
    "props": [                             optional; in this order in the generated .map
      {"id": "panel", "model": "models/kqprop.gltf",
       "origin": [0, 448, 0], "angles": [0, 180, 0], "scale": 1,
       "body": {"type": "static", "material": "wood"}}
    ]
  }

  materials  friction (0 to 1000), restitution (0 to 1) and density (0 to 1e6
             kg/m^3, not 0)
             for the physics, and sound, the acoustic material the audio
             uses for the surface: one of SOUND_CLASSES, the names in
             spg_acoustics in code/client/snd_geometry.c (spMaterial_t).
  surfaces   the level geometry's materials, for physics and sound alike: each
             brush and curved surface whose shader matches a pattern (1-63
             letters, digits, _ . - / and *, which matches any run of
             characters; case ignored) is made of that material, the first
             match winning. Unmatched ones keep the game's defaults, and
             the audio's guess from their flags and names. In the props
             file in this order, each with its material's fields, for the
             game to hand to the engine (PB_SET_MAP_MATERIALS in
             code/physics/phys_batch.h); the audio reads them from it itself
             (code/client/snd_sp_surfaces.c). At most MAX_SURFACES, the
             engine's limit; both refuse a longer list.
  props      id: letters, digits, _ and -, unique. model: a .gltf or .glb
             under the content root, as a normalised path of letters,
             digits, _ . - and / (its buffer files too). origin in game
             units (within +-65536); angles pitch, yaw, roll in degrees
             (within +-360; optional, default 0 0 0); scale (1/1024 to 1024;
             optional, default 1). Numbers are rounded to six decimals, as
             the .map carries them, everywhere. body.type: "static", solid
             and baked into the BSP (q3map2 clips it from its triangles), or
             "none", baked but not solid (unless its shader has
             q3map_clipModel); body.material names a material. Props are
             static models cooked to MD3, at models/level/<level>/<model
             path without its extension>.md3 (under 64 characters; two
             models that would share one, ignoring case, are refused).
             Moving props need game code and come later.

The level name is 1-48 letters, digits, _ and -.

Writes, beside cook_map.py's <out>/maps/<level>.bsp and .aas:
  <out>/maps/<level>.props.json  each prop's cooked model, place, body type and
                                 its material's fields, and the surfaces (if
                                 any) with theirs, for the game (which
                                 doesn't read it yet) and the audio (the
                                 surfaces)
  <out>/<level>.map              the generated .map
and adds to <out>/cook.json a "level" entry: the SHA-256 of everything in the
content's baseq3 the cook copies (the manifest, the .map, shaders, textures;
not other levels' maps), each prop's glTF file and buffers, the cooker's own
scripts, the generated .map and the cooked models. --check (given the same
--tools and --bspc) says what changed since: those sources, the map tools'
commits and compilers, and the cooked files themselves. The models are cooked
before anything in <out> is touched, and cook.json is removed first and
written last, so a failed cook never leaves a record that looks good. Output JSON is written with sorted keys; props stay
in manifest order. Unknown keys, wrong types and missing files are refused.

Exit status 0 cooked (or, with --check, up to date), 1 the cook failed (or is
out of date), 2 setup missing or the manifest refused.
"""

import argparse
import json
import math
import os
import posixpath
import re
import shutil
import sys
import tempfile
import urllib.parse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cook_map  # noqa: E402
import cook_model  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
FORMAT = 1
MAX_SURFACES = 256        # PB_MAX_MAP_MATERIALS (code/physics/phys_batch.h): the physics and the audio refuse more
# spMaterial_t / spg_acoustics' names in code/client/snd_local.h and snd_geometry.c, in their order
# PB_MATERIAL_PATTERN (code/physics/phys_batch.h) is 64 bytes with the NUL.
# These are used with fullmatch: $ alone would let a final newline through
SHADER_PATTERN_RE = re.compile(r"^[A-Za-z0-9_./*-]{1,63}$")
SOUND_CLASSES = ("stone", "metal", "wood", "glass", "tile", "soft", "fabric")
BODY_TYPES = {"static": 2, "none": 0}  # misc_model spawnflags: 2, q3map2 clips the model from its triangles
DEFAULT_SCALE = 64.0
ID_RE = re.compile(r"^[A-Za-z0-9_-]{1,48}$")
PATH_RE = re.compile(r"^[A-Za-z0-9_.-]+(/[A-Za-z0-9_.-]+)*$")
MAX_QPATH = 64            # the engine's and q3map2's game path limit, with its terminating zero
WORLD = 65536.0           # origins beyond the world's extent are refused
SCALE_RANGE = (1 / 1024, 1024.0)
COOKER_FILES = ("build_maptools.py", "cook_level.py", "cook_map.py", "cook_model.py", "gltf.py")


class ManifestError(Exception):
    pass


def check_level(level):
    if not isinstance(level, str) or not ID_RE.fullmatch(level):
        raise ManifestError(f"level {level!r}: names are 1-48 letters, digits, _ and -")


def manifest_path(content, level):
    check_level(level)
    return os.path.join(os.path.abspath(content), "baseq3", "maps", level + ".level.json")


def _keys(obj, where, required, optional=()):
    if not isinstance(obj, dict):
        raise ManifestError(f"{where} must be an object")
    unknown = sorted(set(obj) - set(required) - set(optional))
    if unknown:
        raise ManifestError(f"{where}: unknown key {unknown[0]!r}")
    missing = [k for k in required if k not in obj]
    if missing:
        raise ManifestError(f"{where}: missing {missing[0]!r}")


def _number(v, where, lo=None, hi=None, lo_open=False):
    """A finite number within [lo, hi] (or (lo, hi]), rounded as the generated .map writes it."""
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        raise ManifestError(f"{where} must be a number")
    try:
        f = float(v)
    except OverflowError:
        raise ManifestError(f"{where} is too large") from None
    if not math.isfinite(f):
        raise ManifestError(f"{where} must be finite")
    if lo is not None and (f <= lo if lo_open else f < lo):
        raise ManifestError(f"{where} must be {'more than' if lo_open else 'at least'} {lo:g}")
    if hi is not None and f > hi:
        raise ManifestError(f"{where} must be at most {hi:g}")
    # the .map and the props file carry the same value: the one q3map2 reads
    f = float(number(f))
    if lo is not None and lo_open and f <= lo:
        raise ManifestError(f"{where} rounds to {lo:g} at six decimals")
    return f


def _vector(v, where, limit):
    if not isinstance(v, list) or len(v) != 3:
        raise ManifestError(f"{where} must be a list of three numbers")
    return [_number(x, where, -limit, limit) for x in v]


def _name(v, where, choices):
    if not isinstance(v, str) or v not in choices:
        raise ManifestError(f"{where} {v!r} isn't one of {', '.join(choices)}")
    return v


def _inside(root, rel, where):
    """rel (a normalised /-separated path of letters, digits, _ . -) under root, as an absolute path."""
    if not isinstance(rel, str) or not PATH_RE.fullmatch(rel) or posixpath.normpath(rel) != rel or \
            rel.split("/")[0] == "..":
        raise ManifestError(f"{where} {rel!r} must be a normalised relative path of letters, digits, "
                            "_ . - and / separators")
    root = os.path.realpath(root)
    path = os.path.realpath(os.path.join(root, *rel.split("/")))
    if os.path.commonpath([path, root]) != root:
        raise ManifestError(f"{where} {rel!r} leaves {root}")
    if not os.path.isfile(path):
        raise ManifestError(f"{where}: no {path}")
    return path


def _no_duplicates(pairs):
    seen = {}
    for k, v in pairs:
        if k in seen:
            raise ManifestError(f"key {k!r} appears twice in one object")
        seen[k] = v
    return seen


def gltf_files(content, rel, src):
    """{content-relative path: absolute path} of a glTF file and the buffers it reads from files."""
    files = {rel: src}
    if src.lower().endswith(".glb"):
        with open(src, "rb") as f:
            head = f.read(20)
        if len(head) == 20 and head[:4] == b"glTF" and head[16:20] == b"JSON":
            with open(src, "rb") as f:
                f.seek(20)
                text = f.read(int.from_bytes(head[12:16], "little"))
            try:
                doc = json.loads(text.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError) as e:
                raise ManifestError(f"{rel}: {e}") from None
            if any(isinstance(b, dict) and "uri" in b for b in doc.get("buffers", [])):
                raise ManifestError(f"{rel}: a .glb with buffers in other files; keep them in the .glb")
    elif src.lower().endswith(".gltf"):
        try:
            with open(src, encoding="utf-8") as f:
                doc = json.load(f)
            buffers = doc.get("buffers", []) if isinstance(doc, dict) else []
        except (UnicodeDecodeError, json.JSONDecodeError) as e:
            raise ManifestError(f"{rel}: {e}") from None
        for b in buffers:
            uri = b.get("uri") if isinstance(b, dict) else None
            if isinstance(uri, str) and not uri.startswith("data:"):
                brel = posixpath.normpath(posixpath.join(posixpath.dirname(rel), urllib.parse.unquote(uri)))
                files[brel] = _inside(content, brel, f"{rel}: buffer")
    return files


def load_manifest(content, level):
    """The manifest, checked, with its paths resolved."""
    content = os.path.abspath(content)
    path = manifest_path(content, level)
    if not os.path.isfile(path):
        raise FileNotFoundError(f"no {path}")
    where = os.path.basename(path)
    with open(path, "rb") as f:
        raw = f.read()
    try:
        doc = json.loads(raw.decode("utf-8"), object_pairs_hook=_no_duplicates)
    except (UnicodeDecodeError, json.JSONDecodeError, RecursionError) as e:
        raise ManifestError(f"{where}: {e}") from None
    _keys(doc, where, ("format", "map"), ("cook", "materials", "surfaces", "props"))
    if type(doc["format"]) is not int or doc["format"] != FORMAT:
        raise ManifestError(f"{where}: format {doc['format']!r}; this cooker reads format {FORMAT}")
    maps_dir = os.path.dirname(path)
    if not isinstance(doc["map"], str) or "/" in doc["map"] or not doc["map"].endswith(".map"):
        raise ManifestError(f"{where}: map must be a .map file name beside the manifest")
    source_map = _inside(maps_dir, doc["map"], f"{where}: map")

    cook = doc.get("cook", {})
    _keys(cook, f"{where}: cook", (), ("models",))
    models = cook.get("models", {})
    _keys(models, f"{where}: cook.models", (), ("scale",))
    scale = _number(models.get("scale", DEFAULT_SCALE), f"{where}: cook.models.scale", *SCALE_RANGE)

    materials = {}
    mats = doc.get("materials", {})
    if not isinstance(mats, dict):
        raise ManifestError(f"{where}: materials must be an object")
    for name, m in mats.items():
        w = f"{where}: material {name!r}"
        if not ID_RE.fullmatch(name):
            raise ManifestError(f"{w}: names are 1-48 letters, digits, _ and -")
        _keys(m, w, ("friction", "restitution", "density", "sound"))
        materials[name] = {"friction": _number(m["friction"], f"{w}: friction", 0, 1000),
                           "restitution": _number(m["restitution"], f"{w}: restitution", 0, 1),
                           "density": _number(m["density"], f"{w}: density", 0, 1e6, lo_open=True),
                           "sound": _name(m["sound"], f"{w}: sound", SOUND_CLASSES)}

    surfaces = []
    slist = doc.get("surfaces", [])
    if not isinstance(slist, list):
        raise ManifestError(f"{where}: surfaces must be a list")
    if len(slist) > MAX_SURFACES:
        raise ManifestError(f"{where}: {len(slist)} surfaces; the engine takes at most {MAX_SURFACES}")
    for k, s in enumerate(slist):
        w = f"{where}: surfaces[{k}]"
        _keys(s, w, ("shader", "material"))
        if not isinstance(s["shader"], str) or not SHADER_PATTERN_RE.fullmatch(s["shader"]):
            raise ManifestError(f"{w}: shader must be 1-63 letters, digits, _ . - / and *")
        if not isinstance(s["material"], str) or s["material"] not in materials:
            raise ManifestError(f"{w}: no material {s['material']!r}")
        surfaces.append({"shader": s["shader"], "material": s["material"]})

    props, ids, cooked = [], set(), {}
    plist = doc.get("props", [])
    if not isinstance(plist, list):
        raise ManifestError(f"{where}: props must be a list")
    for k, p in enumerate(plist):
        w = f"{where}: props[{k}]"
        _keys(p, w, ("id", "model", "origin", "body"), ("angles", "scale"))
        if not isinstance(p["id"], str) or not ID_RE.fullmatch(p["id"]):
            raise ManifestError(f"{w}: id must be 1-48 letters, digits, _ and -")
        if p["id"] in ids:
            raise ManifestError(f"{w}: id {p['id']!r} is used twice")
        ids.add(p["id"])
        w = f"{where}: prop {p['id']!r}"
        if not isinstance(p["model"], str) or os.path.splitext(p["model"])[1].lower() not in (".gltf", ".glb"):
            raise ManifestError(f"{w}: model must be a .gltf or .glb file")
        src = _inside(content, p["model"], f"{w}: model")
        game_path = cooked_model(level, p["model"])
        if len(game_path) >= MAX_QPATH:
            raise ManifestError(f"{w}: its cooked model {game_path} is longer than the engine's "
                                f"{MAX_QPATH - 1} characters; shorten the level name or the model's path")
        other = cooked.setdefault(game_path.lower(), p["model"])
        if other != p["model"]:
            raise ManifestError(f"{w}: {p['model']} and {other} would both cook to {game_path} "
                                "(game paths ignore case)")
        body = p["body"]
        _keys(body, f"{w}: body", ("type", "material"))
        _name(body["type"], f"{w}: body type", tuple(BODY_TYPES))
        if not isinstance(body["material"], str) or body["material"] not in materials:
            raise ManifestError(f"{w}: no material {body['material']!r}")
        props.append({"id": p["id"], "model": p["model"], "source": src,
                      "files": gltf_files(content, p["model"], src),
                      "origin": _vector(p["origin"], f"{w}: origin", WORLD),
                      "angles": _vector(p.get("angles", [0, 0, 0]), f"{w}: angles", 360),
                      "scale": _number(p.get("scale", 1), f"{w}: scale", *SCALE_RANGE),
                      "body": {"type": body["type"], "material": body["material"]}})
    return {"path": path, "map": doc["map"], "source_map": source_map, "scale": scale,
            "materials": materials, "surfaces": surfaces, "props": props}


def number(v):
    """A number as the generated .map writes it: six decimals at most, no exponent, the same every time."""
    text = f"{v:.6f}".rstrip("0").rstrip(".")
    return "0" if text in ("-0", "") else text


def cooked_model(level, rel):
    """The game path of a prop's cooked model: models/level/<level>/<its path without the extension>.md3."""
    return f"models/level/{level}/{posixpath.splitext(rel)[0]}.md3"


def generate_map(level, man):
    """The generated .map's bytes: the source's, then a misc_model for each prop."""
    with open(man["source_map"], "rb") as f:
        data = f.read()
    if not man["props"]:
        return data
    out = [data if data.endswith(b"\n") else data + b"\n",
           f"// props from {level}.level.json, added by tools/assets/cook_level.py\n".encode()]
    for p in man["props"]:
        keys = [("classname", "misc_model"), ("model", cooked_model(level, p["model"])),
                ("origin", " ".join(number(x) for x in p["origin"])),
                ("angles", " ".join(number(x) for x in p["angles"])),
                ("modelscale", number(p["scale"])), ("spawnflags", str(BODY_TYPES[p["body"]["type"]])),
                ("_kqprop", p["id"])]
        out.append(b"{\n" + b"".join(f'"{k}" "{v}"\n'.encode() for k, v in keys) + b"}\n")
    return b"".join(out)


def props_file(level, man):
    """<level>.props.json's bytes: what the game needs of each prop."""
    doc = {"format": FORMAT, "level": level,
           "props": [{"id": p["id"], "model": cooked_model(level, p["model"]), "origin": p["origin"],
                      "angles": p["angles"], "scale": p["scale"], "body": p["body"]["type"],
                      "material": dict(man["materials"][p["body"]["material"]], name=p["body"]["material"])}
                     for p in man["props"]]}
    if man["surfaces"]:
        doc["surfaces"] = [{"shader": s["shader"], "material": dict(man["materials"][s["material"]], name=s["material"])}
                           for s in man["surfaces"]]
    return (json.dumps(doc, indent=2, sort_keys=True) + "\n").encode()


def sources(content, level, man):
    """{content-relative path: SHA-256} of everything the cook reads besides the map tools: all of
    baseq3 that cook_map copies (shaders and textures included) except other levels' maps and
    manifests, and each prop's glTF file and buffers."""
    content = os.path.abspath(content)
    base = os.path.join(content, "baseq3")
    maps = os.path.join(base, "maps")
    ours = {os.path.realpath(man["path"]), os.path.realpath(man["source_map"])}
    files = {}
    # the files cook_map copies (it follows links); dotfiles (.DS_Store, editor files) are skipped
    for folder, dirs, names in os.walk(base, followlinks=True):
        dirs[:] = sorted(d for d in dirs if not d.startswith("."))
        for n in names:
            if n.startswith("."):
                continue
            full = os.path.join(folder, n)
            if os.path.realpath(folder) == os.path.realpath(maps) and os.path.realpath(full) not in ours:
                continue
            files[os.path.relpath(full, content).replace(os.sep, "/")] = cook_map.sha256(full)
    for p in man["props"]:
        for rel, full in p["files"].items():
            files[rel] = cook_map.sha256(full)
    return dict(sorted(files.items()))


def cooker():
    return {name: cook_map.sha256(os.path.join(HERE, name)) for name in COOKER_FILES}


def cook_models(level, man, dest_root):
    """Cooks each prop's model to MD3 under dest_root (a baseq3 folder); returns {game path: SHA-256}."""
    models = {}
    for p in man["props"]:
        game_path = cooked_model(level, p["model"])
        if game_path in models:
            continue
        dest = os.path.join(dest_root, *game_path.split("/"))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        try:
            models[game_path] = cook_model.cook(p["source"], dest, man["scale"])
        except Exception as e:  # noqa: BLE001  any failure reading the glTF file is the prop's
            raise cook_map.CookError(f"prop {p['id']!r}: {e}") from None
    return dict(sorted(models.items()))


def cook(content, level, out, tools_dir=cook_map.DEFAULT_TOOLS, bspc="upstream"):
    """Cooks <content>/baseq3/maps/<level>.level.json into <out>; returns the cook.json record."""
    man = load_manifest(content, level)
    generated = generate_map(level, man)
    out = os.path.abspath(out)
    # the models first, so a bad one stops the cook before the previous cook in <out> is touched
    staging = tempfile.mkdtemp(prefix="kqlevel-")
    try:
        models = cook_models(level, man, staging)

        def prepare(work_baseq3):
            with open(os.path.join(work_baseq3, "maps", level + ".map"), "wb") as f:
                f.write(generated)
            for game_path in models:
                dest = os.path.join(work_baseq3, *game_path.split("/"))
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                shutil.copyfile(os.path.join(staging, *game_path.split("/")), dest)
            entry = {"level": {"manifest": os.path.basename(man["path"]), "sources": sources(content, level, man),
                               "cooker": cooker(), "generated_map": cook_map.hashlib.sha256(generated).hexdigest(),
                               "models": models}}
            return entry, {level + ".props.json": props_file(level, man)}

        generated_path = os.path.join(out, level + ".map")
        if os.path.isfile(generated_path):
            os.remove(generated_path)
        record = cook_map.cook(content, level, out, tools_dir, bspc, prepare=prepare)
    finally:
        shutil.rmtree(staging, ignore_errors=True)
    with open(generated_path, "wb") as f:
        f.write(generated)
    return record


def check(content, level, out, tools_dir=cook_map.DEFAULT_TOOLS, bspc="upstream"):
    """What changed since <out> was cooked: a list of reasons, empty when it is up to date."""
    out = os.path.abspath(out)
    record_path = os.path.join(out, "cook.json")
    try:
        check_level(level)
        with open(record_path, encoding="utf-8") as f:
            record = json.load(f)
        old = record["level"]
        old_sources, old_cooker, files = old["sources"], old["cooker"], record["files"]
        if not all(isinstance(x, dict) for x in (old_sources, old_cooker, files)):
            raise TypeError("sources, cooker and files must be objects")
        if record.get("map") != level:
            return [f"{record_path} isn't a cook of level {level}"]
    except FileNotFoundError:
        return [f"no {record_path}"]
    except (ManifestError, OSError, ValueError, KeyError, TypeError) as e:
        return [f"{record_path} can't be read as a level cook: {type(e).__name__}: {e}"]
    try:
        man = load_manifest(content, level)
        now = sources(content, level, man)
    except (ManifestError, FileNotFoundError) as e:
        return [f"the manifest can't be read now: {e}"]
    reasons = []
    for path in sorted(set(old_sources) | set(now)):
        if path not in now:
            reasons.append(f"{path} is no longer used")
        elif path not in old_sources:
            reasons.append(f"{path} is new")
        elif old_sources[path] != now[path]:
            reasons.append(f"{path} changed")
    for name, digest in cooker().items():
        if old_cooker.get(name) != digest:
            reasons.append(f"tools/assets/{name} changed")
    # the map tools: the pinned commits, the compilers they were built with, and which bspc
    want_tools = {name: cook_map.TOOLS[name]["commit"] for name in sorted(cook_map.TOOLS)}
    want_compilers = cook_map.compilers(tools_dir)
    if bspc == "engine":
        want_tools["bspc"] = "engine"
        want_compilers.pop("bspc", None)
        try:
            _, want_compilers["bspc"], build = cook_map.engine_bspc()
            # conservative: uncommitted changes to bspc's sources (or no git) always count
            if record.get("bspc_build", {}).get("sources") != build["sources"] or build["modified"] is not False \
                    or build["sources"] is None:
                reasons.append("the engine's bspc sources aren't those of this cook (or have uncommitted changes)")
        except FileNotFoundError as e:
            reasons.append(str(e))
    if record.get("tools") != want_tools:
        reasons.append(f"cooked with map tools {record.get('tools')}, not {want_tools}")
    elif record.get("compilers") != want_compilers:
        reasons.append(f"map tools built with {record.get('compilers')}, now {want_compilers}")
    for name, digest in files.items():
        path = os.path.join(out, "maps", name)
        if not os.path.isfile(path) or cook_map.sha256(path) != digest:
            reasons.append(f"maps/{name} isn't the file this cook wrote")
    generated = os.path.join(out, level + ".map")
    if not os.path.isfile(generated) or cook_map.sha256(generated) != old.get("generated_map"):
        reasons.append(f"{level}.map isn't the .map this cook generated")
    return reasons


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--content", required=True, help="game-data root holding baseq3/maps/<level>.level.json")
    ap.add_argument("--level", required=True, help="level name, without .level.json")
    ap.add_argument("--out", required=True, help="output folder, as cook_map.py's")
    ap.add_argument("--tools", default=cook_map.DEFAULT_TOOLS, help="the --prefix given to build_maptools.py")
    ap.add_argument("--bspc", choices=cook_map.BSPC_CHOICES, default="upstream")
    ap.add_argument("--check", action="store_true", help="only say whether --out is up to date")
    args = ap.parse_args()
    if args.check:
        reasons = check(args.content, args.level, args.out, args.tools, args.bspc)
        for r in reasons:
            print(f"out of date: {r}")
        if not reasons:
            print("up to date")
        return 1 if reasons else 0
    try:
        record = cook(args.content, args.level, args.out, args.tools, args.bspc)
    except (FileNotFoundError, ManifestError) as e:
        print(e, file=sys.stderr)
        return 2
    except cook_map.CookError as e:
        print(f"cook failed: {e}", file=sys.stderr)
        return 1
    for name, digest in record["files"].items():
        print(f"{digest}  {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
