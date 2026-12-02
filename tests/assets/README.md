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
stairs up to a ledge, a jump pad up to a second ledge, a low wall to jump, spawn points,
items and lights. Its shaders (`content/baseq3/scripts/kqcook.shader`) are plain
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
  default `opengl,vulkan`), headless (`SDL_VIDEODRIVER=offscreen`, `s_initsound 0`),
  and takes a screenshot, which must not be blank or black.
- `bots` (#141): a dedicated server plays a bot match on the cooked map in real time
  (never `timescale`, no `com_deterministic`) with three bots at skill 3. It passes
  once every bot has picked up the armour on the ledge reached by the stairs and the
  rocket launcher on the ledge reached by the jump pad, and `bot_speedstats` has given
  at least three 20-second reports, each averaging at least 150 ups with the bots below
  50 ups at most 25% of the time. On Linux x86-64 it took 60–120 s, with 240–290 ups and
  4–14% stopped.
- `stale` (#141): the same server, with the BSP changed after bspc ran; botlib must
  refuse the AAS as out of date.

q3map2 writes the time into each BSP, in bytes no lump uses; `cook_map.py` replaces it
with a fixed time before bspc runs (the AAS stores a checksum of the whole BSP).

The goldens are per build (`linux-x86_64` Kris, `darwin-aarch64` Matt). They depend on
the compiler that built the tools as well as on the tools' commits: bspc is built with
upstream's `-O3 -ffast-math`. `build_maptools.py` stamps each tool with its gcc version, `golden.json` records it beside the hashes, and a mismatch names both versions. `linux-x86_64` was recorded with GCC 16.2.1.
