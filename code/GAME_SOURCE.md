# Game code source

`code/game`, `code/cgame`, `code/q3_ui`, `code/ui/ui_syscalls.{c,asm}`,
`code/ui/menudef.h` and the QVM toolchain `code/tools/lcc`, `code/tools/asm`
were imported from ioquake3:

- Repository: https://github.com/ioquake/ioq3
- Commit: 52088b9eae247d8e321c8dc1fb49a879652854f9 (2026-11-04)
- Licence: GPLv2 (game code, q3asm). lcc has its own licence: see
  `code/tools/lcc/COPYRIGHT`.

Not imported: Team Arena (`code/ui` menu code, MISSIONPACK), `cgame/cg_newdraw.c`.

Quake3e's API headers stay authoritative and were not replaced:
`game/g_public.h`, `game/bg_public.h`, `cgame/cg_public.h`, `ui/ui_public.h`,
`qcommon/q_shared.h`, `renderercommon/tr_types.h`, `botlib/*.h`.

Local changes so the code builds against them:

- `refEntity_t`: `shaderRGBA` -> `shader.rgba`, `shaderTime` -> `shaderTime.f`;
  `polyVert_t`: `modulate` -> `modulate.rgba` (Quake3e uses unions).
- `Q_NO_RETURN` -> `NORETURN`; `Com_Error` takes `errorParm_t`.
- const-correctness: Quake3e's `COM_Parse*`, `Info_ValueForKey`, `va` and
  `vec3_origin`/`g_color_table` are const, so locals and a few parameters
  became const. `Info_NextPair` returns the new position instead of taking `&s`.
- `PRODUCT_DATE` -> `__DATE__`; `floatint_t.ui` -> `.u`.
- `bg_lib.h/.c`: fixed-width int typedefs, `Q_PRINTF_FUNC`/`Q_SCANF_FUNC`
  fallbacks, `sqrtf` and `vsprintf` for Quake3e's `q_shared.c`/`q_math.c`.
- `#include "../../ui/menudef.h"` -> `"../ui/menudef.h"`.
- `tools/asm/q3asm.c`: defines `color4ub_t` before including Quake3e's `qfiles.h`.

Build: `make qvm`, `make qvm-pk3` or `make BUILD_GAME_QVM=1` (see Makefile);
CMake: `-DBUILD_GAME_QVM=ON`, target `qvm-pk3`.
