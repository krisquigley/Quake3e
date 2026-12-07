# Game module API

The engine runs three kinds of game module. Each talks to the engine only through numbered system calls ("syscalls" or "traps") and a small set of entry points the engine calls back into. This directory documents that boundary as it is in the code today.

| File | Contents |
|---|---|
| [README.md](README.md) | This overview: interfaces, loading, dispatch, extension discovery |
| [policy.md](policy.md) | Compatibility policy and how to add an extension |
| [game.md](game.md) | Server game (`qagame`) syscalls, including botlib, and exports |
| [cgame.md](cgame.md) | Client game (`cgame`) syscalls and exports |
| [ui.md](ui.md) | User interface (`ui`) syscalls and exports |

Everything here was read from the engine-side handlers. Where the header comment and the handler disagree, the handler wins and the reference file says so.

## The three interfaces

| Interface | Module name | Public header | Version constant | Engine handler | Runtime version check |
|---|---|---|---|---|---|
| Server game | `qagame` | `code/game/g_public.h` | `GAME_API_VERSION 8` | `SV_GameSystemCalls`, `code/server/sv_game.c` | None |
| Client game | `cgame` | `code/cgame/cg_public.h` | `CGAME_IMPORT_API_VERSION 4` | `CL_CgameSystemCalls`, `code/client/cl_cgame.c` | None |
| User interface | `ui` | `code/ui/ui_public.h` | `UI_API_VERSION 6` | `CL_UISystemCalls`, `code/client/cl_ui.c` | `UI_GETAPIVERSION` must return 6 or 4 |

Syscall counts in the import enums as they stand:

| Interface | Enum | Entries | Handled | Not handled | Plus shared traps 100–106 |
|---|---|---|---|---|---|
| Server game | `gameImport_t` | 192 (55 `G_*` + 137 `BOTLIB_*`) | 192 | none | 7 |
| Client game | `cgameImport_t` | 102 | 101 | `CG_CM_LOADMODEL` (21) | 7 |
| User interface | `uiImport_t` | 94 | 93 | `UI_CM_LOADMODEL` (30) | 7 |

The issue and plan quote ~115 and ~106 for cgame and ui; those were estimates. The numbers above are counted from the enums.

### Versions are not negotiated for game and cgame

`GAME_API_VERSION` and `CGAME_IMPORT_API_VERSION` are defined in the headers but nothing in the engine reads them. The engine never asks a game or cgame module which version it was built against. The only version handshake is in the UI: `CL_InitUI` calls the `UI_GETAPIVERSION` export and accepts 6 (`UI_API_VERSION`) or 4 (`UI_OLD_API_VERSION`, defined in `cl_ui.c`); anything else is an `ERR_DROP`. Version 4 modules get the same syscall table with no translation.

In practice the syscall numbers themselves are the contract: a module compiled against the id 1.32 headers works because every number it uses still means the same thing. Feature discovery for anything newer goes through `trap_GetValue` (below).

## Loading: QVM or native

`VM_Create` in `code/qcommon/vm.c` loads each module. The interpreter mode comes from a cvar:

| Cvar | Module | Default |
|---|---|---|
| `vm_game` | `qagame` | 2 |
| `vm_cgame` | `cgame` | 2 |
| `vm_ui` | `ui` | 2 |

Values are `vmInterpret_t` (`code/qcommon/qcommon.h`): 0 = `VMI_NATIVE` (shared library), 1 = `VMI_BYTECODE` (interpreted QVM), 2 = `VMI_COMPILED` (JIT-compiled QVM). The cvars are `CVAR_ARCHIVE | CVAR_PROTECTED`.

