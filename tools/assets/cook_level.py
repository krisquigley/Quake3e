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
    "props": [                             optional; in this order in the generated .map
      {"id": "panel", "model": "models/kqprop.gltf",
       "origin": [0, 448, 0], "angles": [0, 180, 0], "scale": 1,
       "body": {"type": "static", "material": "wood"}}
    ]
  }

  materials  friction (>= 0), restitution (0 to 1) and density (> 0, kg/m^3)
             for the physics, and sound, the acoustic material the audio
             uses for the surface: one of SOUND_CLASSES, the names of
             spg_acoustics in code/client/snd_geometry.c (spMaterial_t).
  props      id: letters, digits, _ and -, unique. model: a .gltf or .glb
             under the content root. origin in game units; angles pitch,
             yaw, roll in degrees (optional, default 0 0 0); scale (optional,
             default 1). body.type: "static", solid and baked into the BSP
             (q3map2 clips it from its triangles), or "none", baked but not
             solid; body.material names a material. Props are static models
             cooked to MD3 (models/level/<level>/<model path>.md3 in the
             work copy); moving props need game code and come later.

Writes, beside cook_map.py's <out>/maps/<level>.bsp and .aas:
  <out>/maps/<level>.props.json  each prop's cooked model, place, body type and
                                 its material's fields, for the game (nothing
                                 reads it yet)
  <out>/<level>.map              the generated .map
and adds to <out>/cook.json a "level" entry: the SHA-256 of the manifest, the
.map, each prop's glTF file and the cooker's own scripts, so --check can tell
when a cook is out of date. Output JSON is written with sorted keys; props stay
in manifest order. Unknown keys, wrong types and missing files are refused.

