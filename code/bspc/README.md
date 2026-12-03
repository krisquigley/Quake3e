# bspc

The AAS compiler (`bspc -bsp2aas`), forked into the engine repo for #143 (D4
on #41). It writes the bot navigation file for a BSP.

- **Upstream:** https://github.com/TTimo/bspc at
  `10d23c5ebd042ddc5d03e17de0f560f5076649dc`, the commit
  `tools/assets/build_maptools.py` pins. The top-level sources its Makefile
  builds, and their headers, are copied here unchanged except where a comment
  says `Quake3e`.
- **Licence:** GPL-2.0-or-later, as the engine (`COPYING.txt`). bspc is a
  build-host tool for the asset pipeline: nothing the game ships links it, and
  it belongs in the engine repo, not the game's.
- **What changed:** upstream carries old copies of botlib and the collision
  code in `deps/`. This fork compiles the engine's instead
  (`code/botlib/be_aas_*.c`, `l_*.c`, `code/qcommon/cm_*.c`, `md4.c`,
  `unzip.c`), so the AAS is built by the same reachability and movement code
  the bots run with. `deps/` is not taken.
  - `bspc_engine.c` stands in for the engine functions those files call
    outside themselves (memory, `Sys_FOpen`, `Com_sprintf`, `Q_atof`...).
  - bspc's own files keep their own types and maths (`l_cmd.h`, `l_math.h`);
    `bspc_shared.h` stops them loading `q_shared.h` through the botlib
    headers, and `aas_world.h` reads `be_aas_def.h` with the engine's
    `MAX_PATH`, so both sides lay out `aasworld` alike (`main` checks).
  - `code/botlib/l_script.c` and `l_script.h` compile four parser
    functions under `BSPC` that the engine leaves out.

Build it with `make bspc` (`build/release-*/tools/bspc`). Cook with it with
`tools/assets/cook_map.py --bspc engine`; test it with
`tests/assets/run_asset_tests.py --bspc engine`, and compare it with upstream
with `tests/assets/compare_retail_aas.py --bspc engine --against upstream`.

## How its AAS compares with upstream's

`compare_retail_aas.py --bspc engine --against upstream` on the 35 retail maps
and `run_asset_tests.py --bspc engine` on the test map:

- The test map's AAS is byte-identical to upstream bspc's.
- Of the 35 retail maps with an AAS, 3 come out byte-identical (q3dm19, which
  has no curved surfaces, and q3tourney4 and pro-q3tourney4). The rest differ
  in a few percent of areas and reachabilities, because the engine's `cm_patch.c` builds
  curve collision differently (in double precision, "CM: fixed precision for
  curve mesh collisions"): with upstream's `cm_patch.c` swapped in, all 35 are
  byte-identical. So the fork's AAS follows the curves the way the engine's
  server collides with them, which is the point of building it here.
- One botlib fix is deliberately not taken: ioq3 swapped ground and water
  friction in `AAS_ClientMovementPrediction` back, but bspc's jump
  reachabilities were tuned to id's reversed friction, and with the fix bspc
  creates none at all. `be_aas_move.c` keeps id's friction under `BSPC` only;
  the engine's bots are unchanged.