- **QVM**: `vm/<name>.qvm` read through the virtual filesystem (pk3s included). If compilation fails or the platform has no JIT, it falls back to the interpreter.
- **Native**: `<name><ARCH_STRING><DLL_EXT>` (for example `qagamex86_64.so`) loaded by `FS_LoadLibrary`, which only searches real directories, never pk3s. The library must export `dllEntry( dllSyscall_t )` and `vmMain( int command, int arg0, int arg1, int arg2 )`. If loading fails the engine falls back to the QVM.
- Native loading is refused (forced to compiled QVM) when `fs_restrict` is set. The client also forces QVM for cgame and ui when connected to a pure server (`cl_connectedToPureServer`). The server does not apply a pure check to `vm_game`.
- Native modules can read `CVAR_PRIVATE` cvars through the game interface (`vm->privateFlag = 0`); QVMs cannot. The cgame and ui string-buffer calls filter private cvars for both kinds (see the reference files).
- A native module cannot be restarted in place; `VM_Restart` (used by `map_restart`) unloads and reloads it.

## Syscall dispatch

### How a call reaches the handler

- **QVM**: a call to a negative code address `a` is a syscall numbered `~a` (that is, `-a - 1`). The interpreter (`vm_interpreted.c`) and the JITs (`vm_x86.c`, `vm_aarch64.c`, `vm_armv7l.c`) both implement this. Numbers are usually fixed at build time by the module's syscall assembly stubs, but any negative function pointer works, which is how a QVM calls a syscall whose number it learned at run time from `trap_GetValue`. On 64-bit hosts the interpreter widens up to 16 stack slots to `intptr_t` before calling the handler.
- **Native**: `dllEntry` receives a variadic function (`SV_DllSyscall`, `CL_DllSyscall`, `UI_DllSyscall`). It copies a fixed number of `intptr_t` arguments into an array and calls the same handler:

| Interface | Array size (call number + arguments) | Most arguments any current syscall uses |
|---|---|---|
| Game (`SV_DllSyscall`) | 14 | 13 (`BOTLIB_AAS_PREDICT_CLIENT_MOVEMENT`) |
| Cgame (`CL_DllSyscall`) | 10 | 9 (`CG_R_DRAWSTRETCHPIC`, `CG_CM_TRANSFORMEDBOXTRACE`) |
| UI (`UI_DllSyscall`) | 10 | 9 (`UI_R_DRAWSTRETCHPIC`) |

A new syscall that needs more arguments than these arrays hold would silently read garbage from native modules. Keep within the limit or raise it.

### Argument conventions in the handlers

Each handler receives `intptr_t *args`; `args[0]` is the call number. Arguments are read three ways, and the reference tables use the same notation:

| In the handler | Meaning |
|---|---|
| `args[n]` | Integer (or enum, handle, boolean) passed by value |
| `VMA(n)` | Pointer into the module's memory. For a QVM it is `dataBase + (args[n] & dataMask)`, so an out-of-range address wraps inside the data segment instead of escaping it; 0 maps to `NULL`. For native modules it is the raw pointer. |
| `VMF(n)` | `float` passed as its 32-bit pattern (the module side uses `PASSFLOAT`) |

Return values are `intptr_t`. Calls that return a `float` return its bit pattern (`FloatAsInt`); the module must reinterpret it. Calls that return a pointer to module memory (the shared `memset`/`memcpy`/`strncpy`) return the module's own address unchanged.

### Bounds checks

Pointers are masked, but lengths are not, so a QVM can still pass a valid start address with a length that runs off the end of its data segment. Handlers that write a caller-sized buffer guard it with:

| Macro | Function (`vm.c`) | Check |
|---|---|---|
| `VM_CHECKBOUNDS( vm, addr, len )` | `VM_CheckBounds` | `addr` and `addr + len` inside the data mask |
| `VM_CHECKBOUNDS2( vm, a1, a2, len )` | `VM_CheckBounds2` | Both ranges inside the data mask |
| `VM_CHECKBOUNDS3( vm, addr, count, size )` | `VM_CheckBounds3` | `addr + count * size` inside the data mask; skipped for native modules |

