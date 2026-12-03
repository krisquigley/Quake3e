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
  default `opengl,vulkan`), headless (`SDL_VIDEODRIVER=offscreen`, `s_initsound 0`),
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