Exit status 0 cooked (or, with --check, up to date), 1 the cook failed (or is
out of date), 2 setup missing or the manifest refused.
"""

import argparse
import json
import math
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cook_map  # noqa: E402
import cook_model  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
FORMAT = 1
# spMaterial_t / spg_acoustics in code/client/snd_local.h and snd_geometry.c, in their order
SOUND_CLASSES = ("stone", "metal", "wood", "glass", "tile", "soft", "fabric")
BODY_TYPES = {"static": 2, "none": 0}  # misc_model spawnflags: 2, q3map2 clips the model from its triangles
DEFAULT_SCALE = 64.0
ID_RE = re.compile(r"^[A-Za-z0-9_-]{1,48}$")
COOKER_FILES = ("cook_level.py", "cook_model.py", "gltf.py", "cook_map.py")


class ManifestError(Exception):
    pass


def manifest_path(content, level):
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
    if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
        raise ManifestError(f"{where} must be a number")
    if lo is not None and (v <= lo if lo_open else v < lo):
        raise ManifestError(f"{where} must be {'more than' if lo_open else 'at least'} {lo}")
    if hi is not None and v > hi:
        raise ManifestError(f"{where} must be at most {hi}")
    return float(v)


def _vector(v, where):
    if not isinstance(v, list) or len(v) != 3:
        raise ManifestError(f"{where} must be a list of three numbers")
    return [_number(x, where) for x in v]


def _inside(root, rel, where):
    """rel (a /-separated path under root) as an absolute path; refuses anything that leaves root."""
    if not isinstance(rel, str) or not rel or rel.startswith("/") or "\\" in rel:
        raise ManifestError(f"{where} must be a relative path with / separators")
    path = os.path.realpath(os.path.join(root, rel))
    if os.path.commonpath([path, os.path.realpath(root)]) != os.path.realpath(root):
        raise ManifestError(f"{where} {rel!r} leaves {root}")
    if not os.path.isfile(path):
        raise ManifestError(f"{where}: no {path}")
    return path


def load_manifest(content, level):
    """The manifest, checked, with its paths resolved."""
    content = os.path.abspath(content)
    path = manifest_path(content, level)
    if not os.path.isfile(path):
        raise FileNotFoundError(f"no {path}")
    with open(path, encoding="utf-8") as f:
        try:
            doc = json.load(f, object_pairs_hook=_no_duplicates)
        except json.JSONDecodeError as e:
            raise ManifestError(f"{path}: {e}") from None
    where = os.path.basename(path)
    _keys(doc, where, ("format", "map"), ("cook", "materials", "props"))
    if isinstance(doc["format"], bool) or doc["format"] != FORMAT:
        raise ManifestError(f"{where}: format {doc['format']!r}; this cooker reads format {FORMAT}")
    maps_dir = os.path.dirname(path)
    if not isinstance(doc["map"], str) or "/" in doc["map"] or not doc["map"].endswith(".map"):
        raise ManifestError(f"{where}: map must be a .map file name beside the manifest")
    source_map = _inside(maps_dir, doc["map"], f"{where}: map")

    cook = doc.get("cook", {})
    _keys(cook, f"{where}: cook", (), ("models",))
    models = cook.get("models", {})
    _keys(models, f"{where}: cook.models", (), ("scale",))
    scale = _number(models.get("scale", DEFAULT_SCALE), f"{where}: cook.models.scale", 0, lo_open=True)

    materials = {}
    mats = doc.get("materials", {})
    if not isinstance(mats, dict):
        raise ManifestError(f"{where}: materials must be an object")
    for name, m in mats.items():
        w = f"{where}: material {name!r}"
        if not ID_RE.match(name):
            raise ManifestError(f"{w}: names are letters, digits, _ and -")
        _keys(m, w, ("friction", "restitution", "density", "sound"))
        if m["sound"] not in SOUND_CLASSES:
            raise ManifestError(f"{w}: sound {m['sound']!r} isn't one of {', '.join(SOUND_CLASSES)}")
        materials[name] = {"friction": _number(m["friction"], f"{w}: friction", 0),
                           "restitution": _number(m["restitution"], f"{w}: restitution", 0, 1),
                           "density": _number(m["density"], f"{w}: density", 0, lo_open=True),
                           "sound": m["sound"]}

    props, ids = [], set()
    plist = doc.get("props", [])
    if not isinstance(plist, list):
        raise ManifestError(f"{where}: props must be a list")
    for k, p in enumerate(plist):
        w = f"{where}: props[{k}]"
        _keys(p, w, ("id", "model", "origin", "body"), ("angles", "scale"))
        if not isinstance(p["id"], str) or not ID_RE.match(p["id"]):
            raise ManifestError(f"{w}: id must be 1-48 letters, digits, _ and -")
        if p["id"] in ids:
            raise ManifestError(f"{w}: id {p['id']!r} is used twice")
        ids.add(p["id"])
        w = f"{where}: prop {p['id']!r}"
        if not isinstance(p["model"], str) or os.path.splitext(p["model"])[1].lower() not in (".gltf", ".glb"):
            raise ManifestError(f"{w}: model must be a .gltf or .glb file")
        src = _inside(content, p["model"], f"{w}: model")
        body = p["body"]
        _keys(body, f"{w}: body", ("type", "material"))
        if body["type"] not in BODY_TYPES:
            raise ManifestError(f"{w}: body type {body['type']!r} isn't one of {', '.join(BODY_TYPES)}")
        if body["material"] not in materials:
            raise ManifestError(f"{w}: no material {body['material']!r}")
        props.append({"id": p["id"], "model": p["model"], "source": src,
                      "origin": _vector(p["origin"], f"{w}: origin"),
                      "angles": _vector(p.get("angles", [0, 0, 0]), f"{w}: angles"),
                      "scale": _number(p.get("scale", 1), f"{w}: scale", 0, lo_open=True),
                      "body": {"type": body["type"], "material": body["material"]}})
    return {"path": path, "map": doc["map"], "source_map": source_map, "scale": scale,
            "materials": materials, "props": props}


def _no_duplicates(pairs):
    seen = {}
    for k, v in pairs:
        if k in seen:
            raise ManifestError(f"key {k!r} appears twice in one object")
        seen[k] = v
    return seen


def number(v):
    """A number as the generated .map writes it: no exponent, no trailing zeros, the same every time."""
    text = f"{v:.6f}".rstrip("0").rstrip(".")
    return "0" if text in ("-0", "") else text


def cooked_model(level, rel):
    """The game path of a prop's cooked model: models/level/<level>/<its path, / as _, no extension>.md3."""
    return f"models/level/{level}/{os.path.splitext(rel)[0].replace('/', '_')}.md3"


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
    return (json.dumps(doc, indent=2, sort_keys=True) + "\n").encode()