A failed check is `ERR_DROP` "program tried to bypass data segment bounds". For native modules the data mask is `~0U`, so the checks never fire. Many older calls, mostly fixed-size structures and botlib calls, have no check; the reference tables mark which calls are checked. QVM data segments are padded with a guard area (`VM_DATA_GUARD_SIZE`, 1024 bytes) which some handlers rely on (see `BOTLIB_AI_REPLACE_SYNONYMS`).

### Other dispatch behaviour

- An unknown call number is `ERR_DROP` "Bad game/cgame/UI system trap: N". This includes the two enum entries that have no handler (`CG_CM_LOADMODEL`, `UI_CM_LOADMODEL`).
- Game only: `SV_GameSystemCalls` counts syscalls per top-level `VM_Call` and raises `ERR_DROP` "game VM syscall overflow" at 1,048,576. This catches the id 1.32 `ClientSpawn` infinite loop. cgame and ui have no such limit.
- The extension syscalls are always dispatched. The handler doesn't check whether the module discovered them through `trap_GetValue` first; discovery only tells the module that the number exists.

### Shared traps (100–106)

`sharedTraps_t` in `code/qcommon/qcommon.h` gives the same numbers to all three interfaces. Each handler implements them identically.

| # | Name | Arguments | Returns | Behaviour |
|---|---|---|---|---|
| 100 | `TRAP_MEMSET` | `void *dest` (`args[1]`), `int c`, `int n` | `dest` (module address) | `Com_Memset`. Checked: `VM_CHECKBOUNDS( dest, n )`. |
| 101 | `TRAP_MEMCPY` | `void *dest`, `const void *src`, `int n` | `dest` | `Com_Memcpy`. Checked: `VM_CHECKBOUNDS2( dest, src, n )`. |
| 102 | `TRAP_STRNCPY` | `char *dest`, `const char *src`, `int n` | `dest` | `Q_strncpy`: C `strncpy` semantics (pads with zeros, no terminator if `src` is too long), safe for overlapping buffers. Checked: `dest` only. |
| 103 | `TRAP_SIN` | `float x` (`VMF(1)`) | float bits | `sin` |
| 104 | `TRAP_COS` | `float x` | float bits | `cos` |
| 105 | `TRAP_ATAN2` | `float y`, `float x` | float bits | `atan2` |
| 106 | `TRAP_SQRT` | `float x` | float bits | `sqrt` |

Quirk: the JITs inline some of these instead of calling the handler. On x86 with SSE, `TRAP_SQRT` becomes `sqrtss`, and with SSE4.1 each interface's `FLOOR`/`CEIL` call becomes `roundss`; on x86 without SSE (`USE_X87`) `TRAP_SQRT`, `TRAP_SIN` and `TRAP_COS` become x87 instructions; the ARM JITs inline `TRAP_SQRT` and call engine helpers for `TRAP_SIN` and `TRAP_COS` directly. This only happens when the call number is a constant. With libm, results can differ in the last bit between platforms, C libraries, JIT, interpreter and native builds; a module that needs identical results opts in with `trap_DeterministicMath_KQ`, which the interpreter, native builds and the SSE and ARM JITs all honour (sqrt is correctly rounded everywhere anyway). The legacy x87 JIT, for CPUs without SSE, still inlines `fsin`/`fcos`; deterministic maths needs SSE2 or NEON.

## Exports: calls into the module

Every module has one entry point, `vmMain( command, arg0, arg1, arg2 )`. The engine calls it with `VM_Call( vm, nargs, command, ... )`, which passes at most three arguments (`MAX_VMMAIN_CALL_ARGS 4` including the command). Exports are listed per interface in the reference files:

