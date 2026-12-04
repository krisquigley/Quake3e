# Asset pipeline tests

Checks for the asset pipeline (#41) in `tools/assets/`. Everything in this folder and
in `tools/assets/` is MIT licensed (`LICENSE`), so the game's own repository can use it.

## Tools

q3map2 and bspc are GPL-2.0-or-later and are not in this repository.
`tools/assets/build_maptools.py` fetches them at pinned commits and builds them with
gcc into `~/workspace/maptools` (`--prefix` to change it):

| Tool | Source | Commit |
|---|---|---|
| q3map2 | `TTimo/GtkRadiant`, branch `1.6-release` | `270af88f3c2471f6773bded0b5760a3115b52965` |
| bspc | `TTimo/bspc` | `10d23c5ebd042ddc5d03e17de0f560f5076649dc` |

It needs git, gcc, pkg-config, and glib-2.0, libxml-2.0, libpng and libjpeg for q3map2.

## Test map

`content/baseq3/maps/kqcook1.map` is our own map: two halves joined to the north,
stairs up to a ledge with the yellow armour, a jump pad up to a second ledge with the red
armour, a low wall to jump, spawn points, weapons and lights. Its shaders (`content/baseq3/scripts/kqcook.shader`) are plain
colours over the lightmap and use no images, so nothing comes from the retail paks.
q3map2 warns that it can't find the shaders' images; that's expected.

## `run_asset_tests.py`

```sh
python3 tools/assets/build_maptools.py
python3 tests/assets/run_asset_tests.py              # about two minutes
python3 tests/assets/run_asset_tests.py --only cook  # a few seconds
python3 tests/assets/run_asset_tests.py --update-golden
```

`load`, `bots` and `stale` also need `make release` and the retail data (`--basepath`,
`Q3_BASEPATH`, default `~/Downloads/q3a`) for the game code, bots and items. The cooked
map and its shaders go into a temporary `fs_homepath`; nothing is copied from the retail
data.

- `cook` (#140): cooks kqcook1 twice into folders at different depths with
  `tools/assets/cook_map.py` and checks that the BSP and AAS are byte-identical, and
  that they match this build's SHA-256 in `golden.json`.
- `load` (#141): the client loads the cooked map with each renderer (`--renderers`,
  default `opengl,vulkan`), headless where SDL's offscreen video driver works and in a
  window where it doesn't (the SDL bundled for macOS has none; #304), with `s_initsound 0`,
  checks that the renderer asked for started (a failed Vulkan load falls back to OpenGL
  silently) and that sound is off, takes a screenshot after entering the game, which
  must not be blank or black, and must exit with status 0.
- `bots` (#141): each bot (`--bots`, default sarge, doom and xaero at skill 3) plays
  alone on its own dedicated server, the servers in parallel, in real time (never
  `timescale`, no `com_deterministic`). Alone, so no bot is kept off an item by another
  holding it. Each passes once it has picked up the yellow armour on the ledge reached by
  the stairs and the red armour on the ledge reached by the jump pad (armour is never
  dropped, so a pickup means the bot went there), and `bot_speedstats` has given at least
  three 20-second reports, each averaging at least 150 ups with the bot below 50 ups at
  most 25% of the time. On Linux x86-64 each took 60 s, with 260–295 ups and 0–11% stopped.
- `stale` (#141): the same server, with the BSP changed after bspc ran; botlib must
  refuse the AAS as out of date and not load it.

## `compare_retail_aas.py` (#142, local only)

```sh
python3 tests/assets/compare_retail_aas.py              # about 3 minutes with the bot matches
python3 tests/assets/compare_retail_aas.py --no-bots    # about a minute
```

Reads the retail maps and AAS files from `pak0.pk3` to `pak8.pk3` into a temporary
folder (a later pak replaces an earlier pak's file), runs the pinned bspc on each BSP with
`-optimize` and with `-forcesidesvisible -optimize`, and compares each result with the
retail AAS: bytes, the BSP checksum, the count of each lump, and reachabilities by travel
type. With bots, it also plays a real-time match on q3dm6, q3dm7, q3dm12 and q3dm17 with
the retail AAS and with ours and compares `bot_speedstats`. It is a report: exit status 0
whenever it ran. The results are on #142.

## The engine's own bspc (#143)

`code/bspc` is a fork of the pinned bspc built against the engine's botlib and
collision code (`make bspc`; see `code/bspc/README.md`). `--bspc engine` makes
`cook_map.py`, `run_asset_tests.py` and `compare_retail_aas.py` use it instead of the
pinned upstream tool, which stays the default. Its goldens are the entry
`kqcook1+engine-bspc`.

```sh
make bspc
python3 tests/assets/run_asset_tests.py --bspc engine
python3 tests/assets/compare_retail_aas.py --bspc engine --against upstream
```

`--against upstream` compares the engine bspc's AAS with the pinned upstream bspc's for
each retail map, instead of with the retail AAS, and plays the bots on both.

q3map2 writes the time into each BSP, in bytes no lump uses; `cook_map.py` replaces it
with a fixed time before bspc runs (the AAS stores a checksum of the whole BSP).

The goldens are per build (`linux-x86_64` Kris, `darwin-aarch64` Matt). They depend on
the compiler that built the tools as well as on the tools' commits: bspc is built with
upstream's `-O3 -ffast-math`. `build_maptools.py` stamps each tool with its gcc version, `golden.json` records it beside the hashes, and a mismatch names both versions. `linux-x86_64` was recorded with GCC 16.2.1.

## The model cooker (#144)

`tools/assets/cook_model.py` cooks a glTF 2.0 model (`.gltf` or `.glb`) into IQM
version 2 (skinned or static) or MD3 (static, with `tag_*` nodes as tags). It is
our own code, MIT licensed, written from the glTF 2.0 specification and the IQM and
MD3 layouts, with our own glTF reader (`tools/assets/gltf.py`); it needs only Python.
Its conventions (axes, `--scale`, winding, animation sampling at `--fps`, looping from
`extras.loop`, materials as shader names) are in its docstring.

```sh
python3 tools/assets/cook_model.py --in tests/assets/content/models/kqrig.gltf --out /tmp/kqrig.iqm --scale 64
```

The test models in `content/models/` are ours, written by `make_test_models.py`:
`kqprop.gltf`, a static one-sided panel with a `tag_top` node, and `kqrig.gltf`, a
one-sided strip skinned to three joints under an armature node with its own
transform, with a looping linear animation and a non-looping one with step keys (one
on a frame's time) and scale; one row's weights come after a zero weight.

## `run_model_tests.py`

```sh
python3 tests/assets/run_model_tests.py                 # about 10 s
python3 tests/assets/run_model_tests.py --only skeleton # no engine or game data needed
```

- `cook`: kqprop to IQM and MD3 and kqrig to IQM, twice; byte-identical, and equal
  to this build's goldens (`golden.json`, entry `models`).
  The MD3's tags, read back from the file, must be where the glTF file's `tag_*` nodes are.
- `readback`: the cooked files read back the way the engine reads them (the script's
  own IQM and MD3 readers) against the glTF files (its own glTF reader): the prop's
  positions, normals (the MD3's decoded as `tr_surface.c` decodes them) and triangle
  winding; a mirrored copy of the prop keeping the engine's winding; and the rig's bind
  pose and every frame skinned as `RB_IQMSurfaceAnim` skins it (byte weights, stopping
  at the first zero weight), within 0.15 units of glTF skinning (0.02 on Linux x86-64,
  from the byte weights), with each frame's bounds.
- `skeleton`: `code/skeleton` (built with `tests/skeleton/skel_test.c`) loads the
  cooked rig with the glTF file's joints, parents and animations, and poses every
  frame of both animations as the script's own glTF reader works them out, within 1e-3
  for the rotations and 0.02 units for the positions (9e-6 and 0.0002 on Linux x86-64).
- `load`: the client loads `kqmodel1`, a map with the three cooked models on
  func_statics in a row in front of the spawn point, with each renderer, and a
  screenshot must show them where they belong (red IQM panel left, green IQM strip
  centred, red MD3 panel right, the strip as tall as the panels). The shaders are
  one-sided, so a model with the wrong triangle winding draws nothing (checked by
  hand: with glTF's winding left as it is, none of the three draws). A control run
  without the models installed must show no model-sized red or green (the renderer
  draws an axis marker for a missing model).

Not checked yet: the engine reading the MD3's tags (`R_LerpTag`; nothing calls it in
`load`), and the renderer itself skinning a posed frame (the func_statics show frame 0;
`readback` skins every frame the renderer's way in Python). The test models are small:
one primitive each, no textures, no `.glb`, no strided or normalised accessors. The
readers in the script share the cooker's axis convention, which only `load` checks.

## Levels: the manifest and its cooker (#145)

A level is a `.map` and a manifest beside it, `baseq3/maps/<level>.level.json`. The
`.map` stays the brush source, edited in TrenchBroom or Radiant, and keeps the point
entities (spawns, items, lights). The manifest adds what a `.map` can't hold: props
cooked from glTF, their physics materials (friction, restitution, density, and the
sound class: one of the audio's acoustic materials, `spg_acoustics` in
`code/client/snd_geometry.c`), and cook settings.

`tools/assets/cook_level.py` writes a generated `.map`: the source, plus one
`misc_model` per prop, each cooked to MD3 by `cook_model.py`. It then cooks that `.map`
with `cook_map.py`, so q3map2 bakes the props into the BSP; static props are solid,
clipped from their triangles. It also writes `<level>.props.json` beside the BSP,
holding each prop's place, body type and material for the game (nothing reads it
yet). `cook.json` gains a `level` entry with the SHA-256 of what the cook read (the
manifest, the `.map`, the shaders and the rest of the content's `baseq3`, each glTF file
and its buffers, the cooker's scripts), and `--check` says what changed since,
including the map tools and the cooked files. The format and its limits are in the
script's docstring. Moving props need game code and come later (#165); a manifest
asking for one is refused.

```sh
python3 tools/assets/cook_level.py --content tests/assets/content --level kqprops1 --out /tmp/level
python3 tools/assets/cook_level.py --content tests/assets/content --level kqprops1 --out /tmp/level --check
```

The test manifests are `kqcook1.level.json`, `kqcook1.map` with no props, and
`kqprops1.level.json`, the same map with two copies of the kqprop panel: a static one
standing in front of a spawn point, and one tilted (pitch, yaw and roll), scaled 2 and
not solid.

## `run_level_tests.py`

```sh
python3 tests/assets/run_level_tests.py                 # about 10 s
python3 tests/assets/run_level_tests.py --only refuse   # no map tools, engine or game data needed
```

- `noprops`: kqcook1's manifest generates `kqcook1.map` byte for byte, and cooks to
  the BSP and AAS goldens of the `.map` alone.
- `props`: kqprops1 cooks to the same bytes twice (BSP, AAS, props file, generated
  `.map`, models). Read back from the BSP, every corner of each panel is where the
  manifest puts it (worked out from the glTF file with the game's `AnglesToAxis`
  convention, independently of q3map2) and faces the same way; the static prop adds
  clip brushes and the same level with no solid props adds none; the props file
  carries each prop's place and material. With pitch and roll swapped in the generated
  `.map`, the tilted panel fails by 52 units.
- `load`: the client loads kqprops1 with each renderer, with the view set in front of
  the static prop. The AAS loads, and the screenshot shows the red panel, square and
  centred. A control run of kqcook1 from the same view shows no red panel.
- `stale`: after a cook (of a copy of the content, with the prop's buffer in a file of
  its own), `--check` names a changed manifest, `.map`, glTF file, buffer or shader, a
  changed or missing BSP, props file or generated `.map`, another bspc, and a broken
  `cook.json`, and says the cook is up to date again once each change is undone.
- `refuse`: manifests with unknown or repeated keys, a repeated id, wrong value types,
  numbers too large or out of range, a missing model or one outside the content (by
  `..`, an absolute path or a link), unsafe or unnormalised paths, two models with one
  cooked name, an unknown sound class or material, a moving body, the wrong format, a
  level name with a path, a manifest that isn't UTF-8, or a skinned model, are refused
  with a reason.
