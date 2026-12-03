#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Level cook tests (#145): tools/assets/cook_level.py on the test map kqcook1 and
its manifests in tests/assets/content/baseq3/maps.

    python3 tests/assets/run_level_tests.py
    python3 tests/assets/run_level_tests.py --only props
    python3 tests/assets/run_level_tests.py --bspc engine

Groups:
  noprops  kqcook1.level.json, a manifest without props: the generated .map
           must be kqcook1.map byte for byte, and its BSP and AAS must match
           the goldens of kqcook1 cooked from the .map alone
           (tests/assets/golden.json, as run_asset_tests.py's cook).
  props    kqprops1.level.json, kqcook1.map with two copies of kqprop.gltf
           from the model tests: one static and solid, one tilted (pitch,
           yaw, roll), scaled and not solid. Two cooks into different
           folders must be byte-identical (BSP, AAS, props file, generated
           .map, models). Read back from the BSP, each panel's corners must
           be where the manifest puts the glTF panel (placed here with the
           game's AnglesToAxis convention) and face as it does; the static
           prop must add clip brushes and the level with no solid prop none;
           the props file must carry each prop's place and material.
  load     the client loads kqprops1 with each renderer, headless, without
           sound, with the view set in front of the static prop (devmap,
           setviewpos): the AAS must load and the screenshot must show the
           red panel, square and centred. A control run of kqcook1 from the
           same view must show no red panel.
  stale    cooks kqprops1 from a copy of the content (the prop's buffer in a
           file of its own), then changes the manifest, the .map, the glTF
           file, its buffer, a shader, and the cooked BSP, props file and
           generated .map in turn: cook_level.py --check must call the cook up
           to date before, name each change after, and be up to date again
           once it is undone; it must also notice another bspc and a broken
           cook.json.
  refuse   manifests the cooker must refuse with a reason: unknown or
           repeated keys, wrong types, numbers out of range, missing,
           escaping or unsafe paths, two models with one cooked name, an
           unknown sound class or material, a moving body, a bad level name,
           a skinned model (by the model cook alone).

load needs the engine (make release) and the retail data (--basepath, default
~/Downloads/q3a) for the game code; nothing from it is copied into the repo.
Every group but refuse needs the pinned map tools
(tools/assets/build_maptools.py).

Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import base64
import json
import math
import os
import shutil
import struct
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tools", "assets"))
sys.path.insert(0, HERE)
import cook_level  # noqa: E402
import cook_map  # noqa: E402
import run_asset_tests as harness  # noqa: E402
import run_model_tests as models  # noqa: E402

CONTENT = os.path.join(HERE, "content")
MAPS = os.path.join(CONTENT, "baseq3", "maps")
PLAIN, PROPS = "kqcook1", "kqprops1"
# where load looks from: kqcook1's spawn at -256 448, looking along +x at the prop 256 units away
VIEW = (-256, 448, 24, 0)


def read_bsp(path):
    """The parts of a Quake III BSP the checks read: shaders, brushes, draw surfaces and vertices."""
    with open(path, "rb") as f:
        d = f.read()
    if d[:4] != b"IBSP" or struct.unpack_from("<i", d, 4)[0] != 46:
        raise ValueError(f"{path}: not a Quake III BSP")
    lump = lambda n: struct.unpack_from("<ii", d, 8 + 8 * n)
    ofs, size = lump(1)
    shaders = [d[ofs + 72 * k:ofs + 72 * k + 64].split(b"\0")[0].decode() for k in range(size // 72)]
    brushes = lump(8)[1] // 12
    ofs, size = lump(10)
    verts = [(struct.unpack_from("<3f", d, ofs + 44 * k), struct.unpack_from("<3f", d, ofs + 44 * k + 28))
             for k in range(size // 44)]
    ofs, size = lump(13)
    surfaces = []
    for k in range(size // 104):
        shader, _, kind, first, count = struct.unpack_from("<5i", d, ofs + 104 * k)
        surfaces.append({"shader": shaders[shader], "type": kind, "verts": verts[first:first + count]})
    return {"shaders": shaders, "brushes": brushes, "surfaces": surfaces}


def manifest(level):
    with open(os.path.join(MAPS, level + ".level.json"), encoding="utf-8") as f:
        return json.load(f)


def angles_to_axis(angles):
    """Forward, left and up for pitch, yaw, roll in degrees, as the game's AnglesToAxis gives them."""
    p, y, r = (math.radians(a) for a in angles)
    sp, cp, sy, cy, sr, cr = math.sin(p), math.cos(p), math.sin(y), math.cos(y), math.sin(r), math.cos(r)
    forward = [cp * cy, cp * sy, -sp]
    right = [-sr * sp * cy + cr * sy, -sr * sp * sy - cr * cy, -sr * cp]
    up = [cr * sp * cy + sr * sy, cr * sp * sy - sr * cy, cr * cp]
    return forward, [-c for c in right], up


def place(axis, v):
    return [axis[0][i] * v[0] + axis[1][i] * v[1] + axis[2][i] * v[2] for i in range(3)]


def expected_panel(prop, scale):
    """The kqprop panel's vertices and facing in the level, from the glTF file and the manifest."""
    ref = models.Reference(os.path.join(CONTENT, prop["model"]))
    node = next(i for i, n in enumerate(ref.nodes) if "mesh" in n)
    pos, nrm = models.gltf_vertices(ref, node)
    axis = angles_to_axis(prop.get("angles", [0, 0, 0]))
    s = prop.get("scale", 1) * scale / models.SCALE  # gltf_vertices scales by the model tests' 64
    corners = [[o + c for o, c in zip(prop["origin"], place(axis, [x * s for x in p]))] for p in pos]
    return corners, place(axis, nrm[0])


def box(points):
    return [min(p[i] for p in points) for i in range(3)], [max(p[i] for p in points) for i in range(3)]


def golden_entry(args):
    return harness.load_golden().get(harness.build_key(), {}).get(harness.golden_name(args))


def test_noprops(args, work, results):
    record = cook_level.cook(CONTENT, PLAIN, os.path.join(work, "out"), args.tools, args.bspc)
    with open(os.path.join(MAPS, PLAIN + ".map"), "rb") as f, \
            open(os.path.join(work, "out", PLAIN + ".map"), "rb") as g:
        same = f.read() == g.read()
    results.append({"case": "noprops/map", "pass": same,
                    "detail": "the generated .map is kqcook1.map" if same else "the generated .map differs"})
    want = golden_entry(args)
    if want is None:
        results.append({"case": "noprops/golden", "pass": False,
                        "detail": f"no golden {harness.golden_name(args)} for {harness.build_key()}; "
                                  "record it with run_asset_tests.py --update-golden"})
        return
    for name in (PLAIN + ".bsp", PLAIN + ".aas"):
        ok = record["files"][name] == want["files"][name]
        results.append({"case": f"noprops/{name}", "pass": ok,
                        "detail": f"{record['files'][name]}, as cooked from the .map alone" if ok else
                        f"{record['files'][name]}, golden {want['files'][name]}"})


def test_props(args, work, results):
    first = cook_level.cook(CONTENT, PROPS, os.path.join(work, "a"), args.tools, args.bspc)
    second = cook_level.cook(CONTENT, PROPS, os.path.join(work, "b", "deeper"), args.tools, args.bspc)
    gen = [cook_map.sha256(os.path.join(work, d, PROPS + ".map")) for d in ("a", os.path.join("b", "deeper"))]
    same = first["files"] == second["files"] and gen[0] == gen[1] and \
        first["level"]["models"] == second["level"]["models"]
    results.append({"case": "props/identical", "pass": same,
                    "detail": ", ".join(f"{n} {h[:12]}" for n, h in sorted(first["files"].items())) if same else
                    f"{first['files']} vs {second['files']}"})

    man = manifest(PROPS)
    scale = man.get("cook", {}).get("models", {}).get("scale", cook_level.DEFAULT_SCALE)
    bsp = read_bsp(os.path.join(work, "a", "maps", PROPS + ".bsp"))
    verts = [v for surf in bsp["surfaces"] if surf["shader"] == "kqmodel/red" for v in surf["verts"]]
    for prop in man["props"]:
        corners, facing = expected_panel(prop, scale)
        # this prop's vertices: those nearest its origin (the test props stand far apart)
        mine = [v for v in verts if min(man["props"], key=lambda q: sum(
            (a - b) ** 2 for a, b in zip(v[0], q["origin"]))) is prop]
        problems = []
        if len(mine) != len(corners):
            problems.append(f"{len(mine)} kqmodel/red vertices near it in the BSP, the panel has {len(corners)}")
        else:
            # every panel corner, placed as the manifest says, must be a vertex in the BSP
            err = max(min(math.dist(c, v[0]) for v in mine) for c in corners)
            if err > 0.05:
                problems.append(f"a corner is {err:.3g} units from the nearest BSP vertex")
            bad = [v[1] for v in mine if sum(a * b for a, b in zip(v[1], facing)) < 0.99]
            if bad:
                problems.append(f"{len(bad)} vertices don't face {[round(c, 3) for c in facing]}: {bad[0]}")
        results.append({"case": f"props/bsp/{prop['id']}", "pass": not problems,
                        "detail": "; ".join(problems) or
                        f"{len(mine)} vertices within {err:.2g} units of the panel at {prop['origin']}, angles "
                        f"{prop.get('angles', [0, 0, 0])}, scale {prop.get('scale', 1)}, facing "
                        f"{[round(c, 3) for c in facing]}"})

    cook_map.cook(CONTENT, PLAIN, os.path.join(work, "plain"), args.tools, args.bspc)
    plain = read_bsp(os.path.join(work, "plain", "maps", PLAIN + ".bsp"))
    added = bsp["brushes"] - plain["brushes"]
    # the same level with every prop's body "none": no clip brushes
    content = os.path.join(work, "content")
    shutil.copytree(CONTENT, content)
    loose = dict(man, props=[dict(p, body=dict(p["body"], type="none")) for p in man["props"]])
    with open(os.path.join(content, "baseq3", "maps", PROPS + ".level.json"), "w", encoding="utf-8") as f:
        json.dump(loose, f)
    cook_level.cook(content, PROPS, os.path.join(work, "loose"), args.tools, args.bspc)
    none = read_bsp(os.path.join(work, "loose", "maps", PROPS + ".bsp"))["brushes"] - plain["brushes"]
    static = sum(p["body"]["type"] == "static" for p in man["props"])
    results.append({"case": "props/solid", "pass": added > 0 and none == 0,
                    "detail": f"{static} static prop(s) add {added} clip brushes to the {plain['brushes']} of "
                              f"kqcook1; as \"none\" they add {none}"})

    with open(os.path.join(work, "a", "maps", PROPS + ".props.json"), encoding="utf-8") as f:
        cooked = json.load(f)
    num = lambda v: float(v) if not isinstance(v, str) else v
    want = {"format": 1, "level": PROPS, "props": [
        {"id": p["id"], "model": cook_level.cooked_model(PROPS, p["model"]),
         "origin": [float(x) for x in p["origin"]], "angles": [float(x) for x in p.get("angles", [0, 0, 0])],
         "scale": float(p.get("scale", 1)), "body": p["body"]["type"],
         "material": {k: num(v) for k, v in dict(man["materials"][p["body"]["material"]],
                                                   name=p["body"]["material"]).items()}}
        for p in man["props"]]}
    if man.get("surfaces"):
        want["surfaces"] = [{"shader": s["shader"], "material": {k: num(v) for k, v in dict(
            man["materials"][s["material"]], name=s["material"]).items()}} for s in man["surfaces"]]
    results.append({"case": "props/props.json", "pass": cooked == want,
                    "detail": ", ".join(f"{p['id']}: {p['material']['name']} ({p['material']['sound']})"
                                        for p in want["props"]) + "; surfaces " + ", ".join(
                        f"{s['shader']}: {s['material']['name']}" for s in want.get("surfaces", []))
                    if cooked == want else f"{cooked} vs {want}"})


def stage_home(work, name, cooked, level):
    home = os.path.join(work, name)
    base = os.path.join(home, "baseq3")
    os.makedirs(os.path.join(base, "maps"))
    os.makedirs(os.path.join(base, "scripts"))
    for ext in (".bsp", ".aas"):
        shutil.copy(os.path.join(cooked, "maps", level + ext), os.path.join(base, "maps"))
    for f in os.listdir(os.path.join(CONTENT, "baseq3", "scripts")):
        if f.endswith(".shader"):
            shutil.copy(os.path.join(CONTENT, "baseq3", "scripts", f), os.path.join(base, "scripts"))
    x, y, z, yaw = VIEW
    with open(os.path.join(base, "kqshot.cfg"), "w", encoding="utf-8") as f:
        f.write(f"wait 100\nsetviewpos {x} {y} {z} {yaw}\nwait 100\nwait 100\nscreenshot {level}\nwait 10\nquit\n")
    return home


def test_load(args, work, results):
    engine = harness.find_engine(dedicated=False)
    if not engine:
        results.append({"case": "load", "pass": False, "detail": "no client build; run make release"})
        return
    os.makedirs(work, exist_ok=True)
    cooked = {PROPS: os.path.join(work, "props"), PLAIN: os.path.join(work, "plain")}
    cook_level.cook(CONTENT, PROPS, cooked[PROPS], args.tools, args.bspc)
    cook_level.cook(CONTENT, PLAIN, cooked[PLAIN], args.tools, args.bspc)
    renderers = args.renderers.split(",")
    for renderer, level in [(r, PROPS) for r in renderers] + [(renderers[0], PLAIN)]:
        case = f"load/{renderer}" + ("" if level == PROPS else "/control")
        if renderer not in harness.RENDERER_LINES:
            results.append({"case": case, "pass": False, "detail": "unknown renderer"})
            continue
        home = stage_home(work, case.replace("/", "-"), cooked[level], level)
        cmd = harness.engine_cmd(args, engine, home) + [
            "+set", "cl_renderer", renderer, "+set", "r_mode", "-1", "+set", "r_customwidth", "640",
            "+set", "r_customheight", "480", "+set", "com_maxfps", "125", "+set", "cg_drawGun", "0",
            "+set", "cg_draw2D", "0", "+set", "cg_fov", "90", "+devmap", level, "+exec", "kqshot.cfg"]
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
        if f"loaded maps/{level}.aas" not in text:
            problems.append("the AAS didn't load")
        entered, wrote = text.find("entered the game"), text.find(f"Wrote screenshots/{level}.tga")
        if wrote < 0 or entered < 0 or wrote < entered:
            problems.append("the screenshot wasn't taken after entering the game")
        shot = os.path.join(home, "baseq3", "screenshots", level + ".tga")
        detail = ""
        if os.path.isfile(shot) and wrote >= 0:
            w, h, boxes = models.colour_boxes(shot)
            red = models.merge(boxes.get((models.RED, 0)), boxes.get((models.RED, 1)))
            if level == PROPS:
                if not red or red[0] < models.MODEL_PIXELS:
                    problems.append(f"no red panel: {boxes}")
                else:
                    bw, bh = red[2] - red[1] + 1, red[4] - red[3] + 1
                    centre = (red[1] + red[2]) / 2
                    if not 0.8 < bw / bh < 1.25:
                        problems.append(f"the panel is {bw}x{bh} px, not square")
                    if abs(centre - w / 2) > 0.05 * w:
                        problems.append(f"the panel is centred at x {centre:.0f}, not {w / 2:.0f}")
                    detail = f"red panel {bw}x{bh} px ({red[0]} px) centred at x {centre:.0f} of {w}"
            else:
                if red and red[0] >= models.MODEL_PIXELS:
                    problems.append(f"red without the prop: {boxes}")
                detail = "no prop-sized red"
        else:
            problems.append("no screenshot")
        results.append({"case": case, "pass": not problems, "detail": "; ".join(problems) or detail,
                        "log": os.path.join(home, "console.log")})


def test_stale(args, work, results):
    content = os.path.join(work, "content")
    shutil.copytree(CONTENT, content)
    # the prop's buffer as a file of its own, so a change to it alone can be tried
    gltf = os.path.join(content, "models", "kqprop.gltf")
    with open(gltf, encoding="utf-8") as f:
        doc = json.load(f)
    with open(os.path.join(content, "models", "kqprop.bin"), "wb") as f:
        f.write(base64.b64decode(doc["buffers"][0]["uri"].split(",", 1)[1]))
    doc["buffers"][0]["uri"] = "kqprop.bin"
    with open(gltf, "w", encoding="utf-8") as f:
        json.dump(doc, f)
    out = os.path.join(work, "out")
    cook_level.cook(content, PROPS, out, args.tools, args.bspc)
    with open(os.path.join(out, "cook.json"), encoding="utf-8") as f:
        sources = json.load(f)["level"]["sources"]
    man = manifest(PROPS)
    need = {f"baseq3/maps/{PROPS}.level.json", f"baseq3/maps/{man['map']}", "baseq3/scripts/kqcook.shader",
            "models/kqprop.gltf", "models/kqprop.bin"}
    stray = [k for k in sources if k.startswith("baseq3/maps/") and k not in need]
    results.append({"case": "stale/record", "pass": need <= set(sources) and not stray,
                    "detail": f"cook.json hashes {', '.join(sorted(sources))}" +
                    (f"; missing {sorted(need - set(sources))}" if not need <= set(sources) else "") +
                    (f"; other levels' files {stray}" if stray else "")})
    check = lambda bspc=args.bspc: cook_level.check(content, PROPS, out, args.tools, bspc)
    before = check()
    results.append({"case": "stale/fresh", "pass": not before, "detail": "; ".join(before) or "up to date"})

    def changed(name, path, edit, expect):
        full = os.path.join(content, path) if not path.startswith("OUT/") else os.path.join(out, path[4:])
        with open(full, "rb") as f:
            original = f.read()
        if edit is None:
            os.remove(full)
        else:
            with open(full, "wb") as f:
                f.write(edit(original))
        reasons = check()
        with open(full, "wb") as f:
            f.write(original)
        after = check()
        ok = any(expect in r for r in reasons) and not after
        results.append({"case": f"stale/{name}", "pass": ok,
                        "detail": f"{'; '.join(reasons) or 'called up to date'}" +
                        ("" if not after else f"; still out of date once undone: {after}")})

    changed("manifest", f"baseq3/maps/{PROPS}.level.json",
            lambda b: json.dumps(dict(man, props=[dict(man["props"][0], origin=[8, 448, 0])] +
                                      man["props"][1:])).encode(), f"{PROPS}.level.json changed")
    changed("map", f"baseq3/maps/{man['map']}", lambda b: b + b"\n// edited\n", f"{man['map']} changed")
    changed("gltf", "models/kqprop.gltf", lambda b: b.replace(b"\"name\"", b"\"name\" ", 1),
            "kqprop.gltf changed")
    changed("buffer", "models/kqprop.bin", lambda b: b[:-1] + bytes([b[-1] ^ 1]), "kqprop.bin changed")
    changed("shader", "baseq3/scripts/kqcook.shader", lambda b: b + b"\n", "kqcook.shader changed")
    changed("bsp", f"OUT/maps/{PROPS}.bsp", lambda b: b[:-1] + bytes([b[-1] ^ 1]), f"maps/{PROPS}.bsp")
    changed("props.json", f"OUT/maps/{PROPS}.props.json", None, f"maps/{PROPS}.props.json")
    changed("generated map", f"OUT/{PROPS}.map", None, f"{PROPS}.map isn't")
    other = "engine" if args.bspc == "upstream" else "upstream"
    reasons = check(other)
    results.append({"case": "stale/bspc", "pass": any("map tools" in r or "bspc" in r for r in reasons),
                    "detail": f"checked against --bspc {other}: {'; '.join(reasons) or 'called up to date'}"})
    with open(os.path.join(out, "cook.json"), "rb") as f:
        record = f.read()
    with open(os.path.join(out, "cook.json"), "wb") as f:
        f.write(record[:len(record) // 2])
    reasons = check()
    with open(os.path.join(out, "cook.json"), "wb") as f:
        f.write(record)
    results.append({"case": "stale/broken record", "pass": any("can't be read" in r for r in reasons),
                    "detail": "; ".join(reasons) or "called up to date"})


PROP = {"id": "p", "model": "models/kqprop.gltf", "origin": [0, 0, 0], "body": {"type": "static", "material": "m"}}
REFUSALS = [
    ("an unknown key", {"materials": {"m": {"friction": 1, "restitution": 0, "density": 1, "sound": "wood",
                                            "colour": "red"}}}, "unknown key 'colour'"),
    ("an unknown sound class", {"materials": {"m": {"friction": 1, "restitution": 0, "density": 1,
                                                    "sound": "rubber"}}}, "isn't one of stone, metal"),
    ("restitution above 1", {"materials": {"m": {"friction": 1, "restitution": 2, "density": 1,
                                                 "sound": "wood"}}}, "at most 1"),
    ("a missing model", {"props": [{"id": "p", "model": "models/none.gltf", "origin": [0, 0, 0],
                                    "body": {"type": "static", "material": "m"}}]}, "model: no "),
    ("a model outside the content", {"props": [{"id": "p", "model": "../outside.gltf",
                                                "origin": [0, 0, 0], "body": {"type": "static", "material": "m"}}]},
     "normalised relative path"),
    ("a model through a link out of the content", {"props": [{"id": "p", "model": "models/outside.gltf",
                                                              "origin": [0, 0, 0],
                                                              "body": {"type": "static", "material": "m"}}]},
     "leaves"),
    ("an absolute model path", {"props": [dict(PROP, model="/etc/passwd.gltf")]}, "normalised relative path"),
    ("a backslash", {"props": [dict(PROP, model="models\\kqprop.gltf")]}, "normalised relative path"),
    ("a quote in a path", {"props": [dict(PROP, model='models/a"b.gltf')]}, "normalised relative path"),
    ("an unnormalised path", {"props": [dict(PROP, model="models/./kqprop.gltf")]}, "normalised relative path"),
    ("a map in another folder", {"map": "../maps/kqcook1.map"}, "file name beside the manifest"),
    ("two models with one cooked name", {"props": [dict(PROP, id="a"), dict(PROP, id="b", model="models/KQPROP.gltf")]},
     "would both cook to"),
    ("a list as a body type", {"props": [dict(PROP, body={"type": [], "material": "m"})]}, "isn't one of"),
    ("an object as a material", {"props": [dict(PROP, body={"type": "static", "material": {}})]}, "no material"),
    ("a huge number", {"props": [dict(PROP, origin=[10 ** 400, 0, 0])]}, "too large"),
    ("an origin beyond the world", {"props": [dict(PROP, origin=[1e30, 0, 0])]}, "at most 65536"),
    ("a scale that rounds to 0", {"props": [dict(PROP, scale=1e-9)]}, "at least"),
    ("a string as a number", {"props": [dict(PROP, origin=["0", 0, 0])]}, "must be a number"),
    ("a float format", {"format": 1.0}, "format 1.0"),
    ("an unknown material", {"props": [{"id": "p", "model": "models/kqprop.gltf", "origin": [0, 0, 0],
                                        "body": {"type": "static", "material": "steel"}}]}, "no material 'steel'"),
    ("a moving body", {"props": [{"id": "p", "model": "models/kqprop.gltf", "origin": [0, 0, 0],
                                  "body": {"type": "dynamic", "material": "m"}}]}, "isn't one of static, none"),
    ("a repeated id", {"props": [{"id": "p", "model": "models/kqprop.gltf", "origin": [0, 0, 0],
                                  "body": {"type": "static", "material": "m"}}] * 2}, "used twice"),
    ("a wrong format", {"format": 2}, "format 2"),
    ("a surface with an unknown material", {"surfaces": [{"shader": "textures/*", "material": "steel"}]},
     "no material 'steel'"),
    ("a surface pattern with a space", {"surfaces": [{"shader": "textures/a b", "material": "m"}]},
     "shader must be"),
    ("a surface pattern too long", {"surfaces": [{"shader": "t" * 64, "material": "m"}]}, "shader must be"),
    ("a surface pattern ending in a newline", {"surfaces": [{"shader": "textures/a\n", "material": "m"}]},
     "shader must be"),
    ("surfaces as an object", {"surfaces": {"textures/*": "m"}}, "surfaces must be a list"),
    ("a surface with an extra key", {"surfaces": [{"shader": "textures/*", "material": "m", "flags": 1}]},
     "unknown key 'flags'"),
]
MATERIAL = {"m": {"friction": 1, "restitution": 0, "density": 1, "sound": "wood"}}


def test_refuse(args, work, results):
    content = os.path.join(work, "content")
    shutil.copytree(CONTENT, content)
    path = os.path.join(content, "baseq3", "maps", "kqrefuse.level.json")
    shutil.copy(os.path.join(CONTENT, "models", "kqprop.gltf"), os.path.join(work, "outside.gltf"))
    os.symlink(os.path.join(work, "outside.gltf"), os.path.join(content, "models", "outside.gltf"))
    shutil.copy(os.path.join(CONTENT, "models", "kqprop.gltf"), os.path.join(content, "models", "KQPROP.gltf"))
    for name, change, expect in REFUSALS:
        doc = dict({"format": 1, "map": f"{PLAIN}.map", "materials": MATERIAL}, **change)
        with open(path, "w", encoding="utf-8") as f:
            json.dump(doc, f)
        try:
            cook_level.load_manifest(content, "kqrefuse")
            results.append({"case": f"refuse/{name}", "pass": False, "detail": "accepted"})
        except cook_level.ManifestError as e:
            results.append({"case": f"refuse/{name}", "pass": expect in str(e), "detail": str(e)})
    # a skinned model can't be baked: refused by the model cook, before q3map2 runs
    doc = {"format": 1, "map": f"{PLAIN}.map", "materials": MATERIAL,
           "props": [{"id": "rig", "model": "models/kqrig.gltf", "origin": [0, 0, 0],
                      "body": {"type": "none", "material": "m"}}]}
    with open(path, "w", encoding="utf-8") as f:
        json.dump(doc, f)
    try:
        cook_level.cook_models("kqrefuse", cook_level.load_manifest(content, "kqrefuse"), os.path.join(work, "m"))
        results.append({"case": "refuse/a skinned model", "pass": False, "detail": "cooked"})
    except cook_map.CookError as e:
        results.append({"case": "refuse/a skinned model", "pass": "prop 'rig'" in str(e), "detail": str(e)})
    for name, level in (("a level name with a path", "../kqcook1"), ("an empty level name", "")):
        try:
            cook_level.load_manifest(content, level)
            results.append({"case": f"refuse/{name}", "pass": False, "detail": "accepted"})
        except cook_level.ManifestError as e:
            results.append({"case": f"refuse/{name}", "pass": "names are" in str(e), "detail": str(e)})
    with open(path, "wb") as f:
        f.write(b'{"format": 1, "map": "kq\xffcook1.map"}')
    try:
        cook_level.load_manifest(content, "kqrefuse")
        results.append({"case": "refuse/a manifest that isn't UTF-8", "pass": False, "detail": "accepted"})
    except cook_level.ManifestError as e:
        results.append({"case": "refuse/a manifest that isn't UTF-8", "pass": "utf-8" in str(e), "detail": str(e)})
    with open(path, "w", encoding="utf-8") as f:
        f.write('{"format": 1, "format": 1, "map": "kqcook1.map"}')
    try:
        cook_level.load_manifest(content, "kqrefuse")
        results.append({"case": "refuse/a repeated key", "pass": False, "detail": "accepted"})
    except cook_level.ManifestError as e:
        results.append({"case": "refuse/a repeated key", "pass": "twice" in str(e), "detail": str(e)})


GROUPS = {"noprops": test_noprops, "props": test_props, "load": test_load, "stale": test_stale,
          "refuse": test_refuse}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--only", choices=sorted(GROUPS), help="run one group")
    ap.add_argument("--tools", default=cook_map.DEFAULT_TOOLS, help="the --prefix given to build_maptools.py")
    ap.add_argument("--bspc", choices=cook_map.BSPC_CHOICES, default="upstream",
                    help="the pinned upstream bspc, or the engine repo's (make bspc)")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"),
                    help="retail data, for the game code (load)")
    ap.add_argument("--renderers", default="opengl,vulkan", help="comma-separated, for load")
    ap.add_argument("--timeout", type=int, default=120, help="real seconds allowed per engine run")
    ap.add_argument("--json", help="write the results here")
    ap.add_argument("--keep", action="store_true", help="keep the work folder")
    args = ap.parse_args()
    args.basepath = os.path.abspath(os.path.expanduser(args.basepath))
    if args.only != "refuse":
        try:
            cook_map.tool_paths(args.tools)
        except (FileNotFoundError, cook_map.CookError) as e:
            print(f"{e} (or run --only refuse)", file=sys.stderr)
            return 2
    if args.only in (None, "load"):
        if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
            print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath, or skip load with --only.",
                  file=sys.stderr)
            return 2
        if not harness.find_engine(dedicated=False):
            print("No client build for load; run make release.", file=sys.stderr)
            return 2

    work = tempfile.mkdtemp(prefix="q3levels-")
    results = []
    start = time.time()
    try:
        for name in [args.only] if args.only else list(GROUPS):
            try:
                GROUPS[name](args, os.path.join(work, name), results)
            except (cook_level.ManifestError, cook_map.CookError, OSError, ValueError, KeyError,
                    struct.error) as e:
                results.append({"case": name, "pass": False, "detail": f"{type(e).__name__}: {e}"})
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