- `gameExport_t`: [game.md](game.md#exports)
- `cgameExport_t`: [cgame.md](cgame.md#exports)
- `uiExport_t`: [ui.md](ui.md#exports)

## Extension discovery: `trap_GetValue`

`COM_TRAP_GETVALUE` is 700 (`code/qcommon/qcommon.h`), and each interface maps its own entry to it (`G_TRAP_GETVALUE`, `CG_TRAP_GETVALUE`, `UI_TRAP_GETVALUE`).

**Finding the call.** At startup `Com_Init` (`code/qcommon/common.c`) creates the cvar `//trap_GetValue` with the value `"700"`, flags `CVAR_PROTECTED | CVAR_ROM | CVAR_NOTABCOMPLETE`. A module reads it with its string-buffer cvar call. If the cvar is empty the engine has no extension system and the module must not call 700, because an unknown number is an `ERR_DROP`. The cvar is read-only, and the `//` prefix keeps it out of ordinary console use (the command parser treats `//` as a comment).

**Calling it.** `trap_GetValue( char *value, int valueSize, const char *key )`:

| Argument | Handler access | Notes |
|---|---|---|
| `value` | `VMA(1)` | Output buffer. Checked: `VM_CHECKBOUNDS( value, valueSize )`. Written only when the key is known. |
| `valueSize` | `args[2]` | Size of `value` |
| `key` | `VMA(3)` | Case-insensitive (`Q_stricmp`) |

Returns `qtrue` (1) and writes a decimal string into `value` if the key is known, otherwise returns `qfalse` (0) and leaves `value` untouched.

**What the value means.** For a `trap_*` key it is the syscall number to call, except `trap_SkeletonBatch_KQ_version` and `trap_PerceptionBatch_KQ_version`, which are version numbers. For `SVF_SELF_PORTAL2_Q3E` it is a flag bit for `entityShared_t.svFlags`.

### Keys that exist today

Server game, `SV_GetValue` (`code/server/sv_game.c`):

| Key | Value | Meaning |
|---|---|---|
| `SVF_SELF_PORTAL2_Q3E` | `131072` (`SVF_SELF_PORTAL2`, `0x20000`) | `svFlags` bit. When set on a client's own entity, that client's snapshot also includes entities visible from `ent->r.s.origin2` (the `entityState_t` copy inside `entityShared_t`, not `ent->s`). See `SV_AddEntitiesVisibleFromPoint` in `sv_snapshot.c`. |
| `trap_Cvar_SetDescription_Q3E` | `582` (`G_CVAR_SETDESCRIPTION`) | Syscall: set a cvar's console description |
| `trap_DeterministicMath_KQ` | `1000` (`G_DETERMINISTIC_MATH`) | Syscall: opt in to bit-identical maths ([game.md](game.md#extensions)) |
| `trap_PhysicsBatch_KQ` | `1001` (`G_PHYSICS_BATCH`), only in engines built with physics | Syscall: run a batch of rigid-body physics commands ([game.md](game.md#extensions)) |
| `trap_SkeletonBatch_KQ` | `1002` (`G_SKELETON_BATCH`) | Syscall: skeletons and animation poses from IQM models ([game.md](game.md#extensions)) |
| `trap_SkeletonBatch_KQ_version` | `1` (`SB_VERSION`) | Version of the skeleton batch wire format (`code/skeleton/skel_batch.h`); a module needing later ops checks it |
| `trap_SetRelevance_KQ` | `1003` (`G_SET_RELEVANCE`) | Syscall: choose the network relevance provider for this map, during `GAME_INIT` ([game.md](game.md#choosing-the-relevance-provider-trap_setrelevance_kq)) |
| `trap_PerceptionBatch_KQ` | `1004` (`G_PERCEPTION_BATCH`) | Syscall: what AI characters see, hear and remember: a view cone, a spotting delay, hearing through walls and fading memory ([game.md](game.md#ai-perception-trap_perceptionbatch_kq)) |
| `trap_PerceptionBatch_KQ_version` | `2` (`PE_VERSION`) | Version of the perception batch wire format (`code/qcommon/perc_batch.h`); a module needing later ops checks it (`PE_HEAR` is new in 2) |

Client game, `CL_GetValue` (`code/client/cl_cgame.c`):

| Key | Value | Condition | Meaning |
|---|---|---|---|
| `trap_R_AddRefEntityToScene2` | `112` | Always | Syscall: add a ref entity whose `shaderTime` is integer milliseconds |
| `trap_R_ForceFixedDLights` | `113` | Always | Syscall: forbid `r_dlightMode 0` |
| `trap_R_AddLinearLightToScene_Q3E` | `114` | Only if the renderer provides `AddLinearLightToScene` (the OpenGL and Vulkan renderers both do) | Syscall: add a line-segment dynamic light |
| `trap_IsRecordingDemo` | `115` | Always | Syscall: is the client recording a demo |
| `trap_Cvar_SetDescription_Q3E` | `116` | Always | Syscall: set a cvar description |
| `trap_Key_CapsLockOn_Q3E` | `117` | Always | Syscall: Caps Lock state |
| `trap_DeterministicMath_KQ` | `1000` | Always | Syscall: opt in to bit-identical maths |
| `trap_PhysicsBatch_KQ` | `1001` | Built with physics (`USE_JOLT`) | Syscall: run a batch of rigid-body physics commands |
| `trap_SkeletonBatch_KQ` | `1002` | Always | Syscall: skeletons and animation poses from IQM models, as in game ([cgame.md](cgame.md#extensions-112117-700-10001002)) |
| `trap_SkeletonBatch_KQ_version` | `1` (`SB_VERSION`) | Always | As game |

User interface, `UI_GetValue` (`code/client/cl_ui.c`):

| Key | Value | Condition | Meaning |
|---|---|---|---|
| `trap_R_AddRefEntityToScene2` | `109` | Always | As cgame |
| `trap_R_AddLinearLightToScene_Q3E` | `110` | Only if the renderer provides it | As cgame |
| `trap_Cvar_SetDescription_Q3E` | `111` | Always | As cgame |
| `trap_DeterministicMath_KQ` | `1000` | Always | As cgame |

Note that upstream's extension numbers are not explicitly assigned in the headers (this engine's, from 1000, are). `G_CVAR_SETDESCRIPTION` is 582 only because it follows `BOTLIB_PC_SOURCE_FILE_AND_LINE`, and the cgame and ui extensions follow `CG_ACOS` and `UI_CEIL`. Inserting anything before them in the enum would renumber them and break every mod that hard-coded the numbers. [policy.md](policy.md#numbering) sets the rule for new ones.

## Data shared by layout, not by call

Some of the contract is memory layout rather than syscalls. The engine reads and writes these structures directly, so their layout is as much part of the ABI as the call numbers:

| Structure | Defined in | How it crosses |
|---|---|---|
| `sharedEntity_t` (`entityState_t s` + `entityShared_t r`) and the game's entity array | `g_public.h`, `q_shared.h` | Registered once with `G_LOCATE_GAME_DATA`; the server reads it every frame for linking, collision and snapshots |
| `playerState_t` array | `q_shared.h` | Registered with `G_LOCATE_GAME_DATA` |
| `SVF_*` flags | `g_public.h` | Bits in `entityShared_t.svFlags` |
| `vmCvar_t` | `q_shared.h` | Filled by cvar register/update |
| `usercmd_t`, `trace_t`, `entityState_t`, `gameState_t`, `snapshot_t` | `q_shared.h`, `cg_public.h` | Copied into module buffers |
| `refEntity_t`, `refdef_t`, `polyVert_t`, `glconfig_t`, `fontInfo_t`, `markFragment_t`, `orientation_t` | `code/renderercommon/tr_types.h` | Passed to and from the renderer |
| `uiClientState_t` | `ui_public.h` | Filled by `UI_GETCLIENTSTATE` |
| botlib structures (`bot_goal_t`, `bot_moveresult_t`, `aas_entityinfo_t`, `bot_input_t`, `pc_token_t` and others) | `code/botlib/botlib.h`, `code/botlib/be_*.h` | Passed to botlib by pointer |

Field-by-field layouts aren't documented here yet. A mod that can't include the GPL headers needs them; see [policy.md](policy.md#mods-in-other-repositories).
