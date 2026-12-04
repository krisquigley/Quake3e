# Client game API (`cgame`)

- Header: `code/cgame/cg_public.h` (`cgameImport_t`, `cgameExport_t`), version constant `CGAME_IMPORT_API_VERSION 4` (not checked at run time).
- Handler: `CL_CgameSystemCalls` in `code/client/cl_cgame.c`. Native modules enter through `CL_DllSyscall` (10 slots).
- Renderer calls go through the `re` function table (`code/renderercommon/tr_public.h`), so their exact behaviour depends on the loaded renderer (`renderer` or `renderervk`). Sound calls go through `S_*` in `code/client/snd_main.c` to the active sound backend.

Notation is explained in [README.md](README.md#argument-conventions-in-the-handlers). "Checked" means the handler bounds-checks that buffer. Errors are `ERR_DROP` (disconnect to the menu) unless marked `ERR_FATAL`.

Unlike the server game, the cgame has no syscall budget.

## Exports

Calls the engine makes into `vmMain`. Arguments are `int`.

| # | Name | Arguments | Return used | Called from | When |
|---|---|---|---|---|---|
| 0 | `CG_INIT` | `serverMessageNum`, `serverCommandSequence`, `clientNum` | No | `CL_InitCGame` (`cl_cgame.c`) | After the gamestate arrives and on `vid_restart`. `serverCommandSequence` is `clc.lastExecutedServerCommand`, so commands sent just before the gamestate aren't lost. Afterwards cheat cvars are reset unless playing a demo or on a cheat server, and the renderer ends registration. |
| 1 | `CG_SHUTDOWN` | none | No | `CL_ShutdownCGame` | Before unload. Leaked file handles are closed and reported afterwards. |
| 2 | `CG_CONSOLE_COMMAND` | none | Yes: non-zero if handled | `CL_GameCommand` | For a console command the client doesn't know. Read it with `CG_ARGC`/`CG_ARGV`. The nested command buffer position is reset afterwards (see `CG_SENDCONSOLECOMMAND`). |
| 3 | `CG_DRAW_ACTIVE_FRAME` | `serverTime`, `stereoFrame`, `demoPlayback` | No | `CL_CGameRendering`, from `SCR_DrawScreenField` (`cl_scrn.c`) | Every rendered frame while loading, primed or active |
| 4 | `CG_CROSSHAIR_PLAYER` | none | Yes: client number or -1 | `cl_console.c` | Chat to the player under the crosshair |
| 5 | `CG_LAST_ATTACKER` | none | Yes: client number or -1 | `cl_console.c` | Chat to the last attacker |
| 6 | `CG_KEY_EVENT` | `key`, `down` | No | `cl_keys.c` | Key presses and releases while `KEYCATCH_CGAME` is set (and neither console nor UI has the keys) |
| 7 | `CG_MOUSE_EVENT` | `dx`, `dy` | No | `CL_MouseEvent` (`cl_input.c`) | Mouse movement while `KEYCATCH_CGAME` is set and the UI doesn't have it |
| 8 | `CG_EVENT_HANDLING` | `type` (`CGAME_EVENT_*`) | No | `cl_keys.c` | Escape pressed while `KEYCATCH_CGAME` is set: the engine clears the catcher and sends `CGAME_EVENT_NONE` |

## Syscalls (0–89)

| # | Name | Arguments | Returns | Behaviour and quirks |
|---|---|---|---|---|
| 0 | `CG_PRINT` | `const char *text` | 0 | `Com_Printf( "%s", text )` |
| 1 | `CG_ERROR` | `const char *text` | does not return | `Com_Error( ERR_DROP, "%s", text )` |
| 2 | `CG_MILLISECONDS` | none | `int` ms | `Sys_Milliseconds()`, real time |
| 3 | `CG_CVAR_REGISTER` | `vmCvar_t *vmCvar` (may be NULL), `const char *name`, `const char *defaultValue`, `int flags` | 0 | `Cvar_Register`, same rules as `G_CVAR_REGISTER` in [game.md](game.md) |
| 4 | `CG_CVAR_UPDATE` | `vmCvar_t *vmCvar` | 0 | `Cvar_Update`; `ERR_DROP` on a bad handle; private cvars skipped for QVMs |
| 5 | `CG_CVAR_SET` | `const char *name`, `const char *value` | 0 | `Cvar_SetSafe`: refused for `PROTECTED`/`PRIVATE` cvars, otherwise forced (bypasses `ROM`, `INIT`, `CHEAT`, `LATCH`) |
| 6 | `CG_CVAR_VARIABLESTRINGBUFFER` | `const char *name`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Empty string for missing or `PRIVATE` cvars, for native modules too (the handler passes `CVAR_PRIVATE`, not the module's private flag). |
| 7 | `CG_ARGC` | none | `int` | `Cmd_Argc()` |
| 8 | `CG_ARGV` | `int n`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Empty for out-of-range `n`. |
| 9 | `CG_ARGS` | `char *buf`, `int size` | 0 | Checked (`buf`, `size`). All arguments from 1 on, joined. |
| 10 | `CG_FS_FOPENFILE` | `const char *qpath`, `fileHandle_t *f`, `fsMode_t mode` | `int` | `FS_VM_OpenFile`, handle owned by the cgame. Same rules as `G_FS_FOPEN_FILE`. |
| 11 | `CG_FS_READ` | `void *buf`, `int len`, `fileHandle_t f` | 0 | Checked (`buf`, `len`). `FS_VM_ReadFile`. Quirk: always returns 0, unlike the game call which returns the byte count. |
| 12 | `CG_FS_WRITE` | `const void *buf`, `int len`, `fileHandle_t f` | 0 | Checked (`buf`, `len`). Ignored for bad or foreign handles. |
| 13 | `CG_FS_FCLOSEFILE` | `fileHandle_t f` | 0 | Ignored for bad or foreign handles |
| 14 | `CG_SENDCONSOLECOMMAND` | `const char *text` | 0 | `Cbuf_NestedAdd`: inserts the text into the command buffer after the command currently running (keeping several calls from one cgame call in order) and appends `\n` if the text has no trailing `\n` or `;`. Overflow prints a warning and drops the text. |
| 15 | `CG_ADDCOMMAND` | `const char *name` | 0 | Registers a console command with no engine function; when typed it goes to `CG_CONSOLE_COMMAND` |
| 16 | `CG_SENDCLIENTCOMMAND` | `const char *text` | 0 | `CL_AddReliableCommand`: queued as a reliable client command. Ignored when not connected; `ERR_DROP` "Client command overflow" if too many are unacknowledged. |
| 17 | `CG_UPDATESCREEN` | none | 0 | `SCR_UpdateScreen`: draws a frame during long loads. Doesn't pump events. |
| 18 | `CG_CM_LOADMAP` | `const char *mapname` | 0 | Loads the collision map on the client (`CM_LoadMap` with `clientload` 1) |
| 19 | `CG_CM_NUMINLINEMODELS` | none | `int` | `CM_NumInlineModels` |
| 20 | `CG_CM_INLINEMODEL` | `int index` | `clipHandle_t` | `ERR_DROP` "CM_InlineModel: bad number" if out of range |
| 21 | `CG_CM_LOADMODEL` | — | — | **Not implemented.** In the enum but not in the handler; calling it is `ERR_DROP` "Bad cgame system trap: 21". |
| 22 | `CG_CM_TEMPBOXMODEL` | `const vec3_t mins`, `const vec3_t maxs` | `clipHandle_t` | Temporary box clip model |
| 23 | `CG_CM_POINTCONTENTS` | `const vec3_t point`, `clipHandle_t model` | `int` | `CM_PointContents` |
| 24 | `CG_CM_TRANSFORMEDPOINTCONTENTS` | `const vec3_t point`, `clipHandle_t model`, `const vec3_t origin`, `const vec3_t angles` | `int` | `CM_TransformedPointContents` |
| 25 | `CG_CM_BOXTRACE` | `trace_t *results`, `const vec3_t start`, `const vec3_t end`, `const vec3_t mins`, `const vec3_t maxs`, `clipHandle_t model`, `int brushmask` | 0 | `CM_BoxTrace`. Note the order: `start`, `end`, then `mins`, `maxs` (the server's `G_TRACE` puts `mins`/`maxs` before `end`). Must match the server bit for bit for prediction to work. |
| 26 | `CG_CM_TRANSFORMEDBOXTRACE` | as 25, then `const vec3_t origin`, `const vec3_t angles` | 0 | `CM_TransformedBoxTrace` (9 arguments) |
| 27 | `CG_CM_MARKFRAGMENTS` | `int numPoints`, `const vec3_t *points`, `const vec3_t projection`, `int maxPoints`, `vec3_t pointBuffer`, `int maxFragments`, `markFragment_t *fragmentBuffer` | `int` fragment count | Checked: `points` (`numPoints` × `vec3_t`), `pointBuffer` (`maxPoints` × `vec3_t`), `fragmentBuffer` (`maxFragments` × `markFragment_t`). `re.MarkFragments`. |
| 28 | `CG_S_STARTSOUND` | `vec3_t origin` (may be NULL), `int entnum`, `int entchannel`, `sfxHandle_t sfx` | 0 | `S_StartSound`. With NULL `origin`, an `entnum` outside 0–1023 is `ERR_DROP` (in the DMA backend). |
| 29 | `CG_S_STARTLOCALSOUND` | `sfxHandle_t sfx`, `int channelNum` | 0 | `S_StartLocalSound` |
| 30 | `CG_S_CLEARLOOPINGSOUNDS` | `qboolean killall` | 0 | `S_ClearLoopingSounds` |
| 31 | `CG_S_ADDLOOPINGSOUND` | `int entnum`, `const vec3_t origin`, `const vec3_t velocity`, `sfxHandle_t sfx` | 0 | `S_AddLoopingSound`. `ERR_DROP` for a bad `entnum` or a zero-length sound. |
| 32 | `CG_S_UPDATEENTITYPOSITION` | `int entnum`, `const vec3_t origin` | 0 | `ERR_DROP` for a bad `entnum` |
| 33 | `CG_S_RESPATIALIZE` | `int entnum`, `const vec3_t origin`, `vec3_t axis[3]`, `int inwater` | 0 | Sets the listener. `ERR_DROP` for a bad `entnum`. |
| 34 | `CG_S_REGISTERSOUND` | `const char *name`, `qboolean compressed` | `sfxHandle_t` | 0 (with a "NULL sound" print) for an empty name |
| 35 | `CG_S_STARTBACKGROUNDTRACK` | `const char *intro`, `const char *loop` | 0 | Music |
| 36 | `CG_R_LOADWORLDMAP` | `const char *name` | 0 | `re.LoadWorld` |
| 37 | `CG_R_REGISTERMODEL` | `const char *name` | `qhandle_t` | `re.RegisterModel` |
| 38 | `CG_R_REGISTERSKIN` | `const char *name` | `qhandle_t` | `re.RegisterSkin` |
| 39 | `CG_R_REGISTERSHADER` | `const char *name` | `qhandle_t` | `re.RegisterShader` |
| 40 | `CG_R_CLEARSCENE` | none | 0 | `re.ClearScene` |
| 41 | `CG_R_ADDREFENTITYTOSCENE` | `const refEntity_t *ent` | 0 | `re.AddRefEntityToScene( ent, qfalse )`: `shaderTime` is float seconds. The OpenGL renderer drops entities past `MAX_REFENTITIES` or with a NaN origin and drops the connection on a bad `reType`. |
| 42 | `CG_R_ADDPOLYTOSCENE` | `qhandle_t shader`, `int numVerts`, `const polyVert_t *verts` | 0 | `re.AddPolyToScene` with one poly |
| 43 | `CG_R_ADDLIGHTTOSCENE` | `const vec3_t org`, `float intensity`, `float r`, `float g`, `float b` | 0 | `re.AddLightToScene` |
| 44 | `CG_R_RENDERSCENE` | `const refdef_t *fd` | 0 | `re.RenderScene` |
| 45 | `CG_R_SETCOLOR` | `const float *rgba` (NULL = white) | 0 | `re.SetColor` |
| 46 | `CG_R_DRAWSTRETCHPIC` | `float x, y, w, h, s1, t1, s2, t2`, `qhandle_t shader` | 0 | `re.DrawStretchPic` (9 arguments) |
| 47 | `CG_R_MODELBOUNDS` | `clipHandle_t model`, `vec3_t mins`, `vec3_t maxs` | 0 | `re.ModelBounds` |
| 48 | `CG_R_LERPTAG` | `orientation_t *tag`, `clipHandle_t model`, `int startFrame`, `int endFrame`, `float frac`, `const char *tagName` | `int` | `re.LerpTag`; returns whether the tag was found |
| 49 | `CG_GETGLCONFIG` | `glconfig_t *config` | 0 | Checked (`config`, `sizeof(glconfig_t)`). Copies the client's cached `cls.glconfig` (the UI call reads the renderer directly). |
| 50 | `CG_GETGAMESTATE` | `gameState_t *gs` | 0 | Checked (`gs`, `sizeof(gameState_t)`). Copies all configstrings. |
| 51 | `CG_GETCURRENTSNAPSHOTNUMBER` | `int *snapshotNumber`, `int *serverTime` | 0 | Latest snapshot's message number and server time |
| 52 | `CG_GETSNAPSHOT` | `int snapshotNumber`, `snapshot_t *snap` | `qboolean` | `ERR_DROP` if asking for a snapshot newer than the latest. `qfalse` if it has fallen out of the `PACKET_BACKUP` ring, is invalid, or its entities were overwritten. Entities past `MAX_ENTITIES_IN_SNAPSHOT` (256) are dropped with a developer message. |
| 53 | `CG_GETSERVERCOMMAND` | `int serverCommandNumber` | `qboolean` | Tokenises the reliable server command for `CG_ARGV`. `ERR_DROP` if the command was cycled out (except in demos, where it returns `qfalse`) or not received yet. The engine handles some commands first: `disconnect` (drops with the reason), `bcs0`/`bcs1` (accumulate a big configstring; return `qfalse`), `bcs2` (finishes it and continues as `cs`), `cs` (updates the gamestate, then returns `qtrue`), `map_restart` (clears notify lines and stored usercmds), `clientLevelShot` (ignored unless the server is local). Commands marked as ignored return `qfalse`. |
| 54 | `CG_GETCURRENTCMDNUMBER` | none | `int` | Latest usercmd number |
| 55 | `CG_GETUSERCMD` | `int cmdNumber`, `usercmd_t *ucmd` | `qboolean` | `ERR_DROP` if `cmdNumber` is in the future; `qfalse` if older than `CMD_BACKUP` |
| 56 | `CG_SETUSERCMDVALUE` | `int userCmdValue`, `float sensitivityScale` | 0 | Value copied into every following usercmd's `weapon` field, and a mouse sensitivity multiplier |
| 57 | `CG_R_REGISTERSHADERNOMIP` | `const char *name` | `qhandle_t` | `re.RegisterShaderNoMip` |
| 58 | `CG_MEMORY_REMAINING` | none | `int` | `Hunk_MemoryRemaining` |
| 59 | `CG_R_REGISTERFONT` | `const char *fontName`, `int pointSize`, `fontInfo_t *font` | 0 | `re.RegisterFont`. `font` isn't bounds-checked. |
| 60 | `CG_KEY_ISDOWN` | `int keynum` | `qboolean` | `qfalse` for out-of-range keys |
| 61 | `CG_KEY_GETCATCHER` | none | `int` | Current `KEYCATCH_*` bits |
| 62 | `CG_KEY_SETCATCHER` | `int catcher` | 0 | Sets the catcher but always keeps `KEYCATCH_CONSOLE` as it was, so the cgame can't close the console |
| 63 | `CG_KEY_GETKEY` | `const char *binding` | `int` keynum, or -1 | First key whose binding matches (case-insensitive) |
| 64 | `CG_PC_ADD_GLOBAL_DEFINE` | `const char *define` | `int` | Botlib precompiler |
| 65 | `CG_PC_LOAD_SOURCE` | `const char *filename` | `int` handle | Botlib precompiler |
| 66 | `CG_PC_FREE_SOURCE` | `int handle` | `int` | Botlib precompiler |
| 67 | `CG_PC_READ_TOKEN` | `int handle`, `pc_token_t *token` | `int` | Botlib precompiler. Not bounds-checked here (the game version is). |
| 68 | `CG_PC_SOURCE_FILE_AND_LINE` | `int handle`, `char *filename`, `int *line` | `int` | Botlib precompiler |
| 69 | `CG_S_STOPBACKGROUNDTRACK` | none | 0 | |
| 70 | `CG_REAL_TIME` | `qtime_t *qtime` (may be NULL) | `int` Unix time | `Com_RealTime` |
| 71 | `CG_SNAPVECTOR` | `float *v` | 0 | Rounds to nearest integer in place |
| 72 | `CG_REMOVECOMMAND` | `const char *name` | 0 | `Cmd_RemoveCommandSafe`: no-op if missing; `ERR_DROP` if the name is an engine command |
| 73 | `CG_R_LIGHTFORPOINT` | `vec3_t point`, `vec3_t ambient`, `vec3_t directed`, `vec3_t dir` | `int` | `re.LightForPoint`; returns whether the world has light grid data there |
| 74 | `CG_CIN_PLAYCINEMATIC` | `const char *name`, `int x`, `int y`, `int w`, `int h`, `int bits` | `int` handle, or -1 | `CIN_PlayCinematic` |
| 75 | `CG_CIN_STOPCINEMATIC` | `int handle` | `e_status` | `FMV_EOF` for a bad handle |
| 76 | `CG_CIN_RUNCINEMATIC` | `int handle` | `e_status` | Advances the video; `FMV_EOF` for a bad handle |
| 77 | `CG_CIN_DRAWCINEMATIC` | `int handle` | 0 | |
| 78 | `CG_CIN_SETEXTENTS` | `int handle`, `int x`, `int y`, `int w`, `int h` | 0 | |
| 79 | `CG_R_REMAP_SHADER` | `const char *oldShader`, `const char *newShader`, `const char *timeOffset` | 0 | `re.RemapShader` |
| 80 | `CG_S_ADDREALLOOPINGSOUND` | `int entnum`, `const vec3_t origin`, `const vec3_t velocity`, `sfxHandle_t sfx` | 0 | `S_AddRealLoopingSound`. `ERR_DROP` for a bad `entnum` or a zero-length sound. |
| 81 | `CG_S_STOPLOOPINGSOUND` | `int entnum` | 0 | `ERR_DROP` for a bad `entnum` |
| 82 | `CG_CM_TEMPCAPSULEMODEL` | `const vec3_t mins`, `const vec3_t maxs` | `clipHandle_t` | As 22 with a capsule |
| 83 | `CG_CM_CAPSULETRACE` | as 25 | 0 | As 25 with a capsule |
| 84 | `CG_CM_TRANSFORMEDCAPSULETRACE` | as 26 | 0 | As 26 with a capsule |
| 85 | `CG_R_ADDADDITIVELIGHTTOSCENE` | `const vec3_t org`, `float intensity`, `float r`, `float g`, `float b` | 0 | `re.AddAdditiveLightToScene` |
| 86 | `CG_GET_ENTITY_TOKEN` | `char *buf`, `int size` | `qboolean` | Checked (`buf`, `size`). `re.GetEntityToken`: the renderer's own parser over the world's entity string. |
| 87 | `CG_R_ADDPOLYSTOSCENE` | `qhandle_t shader`, `int numVerts`, `const polyVert_t *verts`, `int numPolys` | 0 | `re.AddPolyToScene` with several polys |
| 88 | `CG_R_INPVS` | `const vec3_t p1`, `const vec3_t p2` | `qboolean` | `re.inPVS`: the renderer's own PVS |
| 89 | `CG_FS_SEEK` | `fileHandle_t f`, `long offset`, `fsOrigin_t origin` | `int` | -1 for a bad or foreign handle |

`CG_LOADCAMERA`, `CG_STARTCAMERA` and `CG_GETCAMERAINFO` are commented out in both the enum and the handler and have no numbers.

## Shared traps (100–106)

See [README.md](README.md#shared-traps-100106).

## Maths (107–111)

| # | Name | Arguments | Returns | Behaviour |
|---|---|---|---|---|
| 107 | `CG_FLOOR` | `float x` | float bits | `floor`. May be inlined by the x86 JIT. |
| 108 | `CG_CEIL` | `float x` | float bits | `ceil`. May be inlined by the x86 JIT. |
| 109 | `CG_TESTPRINTINT` | `char *buf`, `int n` | `int` length | `sprintf`, not bounds-checked |
| 110 | `CG_TESTPRINTFLOAT` | `char *buf`, `float f` | `int` length | `sprintf`, not bounds-checked |
| 111 | `CG_ACOS` | `float x` | float bits | `Q_acos`: `acos` with the result capped at π. The input is not clamped, so values outside −1…1 give NaN. |

## Extensions (112–117, 700, 1000–1002)

Numbers 112–117 are implicit: they follow `CG_ACOS` in the enum. Discover them with `trap_GetValue` rather than hard-coding.

| # | Name | GetValue key | Arguments | Returns | Behaviour |
|---|---|---|---|---|---|
| 112 | `CG_R_ADDREFENTITYTOSCENE2` | `trap_R_AddRefEntityToScene2` | `const refEntity_t *ent` | 0 | `re.AddRefEntityToScene( ent, qtrue )`: the renderer reads `ent->shaderTime` as integer milliseconds (`shaderTime.i * 0.001`) instead of float seconds, which avoids float precision loss late in long maps |
| 113 | `CG_R_FORCEFIXEDDLIGHTS` | `trap_R_ForceFixedDLights` | none | 0 | Creates `r_dlightMode` (default 1) if needed and restricts it to 1–2, so the legacy dlight mode 0 can't be used. The engine restores the 0–2 range (and a 0 the clamp raised to 1) when the cgame shuts down. |
| 114 | `CG_R_ADDLINEARLIGHTTOSCENE` | `trap_R_AddLinearLightToScene_Q3E` (only advertised if the renderer has it) | `const vec3_t start`, `const vec3_t end`, `float intensity`, `float r`, `float g`, `float b` | 0 | `re.AddLinearLightToScene`: a dynamic light along a line segment. Ignored if the renderer doesn't provide it. |
| 115 | `CG_IS_RECORDING_DEMO` | `trap_IsRecordingDemo` | none | `qboolean` | Whether the client is recording a demo |
| 116 | `CG_CVAR_SETDESCRIPTION` | `trap_Cvar_SetDescription_Q3E` | `const char *name`, `const char *description` | 0 | `Cvar_SetDescription2`; ignored if the cvar is missing or the description is NULL, empty or too long (1024+) |
| 117 | `CG_KEY_CAPSLOCK_ON` | `trap_Key_CapsLockOn_Q3E` | none | `qboolean` | Caps Lock state from the input backend |
| 700 | `CG_TRAP_GETVALUE` | — | `char *value`, `int size`, `const char *key` | `qboolean` | Checked (`value`, `size`). `CL_GetValue`; see [README.md](README.md#extension-discovery-trap_getvalue). |
| 1000 | `CG_DETERMINISTIC_MATH` | `trap_DeterministicMath_KQ` | `int enable` | `qboolean`, the previous setting | Opt-in to bit-identical maths on every platform for `TRAP_SIN`, `TRAP_COS`, `TRAP_ATAN2`, `TRAP_SQRT` and `CG_ACOS`. Off by default and whenever the module is loaded or unloaded; also on while `com_deterministic` is set. Sin and cos return NaN beyond ±1.6e6 radians. Explicitly numbered. |
| 1001 | `CG_PHYSICS_BATCH` | `trap_PhysicsBatch_KQ` (only advertised when the engine is built with physics, `USE_JOLT`) | `const void *cmds`, `int cmdBytes`, `void *results`, `int resultBytes` | `int`, the number of commands run | Checked (`cmds`, `results`). Runs a buffer of physics commands, in order, against this module's own Jolt world and writes one result record per command. Stops before a command whose result would not fit. The world is created on first use and destroyed when the module unloads, along with its 64 save slots. A malformed command (bad size, unknown op, bad slot) stops the module with `ERR_DROP`. The wire format is `code/physics/phys_batch.h`; `code/game/bg_physics.c` has a builder and a self test. Explicitly numbered. |
| 1002 | `CG_SKELETON_BATCH` | `trap_SkeletonBatch_KQ`; `trap_SkeletonBatch_KQ_version` gives the wire format's version (`SB_VERSION`, 1) | `const void *cmds`, `int cmdBytes`, `void *results`, `int resultBytes` | `int`, the number of commands run | Checked (`cmds`, `results`). Skeletons and animation poses from IQM models, the same in game and cgame (#47). Runs a buffer of commands in order (register a model, look up a joint, read an animation, pose joints in world space) and writes one result record per command. Stops before a command whose result would not fit. Each module has its own list of up to 64 models, freed when it unloads; poses keep no engine state. A malformed command (bad size, unknown op, bad model handle, joint or animation out of range, too many layers or joints) stops the module with `ERR_DROP`. The wire format is `code/skeleton/skel_batch.h`; `code/game/bg_skeleton.c` has a builder and a self test (`skeltest`, `cg_skeltest`). Explicitly numbered. |
