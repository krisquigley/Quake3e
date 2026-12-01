# Game API compatibility policy

The engine is meant to be upgraded without breaking the games and mods that run on it. Game code talks to the engine only through the system calls documented in this directory, so that boundary is the contract. This page sets the rules for changing it.

It applies to all three module interfaces ([game](game.md), [cgame](cgame.md), [ui](ui.md)), including the botlib calls reached through the game interface, and to the memory layouts listed in [README.md](README.md#data-shared-by-layout-not-by-call).

## The rules

1. **Never change what an existing system call does.** New features get new, opt-in system calls, discovered through `trap_GetValue`.
2. **Support API versions N and N-1 side by side**, through compatibility shims.
3. **New behaviour that affects existing games is opt-in by the mod, or off by default.**
4. **The engine knows nothing specific to one game.** Anything only one game needs belongs in that mod.
5. **Tight per-frame loops are engine code; rules and decisions stay in the QVM.** Physics, pose evaluation, IK and re-simulation run in the engine. Game rules and decisions stay in the module, which keeps mods sandboxed and game state saveable for rollback.
6. **Retail baseq3 and CPMA, unchanged, are the regression check.** CI runs them (local scripts for now) on every change to the engine.

### What the rules mean in practice

**Rule 1.** A syscall number, once shipped, keeps its arguments, their order and types, its return value, its units, its errors and its side effects. That includes behaviour that looks like a bug if a mod could depend on it. For example, `CG_FS_READ` returns 0 while `G_FS_READ` returns the byte count; fixing that in place could break a cgame that treats any non-zero return as an error. The fix is a new call, not an edit.

**Rule 2.** The id 1.32 syscall tables, which retail baseq3 and CPMA use, are permanent: they are never retired. N/N-1 applies to everything built on top of them:

- **Extensions.** When an extension has to change, the new form gets a new number and a new key (for example `trap_Foo_v2_<suffix>`). The previous form keeps working, usually as a shim that converts its arguments and calls the new implementation. The pair `CG_R_ADDREFENTITYTOSCENE` / `CG_R_ADDREFENTITYTOSCENE2` already works this way: both reach `re.AddRefEntityToScene`, with a flag for the difference. A version older than N-1 may be removed only after it has been marked deprecated in these docs for at least one release, and only if no mod in the regression set uses it.
- **Interface versions.** Today only the UI exchanges a version number (`UI_GETAPIVERSION`, accepting 6 and 4). Game and cgame have none; see [README.md](README.md#versions-are-not-negotiated-for-game-and-cgame). If a version bump is ever needed, the engine must keep accepting N-1 and route its calls through a translation table rather than refuse to load it.

**Rule 3.** A mod that never calls an extension must see exactly the old behaviour. An extension that changes engine behaviour, rather than just answering a query, switches on only when the mod calls it, and switches off again when that module unloads so the next mod starts clean. New cvars that change existing behaviour default to the old behaviour. Existing counter-example: `CG_R_FORCEFIXEDDLIGHTS` narrows the range of `r_dlightMode` and never restores it, so the change outlives the cgame that asked for it. New extensions must not do that.

**Rule 4.** No engine code branches on a game's name, a gametype, a weapon or a mod's cvars. If a feature is game-specific (scoring, weapons, character classes, a combat system), it lives in the module. Engine features are general mechanisms with the game supplying the data, such as a physics world that the mod fills with bodies and constraints. A request that only makes sense for one game is a sign that the API should expose something more general, or that the work belongs in the mod. Existing engine code has a few workarounds keyed on specific mods (`G_FS_READ` for Urban Terror, `G_GET_ENTITY_TOKEN` for defrag, the OSP data-mask hack). Those keep old binaries working and are allowed for that reason only; don't add new ones for new features.

**Rule 5.** The split follows cost and safety:

| Engine (native, fast) | Module (sandboxed, saveable) |
|---|---|
| Collision, physics stepping, constraint solving | What hits what, damage, scoring |
| Skeletal pose evaluation, blending, IK | Which animation to play and when |
| Re-simulation of frames for rollback | Rules applied during re-simulation |
| Spatial queries, PVS, network relevance | AI decisions, game state transitions |

A syscall should do a meaningful amount of work per call. A per-entity, per-bone or per-contact call made thousands of times a frame from the QVM is the wrong shape; batch it instead (one call that takes or fills an array). Module state must stay in module memory, or in engine objects the module can save and restore through the API, so the whole game state can be snapshotted and restored for rollback. Engine features the game logic depends on must give the same results on every platform and in QVM and native builds (see issue #45).

**Rule 6.** "Unchanged" means the retail `vm/*.qvm` files as shipped, run through the normal QVM path. The check passes when they load, play, and give the same results as before the change (snapshot hashes or demo screenshots, depending on the test). Run `python3 tests/compat/run_compat.py` before merging anything that touches a syscall handler, `vm.c`, the cvar or filesystem layers, or a structure listed in [README.md](README.md#data-shared-by-layout-not-by-call). It plays retail baseq3 and CPMA (servers with bots, a demo, a local game) and fails on VM faults, engine errors or a game that never gets going. Don't use `timescale` to speed these runs up; it changes game behaviour.

## What counts as a breaking change

Any of the following, for any shipped syscall, export or extension:

- Renumbering, removing or reusing a syscall or export number. This includes inserting a new entry into an enum above an entry whose number is implicit.
- Changing the number, order, types or meaning of arguments, or the meaning, type or units of a return value.
- Adding an error (`ERR_DROP`, `ERR_FATAL`) for input that used to be accepted, or removing one that mods rely on to stop.
- Changing the layout or size of a structure shared by memory: `sharedEntity_t`, `entityShared_t`, `entityState_t`, `playerState_t`, `usercmd_t`, `trace_t`, `vmCvar_t`, `refEntity_t`, `refdef_t`, `glconfig_t`, `snapshot_t`, `gameState_t`, `uiClientState_t` and the botlib structures. This also covers the sanity checks in `SV_LocateGameData`.
- Changing an `SVF_*` bit, a reserved configstring index, or a server command the engine interprets (`cs`, `bcs0`–`bcs2`, `disconnect`, `map_restart`).
- Changing when or how often an export is called. Examples: the three settle frames at map load, `GAME_CLIENT_CONNECT` being called again on map change with `firstTime` 0, or the order of `GAME_CLIENT_THINK` and `GAME_RUN_FRAME`.
- Changing the numerical results of collision, contents, PVS or snapping calls, even to fix a bug. Client prediction, demos and determinism tests depend on them matching exactly.
- Changing a `trap_GetValue` key's value or meaning, or returning `qtrue` for a key whose feature isn't usable.
- Changing a cvar default in a way that changes how an existing game plays.

Not breaking:

- Adding a new syscall number or `trap_GetValue` key.
- Making a call faster with bit-identical results.
- Adding a bounds check that turns an out-of-bounds memory access into a clean error. Note it in the reference file, because a mod that got lucky before will now stop with an error.
- Fixing a crash where the old behaviour was undefined.

When in doubt, treat it as breaking and add a new call.

## Numbering

Rules for numbers in `gameImport_t`, `cgameImport_t` and `uiImport_t`:

1. **Every new entry gets an explicit number** (`= N`). Today's extension numbers are implicit (`G_CVAR_SETDESCRIPTION` is 582 only because of its position) and the enums must not be edited above them.
2. **Numbers are never reused**, even after removal. A retired number stays in the enum as a comment.
3. **Ranges:**

| Range | Owner | Notes |
|---|---|---|
| 0–99 | id Software | Core calls. Only numbers already in the enums exist. |
| 100–106 | id Software | Shared traps, the same in every interface |
| 107–699 | id and upstream Quake3e | id's maths calls start at 107; Quake3e's own extensions follow them implicitly (game 582; cgame 112–117; ui 109–111). The game enum also holds botlib at 200–581. Leave this range to upstream so merges stay clean. |
| 700 | Shared | `COM_TRAP_GETVALUE`, the discovery call |
| 701–999 | Upstream | Unassigned. Left free in case upstream Quake3e adds calls near 700. |
| 1000–1999 | This engine | Extensions added here. Allocate upwards within each interface. If the same feature exists in several interfaces, use the same number in each when it's free. |
| 2000 and up | Unassigned | Decide when needed. |

QVMs encode a syscall as a negative call address (`~number`), and native modules pass it as an `intptr_t`, so any non-negative `int` works for both. The first allocation is 1000, `*_DETERMINISTIC_MATH`, in all three interfaces. Upstream Quake3e and ioquake3 weren't checked for this document; check their current headers before the next one.

4. **Keys.** Each extension gets a `trap_GetValue` key named after its trap function plus a project suffix. Quake3e's keys use `_Q3E` (`trap_Cvar_SetDescription_Q3E`); some older keys have no suffix. This engine's keys need their own suffix so they can't clash with upstream's. The suffix hasn't been chosen yet; that's an open decision for the maintainer. A changed version of an extension gets a new key (`_v2` before the suffix) as well as a new number. Flags and constants, as opposed to syscalls, can be exposed the same way (see `SVF_SELF_PORTAL2_Q3E`).

5. **Exports** (`gameExport_t` and friends) are append-only. `vmMain` takes at most three arguments, so a new export with more data passes a pointer the module returns from an earlier call. Whether an existing module tolerates an export number it doesn't know depends on its `vmMain`, which the engine can't inspect, so a new export may only be called after the module has opted in through an extension call.

## How to add an extension

Worked through for a hypothetical cgame call `trap_Example( const vec3_t in, vec3_t out )`. Server-game and UI extensions follow the same steps in `sv_game.c` and `cl_ui.c`.

**Engine side**

1. **Check it belongs in the engine** (rules 4 and 5). If it's game-specific, it goes in the mod.
2. **Add the enum entry** to `code/cgame/cg_public.h`, after everything else in the enum, with an explicit number from the 1000 range and a comment giving the signature:
   ```c
   CG_EXAMPLE = 1000,	// ( const float *in, float *out )
   ```
3. **Add the handler case** in `CL_CgameSystemCalls` (`code/client/cl_cgame.c`):
   - Read arguments with `args[n]` (integers), `VMA(n)` (pointers) and `VMF(n)` (floats).
   - Bounds-check every buffer the engine reads or writes by length: `VM_CHECKBOUNDS( cgvm, args[n], size )` for one buffer, `VM_CHECKBOUNDS2` for two buffers of the same length, `VM_CHECKBOUNDS3( cgvm, args[n], count, sizeof( elem ) )` for arrays.
   - Validate indices and handles. Return an error value for bad input the mod could plausibly pass; use `ERR_DROP` only for misuse that can't be recovered.
   - Return floats as `FloatAsInt( f )`.
   - Don't keep a `VMA` pointer after the call returns unless the call is an explicit registration like `G_LOCATE_GAME_DATA`.
   - If the feature may be unavailable (for example a renderer function pointer that can be NULL), check that in the handler too. Don't rely only on the module having asked first; `CG_R_ADDLINEARLIGHTTOSCENE` currently does, and would crash.
   - Keep to the native argument limit: 13 arguments for game, 9 for cgame and ui (see [README.md](README.md#how-a-call-reaches-the-handler)), or raise the array in `SV_DllSyscall` / `CL_DllSyscall` / `UI_DllSyscall` in the same change.
4. **Advertise it** in `CL_GetValue` (or `SV_GetValue` / `UI_GetValue`):
   ```c
   if ( !Q_stricmp( key, "trap_Example_<suffix>" ) ) {
       Com_sprintf( value, valueSize, "%i", CG_EXAMPLE );
       return qtrue;
   }
   ```
   Add the availability condition to the `if` when the feature can be missing.
5. **Scope any state to the module.** If the call switches on engine behaviour, store that in client or server state and clear it when the module loads and unloads (`CL_ShutdownCGame`, `CL_ShutdownUI`, `SV_ShutdownGameProgs`). `trap_DeterministicMath_Q3E` keeps its flag per `vmIndex_t` in `vm.c` and clears it in `VM_Create` and `VM_Free`.
6. **Keep it deterministic** if game logic or prediction can depend on the result: no wall clock, no unseeded randomness, the same answer on every platform and in QVM and native builds.
7. **Document it** in the interface reference ([cgame.md](cgame.md)) and the key table in [README.md](README.md#keys-that-exist-today): number, key, arguments, return value, behaviour and errors.
8. **Test it.** Run the retail baseq3 and CPMA regression (rule 6), plus a test that exercises the new call and checks it does nothing when the mod doesn't call it.

**Module side**

1. Read the cvar `//trap_GetValue` with the string-buffer cvar call. If it's empty, the engine has no extensions; stop here and use the fallback.
2. Call syscall 700 with the key. If it returns 0, the feature isn't there; use the fallback.
3. Parse the value with `atoi` and keep the number.
4. Call it. A native module calls its syscall pointer with the number as the first argument. A QVM calls through a function pointer whose value is `~number` (the negative address the VM treats as a syscall). Pass floats with `PASSFLOAT` and convert float returns back from their bit pattern.

## Mods in other repositories

The target game lives in its own repository and may be commercial. Its modules have to be buildable against this API without copying GPL game code, and ideally without including the GPL headers either.

What that means for this project:

- **The documentation is the specification.** Everything a mod needs to call the engine (numbers, argument order and types, return values, the discovery sequence) must be written down here, so a mod can write its own declarations from the docs. These reference files cover the calls. They don't yet cover the field layouts of the shared structures ([README.md](README.md#data-shared-by-layout-not-by-call)); that is the remaining gap for a clean-room header.
- **New extensions should be self-contained.** Define their structures from scratch, documented here field by field, instead of extending id's structures. A mod should be able to use a new engine feature such as physics or animation without touching id's `bg_*` or `g_*` code.
- **No GPL game code in the engine's extension path.** Engine features are written as engine code; they don't call back into, or embed, id's game logic.
- **Licensing of headers is undecided.** Whether this repository will offer separately licensed headers for its own extensions, and whether writing declarations from documentation is enough for a commercial module, are questions for the maintainer and someone qualified to answer them. This policy doesn't settle them.

## Open questions

- The project suffix for this engine's `trap_GetValue` keys.
- Whether to add a real version handshake for game and cgame (for example a `trap_GetValue` key reporting the engine's extension set version) or keep discovery per feature only.
- Field-by-field documentation of the shared structures.
