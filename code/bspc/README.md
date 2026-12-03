# bspc

The AAS compiler (`bspc -bsp2aas`), forked into the engine repo for #143 (D4
on #41). It writes the bot navigation file for a BSP.

- **Upstream:** https://github.com/TTimo/bspc at
  `10d23c5ebd042ddc5d03e17de0f560f5076649dc`, the commit
  `tools/assets/build_maptools.py` pins. The top-level sources its Makefile
  builds, and the headers they use, are copied here unchanged except where a
  comment says `Quake3e`.
- **Licence:** GPL-2.0-or-later, as the engine (`COPYING.txt`). bspc is a
  build-host tool for the asset pipeline: nothing the game ships links it, and
  it belongs in the engine repo, not the game's.
- **What changed:** upstream carries old copies of botlib and the collision
  code in `deps/`. This fork compiles the engine's instead
  (`code/botlib/be_aas_*.c`, `l_*.c`, `code/qcommon/cm_*.c`, `md4.c`,
  `unzip.c`, and `q_math.c` and `cm_polylib.c` for the maths and windings
  they use), so the AAS is built by the same reachability, movement and
  collision code the bots and the server run with. `deps/` is not taken.
  - The engine's files are compiled as the engine compiles them (`-O2
    -ffp-contract=off`, no fast-math); bspc's own files keep upstream's
    `-O3 -ffast-math`.
  - `engine_names.h`, force-included into the engine's files, renames the
    engine's maths and winding functions that bspc's own files also define
    (`VectorNormalize`, `BaseWindingForPlane`, `BoxOnPlaneSide`...), so each
    side calls its own. (Upstream linked the collision code's calls to bspc's
    versions; its `BoxOnPlaneSide` takes a different plane struct.)
  - `bspc_engine.c` stands in for the engine functions those files call
    outside themselves (memory, `Sys_FOpen`, `Com_sprintf`, `Com_Split`...).
  - bspc's own files keep their own types and maths (`l_cmd.h`, `l_math.h`);
    `bspc_shared.h` stops them loading `q_shared.h` through the botlib
    headers, and `aas_world.h` reads `be_aas_def.h` with the engine's
    `MAX_PATH`, so both sides lay out `aasworld` alike (`main` checks).
  - `code/botlib/l_script.c` and `l_script.h` compile four parser
    functions under `BSPC` that the engine leaves out.

Build it with `make bspc` (`build/release-*/tools/bspc`; Linux and macOS). Cook with it with
`tools/assets/cook_map.py --bspc engine`; test it with
`tests/assets/run_asset_tests.py --bspc engine`, and compare it with upstream
with `tests/assets/compare_retail_aas.py --bspc engine --against upstream`.

## How its AAS compares with upstream's

`compare_retail_aas.py --bspc engine --against upstream` on the 35 retail maps
with an AAS, and `run_asset_tests.py --bspc engine` on the test map:

- The test map's AAS is byte-identical to upstream bspc's, and the full
  harness passes on it (cook, load with both renderers, bots reaching both
  ledges, stale AAS refused).
- On the retail maps, with `-forcesidesvisible -optimize`, one (q3tourney4) is
  byte-identical; the others differ by -3.4% to +1.5% in areas (27 of 35
  within 1%) and -4.0% to +3.7% in reachabilities (28 within 1%). The
  differences come from the engine's collision code: its `cm_patch.c` builds
  curve collision in double precision ("CM: fixed precision for curve mesh
  collisions"), and the collision code now runs on the engine's maths and
  windings, built with the engine's flags. (While the fork still used
  upstream's maths and windings, swapping in upstream's `cm_patch.c` made all
  35 byte-identical, so nothing else in botlib changes the output.) q3dm19,
  which has no curves, keeps every count but differs in bytes.
- Bots play q3dm6, q3dm7, q3dm12 and q3dm17 alike on both AAS files (real
  time, one match each: 238-301 ups upstream, 252-295 ups on the fork).
- One botlib fix is deliberately not taken: ioq3 swapped ground and water
  friction in `AAS_ClientMovementPrediction` back, but bspc's jump
  reachabilities were tuned to id's reversed friction, and with the fix bspc
  creates none at all. `be_aas_move.c` keeps id's friction under `BSPC` only;
  the engine's bots are unchanged.