def sources(content, level, man):
    """{content-relative path: SHA-256} of everything the cook reads besides the map tools."""
    content = os.path.abspath(content)
    rel = lambda p: os.path.relpath(p, content).replace(os.sep, "/")
    files = {rel(man["path"]): cook_map.sha256(man["path"]), rel(man["source_map"]): cook_map.sha256(man["source_map"])}
    for p in man["props"]:
        files[p["model"]] = cook_map.sha256(p["source"])
    return dict(sorted(files.items()))


def cooker():
    return {name: cook_map.sha256(os.path.join(HERE, name)) for name in COOKER_FILES}


def cook(content, level, out, tools_dir=cook_map.DEFAULT_TOOLS, bspc="upstream"):
    """Cooks <content>/baseq3/maps/<level>.level.json into <out>; returns the cook.json record."""
    man = load_manifest(content, level)
    generated = generate_map(level, man)

    def prepare(work_baseq3):
        with open(os.path.join(work_baseq3, "maps", level + ".map"), "wb") as f:
            f.write(generated)
        models = {}
        for p in man["props"]:
            game_path = cooked_model(level, p["model"])
            if game_path in models:
                continue
            dest = os.path.join(work_baseq3, *game_path.split("/"))
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            try:
                models[game_path] = cook_model.cook(p["source"], dest, man["scale"])
            except (cook_model.CookError, cook_model.GltfError, KeyError, IndexError, ValueError, TypeError,
                    struct.error) as e:
                raise cook_map.CookError(f"prop {p['id']!r}: {e}") from None
        entry = {"level": {"manifest": os.path.basename(man["path"]), "sources": sources(content, level, man),
                           "cooker": cooker(), "generated_map": cook_map.hashlib.sha256(generated).hexdigest(),
                           "models": dict(sorted(models.items()))}}
        return entry, {level + ".props.json": props_file(level, man)}

    record = cook_map.cook(content, level, out, tools_dir, bspc, prepare=prepare)
    with open(os.path.join(os.path.abspath(out), level + ".map"), "wb") as f:
        f.write(generated)
    return record


def check(content, level, out):
    """What changed since <out> was cooked: a list of reasons, empty when it is up to date."""
    record_path = os.path.join(os.path.abspath(out), "cook.json")
    if not os.path.isfile(record_path):
        return [f"no {record_path}"]
    with open(record_path, encoding="utf-8") as f:
        record = json.load(f)
    old = record.get("level")
    if not old or record.get("map") != level:
        return [f"{record_path} isn't a cook of level {level}"]
    reasons = []
    try:
        man = load_manifest(content, level)
        now = sources(content, level, man)
    except (ManifestError, FileNotFoundError) as e:
        return [f"the manifest can't be read now: {e}"]
    for path in sorted(set(old["sources"]) | set(now)):
        if path not in now:
            reasons.append(f"{path} is no longer used")
        elif path not in old["sources"]:
            reasons.append(f"{path} is new")
        elif old["sources"][path] != now[path]:
            reasons.append(f"{path} changed")
    for name, digest in cooker().items():
        if old["cooker"].get(name) != digest:
            reasons.append(f"tools/assets/{name} changed")
    for name, digest in record["files"].items():
        path = os.path.join(os.path.abspath(out), "maps", name)
        if not os.path.isfile(path) or cook_map.sha256(path) != digest:
            reasons.append(f"maps/{name} isn't the file this cook wrote")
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
        reasons = check(args.content, args.level, args.out)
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
