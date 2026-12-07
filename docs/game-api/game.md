# Server game API (`qagame`)

- Header: `code/game/g_public.h` (`gameImport_t`, `gameExport_t`), version constant `GAME_API_VERSION 8` (not checked at run time).
- Handler: `SV_GameSystemCalls` in `code/server/sv_game.c`. Native modules enter through `SV_DllSyscall` (14 slots).
- Botlib calls are forwarded to `botlib_export` (`code/botlib/botlib.h`, implemented in `code/botlib/be_interface.c` and friends).

Notation is explained in [README.md](README.md#argument-conventions-in-the-handlers): `args[n]` is an integer, `VMA(n)` a pointer into module memory, `VMF(n)` a float passed as bits. "Checked" means the handler calls a `VM_CHECKBOUNDS*` macro on that buffer before use. Behaviour that isn't stated was not verified beyond the forwarding call.

All errors below are `ERR_DROP` (the server shuts the map down) unless marked `ERR_FATAL` (the whole engine exits).

The whole server-game API runs under a syscall budget: more than 1,048,576 syscalls inside one top-level `VM_Call` is an `ERR_DROP` ("game VM syscall overflow").

## Exports

Calls the engine makes into `vmMain`. Arguments are `int`.

| # | Name | Arguments | Return used | Called from | When |
|---|---|---|---|---|---|
| 0 | `GAME_INIT` | `levelTime`, `randomSeed`, `restart` | No | `SV_InitGameVM` (`sv_game.c`) | Every map load and `map_restart`. `levelTime` is `sv.time`; `randomSeed` is `Com_Milliseconds()` (wall clock, not deterministic); `restart` is 1 for `map_restart`. The entity parser is reset to the start of the map's entity string first, and every client's `gentity` is cleared. |
| 1 | `GAME_SHUTDOWN` | `restart` | No | `SV_ShutdownGameProgs`, `SV_RestartGameProgs` | Before unload (0) or before `map_restart` (1). Leaked file handles are closed and reported afterwards. |
| 2 | `GAME_CLIENT_CONNECT` | `clientNum`, `firstTime`, `isBot` | Yes: 0 to accept, otherwise a module address of a reason string | `SV_DirectConnect` (`sv_client.c`, `firstTime` 1, `isBot` 0); `SV_SpawnServer` (`sv_init.c`) and `SV_MapRestart_f` (`sv_ccmds.c`) reconnect existing clients with `firstTime` 0 | On reject from a new connection the string is sent as an out-of-band `print`; on reconnect the client is dropped with it. Bots don't come through `SV_DirectConnect`; the game connects them itself after `G_BOT_ALLOCATE_CLIENT`. |
| 3 | `GAME_CLIENT_BEGIN` | `clientNum` | No | `SV_ClientEnterWorld` (`sv_client.c`) | Client finished loading and enters the world |
| 4 | `GAME_CLIENT_USERINFO_CHANGED` | `clientNum` | No | `SV_UpdateUserinfo_f` (`sv_client.c`) | After the server stores new userinfo |
| 5 | `GAME_CLIENT_DISCONNECT` | `clientNum` | No | `SV_DropClient`, and in `SV_DirectConnect` when a reconnecting address replaces an old slot | |
| 6 | `GAME_CLIENT_COMMAND` | `clientNum` | No | `SV_ExecuteClientCommand` (`sv_client.c`) | For any client command the server doesn't handle itself, only in `SS_GAME` and for clients at least `CS_PRIMED`. Arguments are read with `G_ARGC`/`G_ARGV`. `\n` and `\r` are stripped from the arguments first (also `;` when the OSP data-mask workaround is active). |
| 7 | `GAME_CLIENT_THINK` | `clientNum` | No | `SV_ClientThink` (`sv_client.c`), also reached by `BOTLIB_USER_COMMAND` | For each usercmd, after `lastUsercmd` is stored, only if the client is `CS_ACTIVE` |
| 8 | `GAME_RUN_FRAME` | `levelTime` | No | `SV_Frame` (`sv_main.c`) each server frame; also 3 settle frames plus 1 after reconnecting clients in `SV_SpawnServer`, and 3 settle frames in `SV_MapRestart_f` | Time advances 100 ms per settle frame |
| 9 | `GAME_CONSOLE_COMMAND` | none | Yes: non-zero if the game handled the command | `SV_GameCommand` (`sv_game.c`) | For server console commands the engine doesn't know, only in `SS_GAME` |
| 10 | `BOTAI_START_FRAME` | `time` | No | `SV_BotFrame` (`sv_bot.c`) | Each server frame when `bot_enable` is set, and in the settle frames at map load |

## Core syscalls (0–45)

| # | Name | Arguments | Returns | Behaviour and quirks |
|---|---|---|---|---|
| 0 | `G_PRINT` | `const char *text` | 0 | `Com_Printf( "%s", text )` |
| 1 | `G_ERROR` | `const char *text` | does not return | `Com_Error( ERR_DROP, "%s", text )` |
| 2 | `G_MILLISECONDS` | none | `int` ms | `Sys_Milliseconds()`: real time since engine start. Not deterministic (see plan, phase 1). |
| 3 | `G_CVAR_REGISTER` | `vmCvar_t *vmCvar` (may be NULL), `const char *name`, `const char *defaultValue`, `int flags` | 0 | `Cvar_Register`. Creates the cvar with `flags | CVAR_VM_CREATED`. Drops `CVAR_ROM` if `CVAR_ARCHIVE` is also set. Strips flags a module may not set: `CVAR_USER_CREATED`, `CVAR_SERVER_CREATED`, `CVAR_PROTECTED`, `CVAR_PRIVATE`, `CVAR_MODIFIED`, `CVAR_NONEXISTENT`. An existing `PROTECTED` or `PRIVATE` cvar keeps its value and flags. For a QVM, an existing `PRIVATE` cvar isn't bound (the `vmCvar_t` is left untouched). Otherwise fills `vmCvar` via `Cvar_Update`. |
| 4 | `G_CVAR_UPDATE` | `vmCvar_t *vmCvar` | 0 | `Cvar_Update`: copies string, value and integer if the modification count changed. `ERR_DROP` on an out-of-range handle. Skips `PRIVATE` cvars for QVMs. Warns and truncates strings longer than 255 characters. |
| 5 | `G_CVAR_SET` | `const char *name`, `const char *value` | 0 | `Cvar_SetSafe`: refuses with a console warning if the cvar is `PROTECTED` or `PRIVATE`. Otherwise sets it with force, which bypasses `ROM`, `INIT`, `CHEAT`, `DEVELOPER` and applies `LATCH` cvars immediately. Creates the cvar if missing. |
| 6 | `G_CVAR_VARIABLE_INTEGER_VALUE` | `const char *name` | `int` | `Cvar_VariableIntegerValue`; 0 if the cvar doesn't exist. No `PRIVATE` filter. |
| 7 | `G_CVAR_VARIABLE_STRING_BUFFER` | `const char *name`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). `Cvar_VariableStringBufferSafe`: empty string if the cvar is missing, or `PRIVATE` and the module is a QVM. |
| 8 | `G_ARGC` | none | `int` | `Cmd_Argc()` of the current command (client or console command being handled) |
| 9 | `G_ARGV` | `int n`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). `Cmd_ArgvBuffer`: empty string for out-of-range `n`. |
| 10 | `G_FS_FOPEN_FILE` | `const char *qpath`, `fileHandle_t *f` (may be NULL), `fsMode_t mode` | `int` | `FS_VM_OpenFile`, handle owned by the game. Read: returns the file length, or -1 if it can't be opened; with `f` NULL it only returns the length. Write/append: returns 0 on success, -1 on failure; files are created under the home path's game directory. An empty `qpath` returns -1. Paths containing `../`, `..\` or `::` are refused. Opening for write or append a name ending in `.dll`, `.exe`, `.so`, `.dylib`, `.qvm` or `.pk3` is `ERR_FATAL`. Bad `mode` is `ERR_FATAL`. |
| 11 | `G_FS_READ` | `void *buf`, `int len`, `fileHandle_t f` | `int` bytes read | Returns 0 immediately if `f` is 0 (workaround for Urban Terror passing `len` -1). Checked (`buf`, `len`). `FS_VM_ReadFile`: returns 0 for a bad handle or one not owned by the game. |
| 12 | `G_FS_WRITE` | `const void *buf`, `int len`, `fileHandle_t f` | 0 | Checked (`buf`, `len`). `FS_VM_WriteFile`: ignored for a bad or foreign handle. |
| 13 | `G_FS_FCLOSE_FILE` | `fileHandle_t f` | 0 | `FS_VM_CloseFile`: ignored for a bad or foreign handle |
| 14 | `G_SEND_CONSOLE_COMMAND` | `int exec_when`, `const char *text` | 0 | `Cbuf_ExecuteText`. The header comment lists only `text`; the handler reads `exec_when` (`EXEC_NOW` 0, `EXEC_INSERT` 1, `EXEC_APPEND` 2) first. Any other `exec_when` is `ERR_FATAL`. |
| 15 | `G_LOCATE_GAME_DATA` | `sharedEntity_t *gEnts`, `int numGEntities`, `int sizeofGEntity`, `playerState_t *clients`, `int sizeofGameClient` | 0 | Registers the game's entity and client arrays; the server reads them directly from then on. For QVMs it validates: `numGEntities <= MAX_GENTITIES` (1024), each entity at least `sizeof(sharedEntity_t)`, each client at least `sizeof(playerState_t)`, and both arrays (sized for `MAX_GENTITIES` and `MAX_CLIENTS`) inside the data segment; otherwise `ERR_DROP`. No checks for native modules. |
| 16 | `G_DROP_CLIENT` | `int clientNum`, `const char *reason` | 0 | `SV_DropClient`. Silently ignored if `clientNum` is out of range. |
| 17 | `G_SEND_SERVER_COMMAND` | `int clientNum`, `const char *text` | 0 | Reliable command to one client, or to all if `clientNum` is -1. Other out-of-range values are silently ignored. |
| 18 | `G_SET_CONFIGSTRING` | `int index`, `const char *value` (NULL means "") | 0 | `SV_SetConfigstring`. `ERR_DROP` if `index` is outside 0–1023. No-op if unchanged. Broadcast to active clients when the game is running; `CS_SERVERINFO` is skipped for clients whose entity has `SVF_NOSERVERINFO`. Long strings are split into `bcs0/1/2` commands. |
| 19 | `G_GET_CONFIGSTRING` | `int index`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). `ERR_DROP` if `size < 1` or `index` is out of range. |
| 20 | `G_GET_USERINFO` | `int clientNum`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). `ERR_DROP` if `size < 1` or `clientNum` is outside `0..sv_maxclients-1`. |
| 21 | `G_SET_USERINFO` | `int clientNum`, `const char *info` (NULL means "") | 0 | Stores userinfo and the client's `name` key. `ERR_DROP` if `clientNum` is out of range. |
| 22 | `G_GET_SERVERINFO` | `char *buf`, `int size` | 0 | Checked (`buf`, `size`). `ERR_DROP` if `size < 1`. Returns the `CS_SERVERINFO` configstring while the game runs, otherwise the current `CVAR_SERVERINFO` cvars. |
| 23 | `G_SET_BRUSH_MODEL` | `sharedEntity_t *ent`, `const char *name` | 0 | `name` must be `*N` (inline model); `ERR_DROP` if NULL or not starting with `*`, and `CM_InlineModel` drops on a bad number. Sets `s.modelindex`, `r.mins/maxs`, `r.bmodel = qtrue`, `r.contents = -1`, then links the entity. |
| 24 | `G_TRACE` | `trace_t *results`, `const vec3_t start`, `const vec3_t mins`, `const vec3_t maxs`, `const vec3_t end`, `int passEntityNum`, `int contentmask` | 0 | `SV_Trace` with a box. NULL `mins`/`maxs` mean a point. An out-of-range `passEntityNum` becomes `ENTITYNUM_NONE`. Clips against the world, then linked entities. |
| 25 | `G_POINT_CONTENTS` | `const vec3_t point`, `int passEntityNum` | `int` contents | World contents OR'd with every linked entity at the point except `passEntityNum` |
| 26 | `G_IN_PVS` | `const vec3_t p1`, `const vec3_t p2` | `qboolean` | PVS test that also requires the two areas to be connected (closed doors block) |
| 27 | `G_IN_PVS_IGNORE_PORTALS` | `const vec3_t p1`, `const vec3_t p2` | `qboolean` | PVS test only |
| 28 | `G_ADJUST_AREA_PORTAL_STATE` | `sharedEntity_t *ent`, `qboolean open` | 0 | Opens or closes the area portal the entity sits in; no-op if the entity isn't between two areas. `ERR_DROP` on a bad entity, a bad area or a negative portal reference count. |
| 29 | `G_AREAS_CONNECTED` | `int area1`, `int area2` | `qboolean` | `CM_AreasConnected`. Negative areas give `qfalse`; areas past the map's count are `ERR_DROP`. Always `qtrue` when `cm_noAreas` is set. |
| 30 | `G_LINKENTITY` | `sharedEntity_t *ent` | 0 | `SV_LinkEntity`: (re)links for collision and snapshots, computes `absmin/absmax` and `s.solid`. `ERR_DROP` if `ent->s.number` is out of range. |
| 31 | `G_UNLINKENTITY` | `sharedEntity_t *ent` | 0 | `SV_UnlinkEntity` |
| 32 | `G_ENTITIES_IN_BOX` | `const vec3_t mins`, `const vec3_t maxs`, `int *list`, `int maxcount` | `int` count | Checked (`list`, `maxcount * sizeof(int)`). The header comment says `gentity_t **list`; the engine writes entity numbers (`int`). Prints "SV_AreaEntities: MAXCOUNT" when the list fills. Matches bounding boxes only; use `G_ENTITY_CONTACT` for exact brush tests. |
| 33 | `G_ENTITY_CONTACT` | `const vec3_t mins`, `const vec3_t maxs`, `const sharedEntity_t *ent` | `qboolean` | Exact box test against the entity's clip model at its current origin and angles |
| 34 | `G_BOT_ALLOCATE_CLIENT` | none | `int` clientNum, or -1 | Takes the first free client slot, marks it `CS_ACTIVE` with a `NA_BOT` address and country "BOT" |
| 35 | `G_BOT_FREE_CLIENT` | `int clientNum` | 0 | Frees the slot and clears `SVF_BOT`. `ERR_DROP` if out of range. |
| 36 | `G_GET_USERCMD` | `int clientNum`, `usercmd_t *cmd` | 0 | Copies the client's last usercmd. `ERR_DROP` if out of range. |
| 37 | `G_GET_ENTITY_TOKEN` | `char *buf`, `int size` | `qboolean` | Checked (`buf`, `size`). Next token from the map's entity string. Returns `qfalse` once the string is exhausted. Copies with `strncpy` semantics and always terminates (written this way because the defrag mod relies on it). |
| 38 | `G_FS_GETFILELIST` | `const char *path`, `const char *ext`, `char *buf`, `int size` | `int` count | Checked (`buf`, `size`). Names are written back-to-back, NUL-separated; stops at the first name that doesn't fit. `path` `$modlist` returns the mod list instead. |
| 39 | `G_DEBUG_POLYGON_CREATE` | `int color`, `int numPoints`, `vec3_t *points` | `int` id, 0 on failure | Checked (`points`, `numPoints` × 12 bytes). Bot debug polygon; returns 0 if `numPoints` is outside 0–128. |
| 40 | `G_DEBUG_POLYGON_DELETE` | `int id` | 0 | Out-of-range ids are ignored |
| 41 | `G_REAL_TIME` | `qtime_t *qtime` (may be NULL) | `int` Unix time | `Com_RealTime`: fills local date and time. Not deterministic. |
| 42 | `G_SNAPVECTOR` | `float *v` | 0 | `Sys_SnapVector`: rounds the three components to the nearest integer in place |
| 43 | `G_TRACECAPSULE` | as `G_TRACE` | 0 | As `G_TRACE` with a capsule instead of a box |
| 44 | `G_ENTITY_CONTACTCAPSULE` | as `G_ENTITY_CONTACT` | `qboolean` | As `G_ENTITY_CONTACT` with a capsule |
| 45 | `G_FS_SEEK` | `fileHandle_t f`, `long offset`, `fsOrigin_t origin` | `int` | `FS_VM_SeekFile`: -1 for a bad or foreign handle, otherwise `FS_Seek`'s result |

## Shared traps (100–106)

`TRAP_MEMSET`, `TRAP_MEMCPY`, `TRAP_STRNCPY`, `TRAP_SIN`, `TRAP_COS`, `TRAP_ATAN2`, `TRAP_SQRT`. Same for all interfaces; see [README.md](README.md#shared-traps-100106).

## Maths (107–113)

| # | Name | Arguments | Returns | Behaviour and quirks |
|---|---|---|---|---|
| 107 | `G_MATRIXMULTIPLY` | `float in1[3][3]`, `float in2[3][3]`, `float out[3][3]` | 0 | `MatrixMultiply` |
| 108 | `G_ANGLEVECTORS` | `const vec3_t angles`, `vec3_t forward`, `vec3_t right`, `vec3_t up` (each output may be NULL) | 0 | `AngleVectors` |
| 109 | `G_PERPENDICULARVECTOR` | `vec3_t dst`, `const vec3_t src` | 0 | `PerpendicularVector` |
| 110 | `G_FLOOR` | `float x` | float bits | `floor`. May be inlined by the x86 JIT (README). |
| 111 | `G_CEIL` | `float x` | float bits | `ceil`. May be inlined by the x86 JIT. |
| 112 | `G_TESTPRINTINT` | `char *buf`, `int n` | `int` length | `sprintf( buf, "%i", n )`. Not bounds-checked. |
| 113 | `G_TESTPRINTFLOAT` | `char *buf`, `float f` | `int` length | `sprintf( buf, "%f", f )`. Not bounds-checked. |

## Botlib: library and server glue (200–211)

| # | Name | Arguments | Returns | Behaviour and quirks |
|---|---|---|---|---|
| 200 | `BOTLIB_SETUP` | none | `int` | `SV_BotLibSetup`: 0 without calling botlib if `bot_enable` is 0; -1 if botlib wasn't initialised; otherwise `BotLibSetup()` |
| 201 | `BOTLIB_SHUTDOWN` | none | `int` | -1 if botlib isn't loaded, otherwise `BotLibShutdown()` |
| 202 | `BOTLIB_LIBVAR_SET` | `const char *name`, `const char *value` | `int` | `BotLibVarSet` (botlib's own variables, not cvars) |
| 203 | `BOTLIB_LIBVAR_GET` | `const char *name`, `char *buf`, `int size` | `int` | Checked (`buf`, `size`). `BotLibVarGet` |
| 204 | `BOTLIB_PC_ADD_GLOBAL_DEFINE` | `const char *define` | `int` | `PC_AddGlobalDefine` (botlib script precompiler) |
| 205 | `BOTLIB_START_FRAME` | `float time` | `int` | `BotLibStartFrame` |
| 206 | `BOTLIB_LOAD_MAP` | `const char *mapname` | `int` | `BotLibLoadMap`: loads the AAS file |
| 207 | `BOTLIB_UPDATENTITY` | `int ent`, `bot_entitystate_t *state` | `int` | `BotLibUpdateEntity` |
| 208 | `BOTLIB_TEST` | `int parm0`, `char *parm1`, `vec3_t parm2`, `vec3_t parm3` | `int` | `Test` debug hook |
| 209 | `BOTLIB_GET_SNAPSHOT_ENTITY` | `int clientNum`, `int sequence` | `int` entity number, or -1 | Entity `sequence` of the client's current outgoing snapshot; -1 if either index is out of range |
| 210 | `BOTLIB_GET_CONSOLE_MESSAGE` | `int clientNum`, `char *buf`, `int size` | `qboolean` | Checked (`buf`, `size`). Pops the next unacknowledged reliable command sent to that (bot) client and refreshes its `lastPacketTime`. `qfalse` if none or out of range. |
| 211 | `BOTLIB_USER_COMMAND` | `int clientNum`, `usercmd_t *cmd` | 0 | Runs `SV_ClientThink` for the bot, which calls `GAME_CLIENT_THINK` back into the game. Ignored if out of range. |

## Botlib: AAS (300–318)

| # | Name | Arguments | Returns | Behaviour |
|---|---|---|---|---|
| 300 | `BOTLIB_AAS_ENABLE_ROUTING_AREA` | `int areanum`, `int enable` | `int` | `AAS_EnableRoutingArea` |
| 301 | `BOTLIB_AAS_BBOX_AREAS` | `vec3_t absmins`, `vec3_t absmaxs`, `int *areas`, `int maxareas` | `int` count | `AAS_BBoxAreas`. Not bounds-checked. |
| 302 | `BOTLIB_AAS_AREA_INFO` | `int areanum`, `aas_areainfo_t *info` | `int` | `AAS_AreaInfo` |
| 303 | `BOTLIB_AAS_ENTITY_INFO` | `int entnum`, `aas_entityinfo_t *info` | 0 | `AAS_EntityInfo` |
| 304 | `BOTLIB_AAS_INITIALIZED` | none | `int` | `AAS_Initialized` |
| 305 | `BOTLIB_AAS_PRESENCE_TYPE_BOUNDING_BOX` | `int presencetype`, `vec3_t mins`, `vec3_t maxs` | 0 | `AAS_PresenceTypeBoundingBox` |
| 306 | `BOTLIB_AAS_TIME` | none | float bits | `AAS_Time` |
| 307 | `BOTLIB_AAS_POINT_AREA_NUM` | `vec3_t point` | `int` | `AAS_PointAreaNum` |
| 308 | `BOTLIB_AAS_TRACE_AREAS` | `vec3_t start`, `vec3_t end`, `int *areas`, `vec3_t *points`, `int maxareas` | `int` count | `AAS_TraceAreas`. Not bounds-checked. |
| 309 | `BOTLIB_AAS_POINT_CONTENTS` | `vec3_t point` | `int` | `AAS_PointContents` |
| 310 | `BOTLIB_AAS_NEXT_BSP_ENTITY` | `int ent` | `int` | `AAS_NextBSPEntity` |
| 311 | `BOTLIB_AAS_VALUE_FOR_BSP_EPAIR_KEY` | `int ent`, `const char *key`, `char *value`, `int size` | `int` | Checked (`value`, `size`). `AAS_ValueForBSPEpairKey` |
| 312 | `BOTLIB_AAS_VECTOR_FOR_BSP_EPAIR_KEY` | `int ent`, `const char *key`, `vec3_t v` | `int` | `AAS_VectorForBSPEpairKey` |
| 313 | `BOTLIB_AAS_FLOAT_FOR_BSP_EPAIR_KEY` | `int ent`, `const char *key`, `float *value` | `int` | `AAS_FloatForBSPEpairKey` |
| 314 | `BOTLIB_AAS_INT_FOR_BSP_EPAIR_KEY` | `int ent`, `const char *key`, `int *value` | `int` | `AAS_IntForBSPEpairKey` |
| 315 | `BOTLIB_AAS_AREA_REACHABILITY` | `int areanum` | `int` | `AAS_AreaReachability` |
| 316 | `BOTLIB_AAS_AREA_TRAVEL_TIME_TO_GOAL_AREA` | `int areanum`, `vec3_t origin`, `int goalareanum`, `int travelflags` | `int` | `AAS_AreaTravelTimeToGoalArea` |
| 317 | `BOTLIB_AAS_SWIMMING` | `vec3_t origin` | `int` | `AAS_Swimming` |
| 318 | `BOTLIB_AAS_PREDICT_CLIENT_MOVEMENT` | `aas_clientmove_t *move`, `int entnum`, `const vec3_t origin`, `int presencetype`, `int onground`, `const vec3_t velocity`, `const vec3_t cmdmove`, `int cmdframes`, `int maxframes`, `float frametime`, `int stopevent`, `int stopareanum`, `int visualize` | `int` | `AAS_PredictClientMovement`. Uses all 13 argument slots (`args[1..13]`), the most of any call. |

## Botlib: elementary actions (400–423)

All take the bot's `int client` first and return 0 unless stated. Each forwards to the matching `EA_*` function, which records the action into the bot's input for the frame.

| # | Name | Further arguments | Behaviour |
|---|---|---|---|
| 400 | `BOTLIB_EA_SAY` | `const char *str` | `EA_Say`: chat to all |
| 401 | `BOTLIB_EA_SAY_TEAM` | `const char *str` | `EA_SayTeam` |
| 402 | `BOTLIB_EA_COMMAND` | `const char *command` | `EA_Command`: issue a client command |
| 403 | `BOTLIB_EA_ACTION` | `int action` | `EA_Action`: OR action flags |
| 404 | `BOTLIB_EA_GESTURE` | none | `EA_Gesture` |
| 405 | `BOTLIB_EA_TALK` | none | `EA_Talk` |
| 406 | `BOTLIB_EA_ATTACK` | none | `EA_Attack` |
| 407 | `BOTLIB_EA_USE` | none | `EA_Use` |
| 408 | `BOTLIB_EA_RESPAWN` | none | `EA_Respawn` |
| 409 | `BOTLIB_EA_CROUCH` | none | `EA_Crouch` |
| 410 | `BOTLIB_EA_MOVE_UP` | none | `EA_MoveUp` |
| 411 | `BOTLIB_EA_MOVE_DOWN` | none | `EA_MoveDown` |
| 412 | `BOTLIB_EA_MOVE_FORWARD` | none | `EA_MoveForward` |
| 413 | `BOTLIB_EA_MOVE_BACK` | none | `EA_MoveBack` |
| 414 | `BOTLIB_EA_MOVE_LEFT` | none | `EA_MoveLeft` |
| 415 | `BOTLIB_EA_MOVE_RIGHT` | none | `EA_MoveRight` |
| 416 | `BOTLIB_EA_SELECT_WEAPON` | `int weapon` | `EA_SelectWeapon` |
| 417 | `BOTLIB_EA_JUMP` | none | `EA_Jump` |
| 418 | `BOTLIB_EA_DELAYED_JUMP` | none | `EA_DelayedJump` |
| 419 | `BOTLIB_EA_MOVE` | `vec3_t dir`, `float speed` | `EA_Move` |
| 420 | `BOTLIB_EA_VIEW` | `vec3_t viewangles` | `EA_View` |
| 421 | `BOTLIB_EA_END_REGULAR` | `float thinktime` | `EA_EndRegular` |
| 422 | `BOTLIB_EA_GET_INPUT` | `float thinktime`, `bot_input_t *input` | `EA_GetInput`: copies the accumulated input out |
| 423 | `BOTLIB_EA_RESET_INPUT` | none | `EA_ResetInput` |

## Botlib: AI (500–581)

Each forwards to the same-named function on `botlib_export->ai` (or `->aas` / the precompiler where noted). Numbers 575–581 sit at the end of the AI block but belong to AAS and the precompiler.

| # | Name | Arguments | Returns | Behaviour and quirks |
|---|---|---|---|---|
| 500 | `BOTLIB_AI_LOAD_CHARACTER` | `const char *charfile`, `float skill` | `int` handle | `BotLoadCharacter` |
| 501 | `BOTLIB_AI_FREE_CHARACTER` | `int character` | 0 | `BotFreeCharacter` |
| 502 | `BOTLIB_AI_CHARACTERISTIC_FLOAT` | `int character`, `int index` | float bits | `Characteristic_Float` |
| 503 | `BOTLIB_AI_CHARACTERISTIC_BFLOAT` | `int character`, `int index`, `float min`, `float max` | float bits | `Characteristic_BFloat` (bounded) |
| 504 | `BOTLIB_AI_CHARACTERISTIC_INTEGER` | `int character`, `int index` | `int` | `Characteristic_Integer` |
| 505 | `BOTLIB_AI_CHARACTERISTIC_BINTEGER` | `int character`, `int index`, `int min`, `int max` | `int` | `Characteristic_BInteger` |
| 506 | `BOTLIB_AI_CHARACTERISTIC_STRING` | `int character`, `int index`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). `Characteristic_String` |
| 507 | `BOTLIB_AI_ALLOC_CHAT_STATE` | none | `int` handle | `BotAllocChatState` |
| 508 | `BOTLIB_AI_FREE_CHAT_STATE` | `int handle` | 0 | `BotFreeChatState` |
| 509 | `BOTLIB_AI_QUEUE_CONSOLE_MESSAGE` | `int chatstate`, `int type`, `const char *message` | 0 | `BotQueueConsoleMessage` |
| 510 | `BOTLIB_AI_REMOVE_CONSOLE_MESSAGE` | `int chatstate`, `int handle` | 0 | `BotRemoveConsoleMessage` |
| 511 | `BOTLIB_AI_NEXT_CONSOLE_MESSAGE` | `int chatstate`, `bot_consolemessage_t *cm` | `int` | `BotNextConsoleMessage`. The engine writes the QVM layout `bot_consolemessage_qvm_t` (`be_ai_chat.h`), whose `prev`/`next` are ints. |
| 512 | `BOTLIB_AI_NUM_CONSOLE_MESSAGE` | `int chatstate` | `int` | `BotNumConsoleMessages` |
| 513 | `BOTLIB_AI_INITIAL_CHAT` | `int chatstate`, `const char *type`, `int mcontext`, `const char *var0` … `var7` | 0 | `BotInitialChat` (11 arguments) |
| 514 | `BOTLIB_AI_REPLY_CHAT` | `int chatstate`, `const char *message`, `int mcontext`, `int vcontext`, `const char *var0` … `var7` | `int` | `BotReplyChat` (12 arguments) |
| 515 | `BOTLIB_AI_CHAT_LENGTH` | `int chatstate` | `int` | `BotChatLength` |
| 516 | `BOTLIB_AI_ENTER_CHAT` | `int chatstate`, `int client`, `int sendto` | 0 | `BotEnterChat` |
| 517 | `BOTLIB_AI_STRING_CONTAINS` | `const char *str1`, `const char *str2`, `int casesensitive` | `int` | `StringContains` |
| 518 | `BOTLIB_AI_FIND_MATCH` | `const char *str`, `bot_match_t *match`, `unsigned long context` | `int` | `BotFindMatch`. `context` arrives as `args[3]` (an `intptr_t`). |
| 519 | `BOTLIB_AI_MATCH_VARIABLE` | `bot_match_t *match`, `int variable`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). `BotMatchVariable` |
| 520 | `BOTLIB_AI_UNIFY_WHITE_SPACES` | `char *string` | 0 | `UnifyWhiteSpaces` (in place) |
| 521 | `BOTLIB_AI_REPLACE_SYNONYMS` | `char *string`, `unsigned long context` | 0 | `BotReplaceSynonyms` in place. Quirk: the call carries no buffer size, so the engine passes `VM_DATA_GUARD_SIZE` (1024) as the size, relying on the QVM guard area. |
| 522 | `BOTLIB_AI_LOAD_CHAT_FILE` | `int chatstate`, `const char *chatfile`, `const char *chatname` | `int` | `BotLoadChatFile` |
| 523 | `BOTLIB_AI_SET_CHAT_GENDER` | `int chatstate`, `int gender` | 0 | `BotSetChatGender` |
| 524 | `BOTLIB_AI_SET_CHAT_NAME` | `int chatstate`, `const char *name`, `int client` | 0 | `BotSetChatName` |
| 525 | `BOTLIB_AI_RESET_GOAL_STATE` | `int goalstate` | 0 | `BotResetGoalState` |
| 526 | `BOTLIB_AI_RESET_AVOID_GOALS` | `int goalstate` | 0 | `BotResetAvoidGoals` |
| 527 | `BOTLIB_AI_PUSH_GOAL` | `int goalstate`, `bot_goal_t *goal` | 0 | `BotPushGoal` |
| 528 | `BOTLIB_AI_POP_GOAL` | `int goalstate` | 0 | `BotPopGoal` |
| 529 | `BOTLIB_AI_EMPTY_GOAL_STACK` | `int goalstate` | 0 | `BotEmptyGoalStack` |
| 530 | `BOTLIB_AI_DUMP_AVOID_GOALS` | `int goalstate` | 0 | `BotDumpAvoidGoals` (debug print) |
| 531 | `BOTLIB_AI_DUMP_GOAL_STACK` | `int goalstate` | 0 | `BotDumpGoalStack` (debug print) |
| 532 | `BOTLIB_AI_GOAL_NAME` | `int number`, `char *name`, `int size` | 0 | Checked (`name`, `size`). `BotGoalName` |
| 533 | `BOTLIB_AI_GET_TOP_GOAL` | `int goalstate`, `bot_goal_t *goal` | `int` | `BotGetTopGoal` |
| 534 | `BOTLIB_AI_GET_SECOND_GOAL` | `int goalstate`, `bot_goal_t *goal` | `int` | `BotGetSecondGoal` |
| 535 | `BOTLIB_AI_CHOOSE_LTG_ITEM` | `int goalstate`, `vec3_t origin`, `int *inventory`, `int travelflags` | `int` | `BotChooseLTGItem` (long-term goal) |
| 536 | `BOTLIB_AI_CHOOSE_NBG_ITEM` | `int goalstate`, `vec3_t origin`, `int *inventory`, `int travelflags`, `bot_goal_t *ltg`, `float maxtime` | `int` | `BotChooseNBGItem` (nearby goal) |
| 537 | `BOTLIB_AI_TOUCHING_GOAL` | `const vec3_t origin`, `const bot_goal_t *goal` | `int` | `BotTouchingGoal` |
| 538 | `BOTLIB_AI_ITEM_GOAL_IN_VIS_BUT_NOT_VISIBLE` | `int viewer`, `vec3_t eye`, `vec3_t viewangles`, `bot_goal_t *goal` | `int` | `BotItemGoalInVisButNotVisible` |
| 539 | `BOTLIB_AI_GET_LEVEL_ITEM_GOAL` | `int index`, `const char *classname`, `bot_goal_t *goal` | `int` | `BotGetLevelItemGoal` |
| 540 | `BOTLIB_AI_AVOID_GOAL_TIME` | `int goalstate`, `int number` | float bits | `BotAvoidGoalTime` |
| 541 | `BOTLIB_AI_INIT_LEVEL_ITEMS` | none | 0 | `BotInitLevelItems` |
| 542 | `BOTLIB_AI_UPDATE_ENTITY_ITEMS` | none | 0 | `BotUpdateEntityItems` |
| 543 | `BOTLIB_AI_LOAD_ITEM_WEIGHTS` | `int goalstate`, `const char *filename` | `int` | `BotLoadItemWeights` |
| 544 | `BOTLIB_AI_FREE_ITEM_WEIGHTS` | `int goalstate` | 0 | `BotFreeItemWeights` |
| 545 | `BOTLIB_AI_SAVE_GOAL_FUZZY_LOGIC` | `int goalstate`, `const char *filename` | 0 | `BotSaveGoalFuzzyLogic` |
| 546 | `BOTLIB_AI_ALLOC_GOAL_STATE` | `int client` | `int` handle | `BotAllocGoalState` |
| 547 | `BOTLIB_AI_FREE_GOAL_STATE` | `int handle` | 0 | `BotFreeGoalState` |
| 548 | `BOTLIB_AI_RESET_MOVE_STATE` | `int movestate` | 0 | `BotResetMoveState` |
| 549 | `BOTLIB_AI_MOVE_TO_GOAL` | `bot_moveresult_t *result`, `int movestate`, `bot_goal_t *goal`, `int travelflags` | 0 | `BotMoveToGoal` |
| 550 | `BOTLIB_AI_MOVE_IN_DIRECTION` | `int movestate`, `vec3_t dir`, `float speed`, `int type` | `int` | `BotMoveInDirection` |
| 551 | `BOTLIB_AI_RESET_AVOID_REACH` | `int movestate` | 0 | `BotResetAvoidReach` |
| 552 | `BOTLIB_AI_RESET_LAST_AVOID_REACH` | `int movestate` | 0 | `BotResetLastAvoidReach` |
| 553 | `BOTLIB_AI_REACHABILITY_AREA` | `vec3_t origin`, `int testground` | `int` | `BotReachabilityArea` |
| 554 | `BOTLIB_AI_MOVEMENT_VIEW_TARGET` | `int movestate`, `bot_goal_t *goal`, `int travelflags`, `float lookahead`, `vec3_t target` | `int` | `BotMovementViewTarget` |
| 555 | `BOTLIB_AI_ALLOC_MOVE_STATE` | none | `int` handle | `BotAllocMoveState` |
| 556 | `BOTLIB_AI_FREE_MOVE_STATE` | `int handle` | 0 | `BotFreeMoveState` |
| 557 | `BOTLIB_AI_INIT_MOVE_STATE` | `int handle`, `bot_initmove_t *initmove` | 0 | `BotInitMoveState` |
| 558 | `BOTLIB_AI_CHOOSE_BEST_FIGHT_WEAPON` | `int weaponstate`, `int *inventory` | `int` | `BotChooseBestFightWeapon` |
| 559 | `BOTLIB_AI_GET_WEAPON_INFO` | `int weaponstate`, `int weapon`, `weaponinfo_t *weaponinfo` | 0 | `BotGetWeaponInfo` |
| 560 | `BOTLIB_AI_LOAD_WEAPON_WEIGHTS` | `int weaponstate`, `const char *filename` | `int` | `BotLoadWeaponWeights` |
| 561 | `BOTLIB_AI_ALLOC_WEAPON_STATE` | none | `int` handle | `BotAllocWeaponState` |
| 562 | `BOTLIB_AI_FREE_WEAPON_STATE` | `int weaponstate` | 0 | `BotFreeWeaponState` |
| 563 | `BOTLIB_AI_RESET_WEAPON_STATE` | `int weaponstate` | 0 | `BotResetWeaponState` |
| 564 | `BOTLIB_AI_GENETIC_PARENTS_AND_CHILD_SELECTION` | `int numranks`, `float *ranks`, `int *parent1`, `int *parent2`, `int *child` | `int` | `GeneticParentsAndChildSelection` |
| 565 | `BOTLIB_AI_INTERBREED_GOAL_FUZZY_LOGIC` | `int parent1`, `int parent2`, `int child` | 0 | `BotInterbreedGoalFuzzyLogic` |
| 566 | `BOTLIB_AI_MUTATE_GOAL_FUZZY_LOGIC` | `int goalstate`, `float range` | 0 | `BotMutateGoalFuzzyLogic` |
| 567 | `BOTLIB_AI_GET_NEXT_CAMP_SPOT_GOAL` | `int num`, `bot_goal_t *goal` | `int` | `BotGetNextCampSpotGoal` |
| 568 | `BOTLIB_AI_GET_MAP_LOCATION_GOAL` | `const char *name`, `bot_goal_t *goal` | `int` | `BotGetMapLocationGoal` |
| 569 | `BOTLIB_AI_NUM_INITIAL_CHATS` | `int chatstate`, `const char *type` | `int` | `BotNumInitialChats` |
| 570 | `BOTLIB_AI_GET_CHAT_MESSAGE` | `int chatstate`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). `BotGetChatMessage` |
| 571 | `BOTLIB_AI_REMOVE_FROM_AVOID_GOALS` | `int goalstate`, `int number` | 0 | `BotRemoveFromAvoidGoals` |
| 572 | `BOTLIB_AI_PREDICT_VISIBLE_POSITION` | `vec3_t origin`, `int areanum`, `bot_goal_t *goal`, `int travelflags`, `vec3_t target` | `int` | `BotPredictVisiblePosition` |
| 573 | `BOTLIB_AI_SET_AVOID_GOAL_TIME` | `int goalstate`, `int number`, `float avoidtime` | 0 | `BotSetAvoidGoalTime` |
| 574 | `BOTLIB_AI_ADD_AVOID_SPOT` | `int movestate`, `const vec3_t origin`, `float radius`, `int type` | 0 | `BotAddAvoidSpot` |
| 575 | `BOTLIB_AAS_ALTERNATIVE_ROUTE_GOAL` | `vec3_t start`, `int startareanum`, `vec3_t goal`, `int goalareanum`, `int travelflags`, `aas_altroutegoal_t *altroutegoals`, `int maxaltroutegoals`, `int type` | `int` | `AAS_AlternativeRouteGoals`. Not bounds-checked. |
| 576 | `BOTLIB_AAS_PREDICT_ROUTE` | `aas_predictroute_t *route`, `int areanum`, `vec3_t origin`, `int goalareanum`, `int travelflags`, `int maxareas`, `int maxtime`, `int stopevent`, `int stopcontents`, `int stoptfl`, `int stopareanum` | `int` | `AAS_PredictRoute` |
| 577 | `BOTLIB_AAS_POINT_REACHABILITY_AREA_INDEX` | `vec3_t point` | `int` | `AAS_PointReachabilityAreaIndex` |
| 578 | `BOTLIB_PC_LOAD_SOURCE` | `const char *filename` | `int` handle | `PC_LoadSourceHandle` (botlib script precompiler) |
| 579 | `BOTLIB_PC_FREE_SOURCE` | `int handle` | `int` | `PC_FreeSourceHandle` |
| 580 | `BOTLIB_PC_READ_TOKEN` | `int handle`, `pc_token_t *token` | `int` | Checked (`token`, `sizeof(pc_token_t)`). `PC_ReadTokenHandle` |
| 581 | `BOTLIB_PC_SOURCE_FILE_AND_LINE` | `int handle`, `char *filename`, `int *line` | `int` | `PC_SourceFileAndLine`. `filename` is not bounds-checked. |

## Extensions

| # | Name | GetValue key | Arguments | Returns | Behaviour |
|---|---|---|---|---|---|
| 582 | `G_CVAR_SETDESCRIPTION` | `trap_Cvar_SetDescription_Q3E` | `const char *name`, `const char *description` | 0 | `Cvar_SetDescription2`: sets the description shown in the console. Ignored if the cvar doesn't exist, the description is NULL, empty, or 1024 characters or longer. Its number is implicit (it follows `BOTLIB_PC_SOURCE_FILE_AND_LINE`). |
| 700 | `G_TRAP_GETVALUE` | (discovered through the `//trap_GetValue` cvar) | `char *value`, `int size`, `const char *key` | `qboolean` | Checked (`value`, `size`). `SV_GetValue`; see [README.md](README.md#extension-discovery-trap_getvalue). |
| 1000 | `G_DETERMINISTIC_MATH` | `trap_DeterministicMath_KQ` | `int enable` | `qboolean`, the previous setting | Opt-in to bit-identical maths on every platform for `TRAP_SIN`, `TRAP_COS`, `TRAP_ATAN2`, `TRAP_SQRT` and `G_ANGLEVECTORS`. Off by default and whenever the module is loaded or unloaded; also on while `com_deterministic` is set. Sin and cos return NaN beyond ±1.6e6 radians. Explicitly numbered. |
| 1001 | `G_PHYSICS_BATCH` | `trap_PhysicsBatch_KQ` (only advertised when the engine is built with physics, `USE_JOLT`) | `const void *cmds`, `int cmdBytes`, `void *results`, `int resultBytes` | `int`, the number of commands run | Checked (`cmds`, `results`). Runs a buffer of physics commands, in order, against this module's own Jolt world and writes one result record per command. Stops before a command whose result would not fit. The world is created on first use and destroyed when the module unloads, along with its 64 save slots. A malformed command (bad size, unknown op, bad slot) stops the module with `ERR_DROP`. The wire format is `code/physics/phys_batch.h`; `code/game/bg_physics.c` has a builder and a self test. Explicitly numbered. |
| 1002 | `G_SKELETON_BATCH` | `trap_SkeletonBatch_KQ`; `trap_SkeletonBatch_KQ_version` gives the wire format's version (`SB_VERSION`, 1) | `const void *cmds`, `int cmdBytes`, `void *results`, `int resultBytes` | `int`, the number of commands run | Checked (`cmds`, `results`). Skeletons and animation poses from IQM models, the same in game and cgame (#47). Runs a buffer of commands in order (register a model, look up a joint, read an animation, pose joints in world space) and writes one result record per command. Stops before a command whose result would not fit. Each module has its own list of up to 64 models, freed when it unloads; poses keep no engine state. A malformed command (bad size, unknown op, bad model handle, joint or animation out of range, too many layers or joints) stops the module with `ERR_DROP`. The wire format is `code/skeleton/skel_batch.h`; `code/game/bg_skeleton.c` has a builder and a self test (`skeltest`, `cg_skeltest`). Explicitly numbered. |
| 1003 | `G_SET_RELEVANCE` | `trap_SetRelevance_KQ` | `const char *provider`, `const char *params` | `qboolean`: `qtrue` if the provider is now in use | Chooses the server's network relevance provider for this map, overriding the cvar `sv_relevance`. Only during `GAME_INIT`; see [Choosing the relevance provider](#choosing-the-relevance-provider-trap_setrelevance_kq). A refused call returns `qfalse` and changes nothing. Explicitly numbered. |
| 1004 | `G_PERCEPTION_BATCH` | `trap_PerceptionBatch_KQ`; `trap_PerceptionBatch_KQ_version` gives the wire format's version (`PE_VERSION`, 2: `PE_HEAR` is new in 2) | `const void *cmds`, `int cmdBytes`, `void *results`, `int resultBytes` | `int`, the number of commands run | Checked (`cmds`, `results`). What an AI character perceives (#374): a view cone with a spotting delay, hearing (fainter with distance and through walls, with a direction error), and memory of where targets were seen, noticed or heard, fading over a few seconds. Runs a buffer of commands in order and writes one result record per command; stops before a command whose result would not fit. Keeps no engine state: each command carries the module's memory of one observer and target, and its result the updated memory. A malformed command (bad size, unknown op) stops the module with `ERR_DROP`. See [AI perception](#ai-perception-trap_perceptionbatch_kq); the wire format is `code/qcommon/perc_batch.h`. Explicitly numbered. |

`SVF_SELF_PORTAL2_Q3E` is a flag, not a syscall; see [README.md](README.md#keys-that-exist-today).

### AI perception (`trap_PerceptionBatch_KQ`)

What a bot or other AI character has noticed, instead of every entity's true position (#374). The engine does the per-frame maths; the module decides what to do with it, and keeps the memory.

```c
int trap_PerceptionBatch_KQ( const void *cmds, int cmdBytes, void *results, int resultBytes );	// 1004
```

Discover the number with `trap_GetValue( buf, size, "trap_PerceptionBatch_KQ" )`; a QVM calls it through a function pointer whose value is `~number`. `BotPerceptionAvailable` in `code/game/ai_dmq3.c` shows both. Commands and results are those of `code/qcommon/perc_batch.h`, plain C89 with no pointers:

| Op | Command | Result (`peResult_t`) |
|---|---|---|
| `PE_SEE` | `peSee_t`: parameters, time (ms), eye, view angles, target point, target velocity, visibility (the module's line of sight, 0 to 1), memory | Whether the target is in the view cone, spotted, newly spotted or lost; the angle from the view centre; the distance; what the memory says now; the updated memory |
| `PE_NOTICE` | `peNotice_t`: parameters, time, eye, the true origin, error (a fraction of the distance), minimum radius, confidence, seed, memory | An imprecise position stored in the memory: where a hit came from, or later a sound. The engine moves the origin by up to `minRadius + error × distance`, from the seed and time |
| `PE_RECALL` | `peRecall_t`: parameters, time, memory | What the memory says at that time |
| `PE_HEAR` (version 2) | `peHear_t`: parameters, the time the sound was made, ear, the sound's origin, kind (`PES_*`), range, checks (`PEH_TRACE`, `PEH_PVS`), the module's own occlusion, wall and PVS factors, error, minimum radius, confidence, seed, memory | Whether it was heard, muffled, and whether it replaced the memory's notice; its loudness at the ear (in `angle`); the distance; what the memory says now; the updated memory |

- **Vision.** A target in the cone (`fov`, 120° by default) with line of sight is spotted after a delay: `spotTime` (0.25 s) at the centre of view within `spotDistance` (512 units), slower towards the edge of the cone (to `edgeFactor`, 0.35, of the speed), slower in proportion to distance beyond `spotDistance`, faster for a moving target (twice as fast at `motionSpeed`, 320 units/s), and slower for a target that is hard to see (visibility below 1). A spotted target stays spotted while it is in line of sight and within `trackFov` (180°).
- **Hearing** (version 2). The module reports a sound a target made: where, when, and its kind (footstep, jump, landing, weapon, pickup, pain, explosion, impact, voice), which gives how far it carries in the open (400 units for a footstep to 1600 for an explosion), unless the module gives a `range`. The engine shortens the range through a wall (`PEH_TRACE`: a straight line through the map's solid brushes; × `wallFactor`, 0.5) and out of the potentially visible set or behind a closed door (`PEH_PVS`; × `pvsFactor`, 0.3), and by the module's own `occlusion`. The loudness at the ear is `1 − distance / range`; a sound above 0 is heard and remembered as a notice, displaced by up to `minRadius + error × (2 − loudness) × distance` (32 units and 0.1 by default; half as much again when muffled), with confidence `confidence × (0.5 + 0.5 × loudness)` (0.8). It replaces the memory's notice only when it is no older and at least as confident as what is left of that. The checks read the loaded map, and are skipped with none loaded.
- **Memory.** Where and when the target was last seen, and the last noticed (or heard) position with its radius. Confidence in each fades to 0 over `memoryTime` (4 s). A target seen recently is spotted again faster: spotting starts from the confidence left. The result's `knownOrigin` is the true position while spotted, else the seen or noticed position with the higher confidence.
- **No engine state.** The module stores one `peMemory_t` per observer and target (all zero: never perceived) and passes it with every command, so saving or rolling back the game covers it, and there is no limit on observers or targets.
- **Parameters** (`peParams_t`) travel with every command, so each observer can have its own; a field left at 0 takes its default.
- **Same results everywhere.** The maths is `DM_*` (`q_math.c`), the same on every platform, and in QVM and native modules.
- Only in the game module; the cgame doesn't have it.

The Quake III bots use it behind the cvars `bot_perception` and `bot_hearing` (default 0); see `tests/bots/README.md`.

### Choosing the relevance provider (`trap_SetRelevance_KQ`)

Network relevance decides which entities go into each client's snapshot. The server picks a provider when a map loads, from the cvar `sv_relevance` (`bsp` by default). A game module can choose instead:

```c
qboolean trap_SetRelevance_KQ( const char *provider, const char *params );	// 1003
```

Discover the number with `trap_GetValue( buf, size, "trap_SetRelevance_KQ" )` as for any extension ([policy.md](policy.md#how-to-add-an-extension), module side); a QVM calls it through a function pointer whose value is `~number`. `code/game/g_main.c` (`G_SetRelevance`) shows both.

| `provider` | What each client's snapshot carries | `params` |
|---|---|---|
| `bsp` | The entities in the client's PVS and connected areas, as always | none: `""`, NULL or only spaces |
| `everyone` | Every linked entity, and every area | none |
| `interest` | The same entities as `bsp`, but only some of them get a new state each game frame, by priority; the rest keep the state the client last got (#170) | optional, below |

`interest` parameters are words `name=value`, separated by spaces, each name at most once. Each replaces its server cvar for this map; a name left out keeps the cvar's value.

| Name | Values | Replaces | Meaning |
|---|---|---|---|
| `budget` | 1 to 1024 | `sv_interestBudget` (64) | How many ranked entities per client get a new state each game frame |
| `near` | 0 to 8192 | `sv_interestNear` (512) | Entities this close to a client, in its PVS, always get a new state |
| `events` | 0 to 1024 | `sv_interestEvents` (13) | The first event `eType` (the game's `ET_EVENTS`): entities of this type and up always get a new state |
| `weights` | 1 to 1000 each, up to 32, separated by commas | `sv_interestWeights` | The priority weight of each `eType` from 0 up; the last applies to every later type |

Example: `trap_SetRelevance_KQ( "interest", "budget=32 near=256 weights=2,16,2,8" )`.

Rules:

- **Only during `GAME_INIT`.** At any other time the call returns `qfalse`. Call it before spawning entities; every provider links entities the same way, so entities linked earlier in `GAME_INIT` are unaffected either way.
- **Refused calls change nothing.** An unknown provider, parameters for `bsp` or `everyone`, an unknown, repeated, malformed or out-of-range `interest` parameter: `qfalse`, and the provider in use (and any earlier choice in the same `GAME_INIT`) stays. A successful call replaces an earlier one.
- **The choice lasts until the module shuts down**: a map change, the server stopping, or `map_restart`. `map_restart` shuts the module down and runs `GAME_INIT` again, so a game that wants its provider after a restart calls again there; without a call, the provider `sv_relevance` chose at map load comes back. The cvar itself is never changed.
- **The game's own visibility calls stay on BSP** whatever the provider: `trap_InPVS`, `trap_InPVSIgnorePortals`, `trap_AreasConnected` and `trap_AdjustAreaPortalState` (decision 4 on #42). So do traces and entity clipping: a provider never changes which entities are linked.
- Prints a warning to the server console when refusing (except for a NULL `provider`, refused silently), and `Network relevance: <provider>, chosen by the game` when accepted, with the parameters as the engine read them.
- Spaces and tabs around and between `interest` parameters are ignored.
