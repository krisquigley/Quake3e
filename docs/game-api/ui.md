# User interface API (`ui`)

- Header: `code/ui/ui_public.h` (`uiImport_t`, `uiExport_t`), version constant `UI_API_VERSION 6`.
- Handler: `CL_UISystemCalls` in `code/client/cl_ui.c`. Native modules enter through `UI_DllSyscall` (10 slots).
- The UI is the only module with a version handshake: `CL_InitUI` calls `UI_GETAPIVERSION` and accepts 6 or 4 (`UI_OLD_API_VERSION`). Any other value frees the module and raises `ERR_DROP` "User Interface is version N, expected 6". Version 4 gets no translation layer; it uses the same syscall numbers.
- On a pure server the UI is forced to load as a QVM. If that fails and the server asked for a game switch, the engine temporarily allows every pak and tries again.

Notation is explained in [README.md](README.md#argument-conventions-in-the-handlers). "Checked" means the handler bounds-checks that buffer. Errors are `ERR_DROP` unless marked `ERR_FATAL`. The UI has no syscall budget.

Server lists below take a `source` (`AS_LOCAL`, `AS_MPLAYER`, `AS_GLOBAL`, `AS_FAVORITES`); `AS_MPLAYER` and `AS_GLOBAL` share the global list. An unknown `source` or out-of-range index generally returns 0, -1, `qfalse` or an empty string rather than an error.

## Exports

Calls the engine makes into `vmMain`. Arguments are `int`.

| # | Name | Arguments | Return used | Called from | When |
|---|---|---|---|---|---|
| 0 | `UI_GETAPIVERSION` | none | Yes: must be 6 or 4 | `CL_InitUI` | Right after loading |
| 1 | `UI_INIT` | `inGameLoad` | No | `CL_InitUI` | `inGameLoad` is 1 while connecting (`CA_AUTHORIZING` up to but not including `CA_ACTIVE`) |
| 2 | `UI_SHUTDOWN` | none | No | `CL_ShutdownUI` | Before unload; leaked file handles are then closed and reported |
| 3 | `UI_KEY_EVENT` | `key`, `down` | No | `cl_keys.c` | Key events while `KEYCATCH_UI` is set. Character input arrives as `key | K_CHAR_FLAG` with `down` 1. |
| 4 | `UI_MOUSE_EVENT` | `dx`, `dy` | No | `CL_MouseEvent` (`cl_input.c`) | Mouse movement while `KEYCATCH_UI` is set (takes priority over the cgame) |
| 5 | `UI_REFRESH` | `realtime` | No | `SCR_DrawScreenField` (`cl_scrn.c`) | Each frame while the UI has key focus, and while connecting or loading |
| 6 | `UI_IS_FULLSCREEN` | none | Yes | `SCR_DrawScreenField` | Each frame; if true the engine skips drawing the game underneath |
| 7 | `UI_SET_ACTIVE_MENU` | `uiMenuCommand_t menu` | No | `cl_main.c`, `cl_keys.c`, `cl_scrn.c`, `cl_cin.c` | Open or close menus: `UIMENU_MAIN` when disconnected, `UIMENU_INGAME` on Escape in game, `UIMENU_NONE` to close, `UIMENU_NEED_CD` from the CD key check |
| 8 | `UI_CONSOLE_COMMAND` | `realtime` | Yes: non-zero if handled | `UI_GameCommand` | For console commands the client and cgame don't handle |
| 9 | `UI_DRAW_CONNECT_SCREEN` | `overlay` | No | `SCR_DrawScreenField` | While connecting (`overlay` 0) or loading (`overlay` 1, drawn over the cgame) |
| 10 | `UI_HASUNIQUECDKEY` | none | Yes | `UI_usesUniqueCDKey` | Not in `STANDALONE` builds. Decides whether a mod keeps its own CD key. |

## Syscalls (0–87)

| # | Name | Arguments | Returns | Behaviour and quirks |
|---|---|---|---|---|
| 0 | `UI_ERROR` | `const char *text` | does not return | `Com_Error( ERR_DROP, "%s", text )`. Note that 0 is `ERROR` and 1 is `PRINT` here, the reverse of game and cgame. |
| 1 | `UI_PRINT` | `const char *text` | 0 | `Com_Printf( "%s", text )` |
| 2 | `UI_MILLISECONDS` | none | `int` ms | `Sys_Milliseconds()` |
| 3 | `UI_CVAR_SET` | `const char *name`, `const char *value` | 0 | `Cvar_SetSafe`: refused for `PROTECTED`/`PRIVATE`, otherwise forced |
| 4 | `UI_CVAR_VARIABLEVALUE` | `const char *name` | float bits | `Cvar_VariableValue`; 0 if missing. No `PRIVATE` filter. |
| 5 | `UI_CVAR_VARIABLESTRINGBUFFER` | `const char *name`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Empty for missing or `PRIVATE` cvars (native modules included). |
| 6 | `UI_CVAR_SETVALUE` | `const char *name`, `float value` | 0 | Formats as `%i` if integral, else `%f`, then as `UI_CVAR_SET` |
| 7 | `UI_CVAR_RESET` | `const char *name` | 0 | `Cvar_Reset`: back to the default, without force, so `ROM` and `INIT` cvars (and `CHEAT`/`DEVELOPER` ones unless those modes are on) aren't reset, and `LATCH` cvars are latched. Quirk: there is no `PROTECTED`/`PRIVATE` check, unlike `UI_CVAR_SET`, so the UI can reset a protected cvar to its default. |
| 8 | `UI_CVAR_CREATE` | `const char *name`, `const char *defaultValue`, `int flags` | 0 | `Cvar_Register` with no `vmCvar_t`; same flag rules as `G_CVAR_REGISTER` |
| 9 | `UI_CVAR_INFOSTRINGBUFFER` | `int bit`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Info string of all cvars with flag `bit` (for example `CVAR_SERVERINFO`). |
| 10 | `UI_ARGC` | none | `int` | `Cmd_Argc()` |
| 11 | `UI_ARGV` | `int n`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`) |
| 12 | `UI_CMD_EXECUTETEXT` | `int exec_when`, `const char *text` | 0 | `Cbuf_ExecuteText`. Quirk: `EXEC_NOW` with text starting `snd_restart`, `vid_restart` or `disconnect`, or exactly `quit`, is turned into `EXEC_INSERT` with a warning, because running them inside the UI call would unload the UI under itself. Bad `exec_when` is `ERR_FATAL`. |
| 13 | `UI_FS_FOPENFILE` | `const char *qpath`, `fileHandle_t *f`, `fsMode_t mode` | `int` | `FS_VM_OpenFile`, handle owned by the UI. Same rules as `G_FS_FOPEN_FILE`. |
| 14 | `UI_FS_READ` | `void *buf`, `int len`, `fileHandle_t f` | 0 | Checked (`buf`, `len`). Always returns 0. |
| 15 | `UI_FS_WRITE` | `const void *buf`, `int len`, `fileHandle_t f` | 0 | Checked (`buf`, `len`) |
| 16 | `UI_FS_FCLOSEFILE` | `fileHandle_t f` | 0 | Ignored for bad or foreign handles |
| 17 | `UI_FS_GETFILELIST` | `const char *path`, `const char *ext`, `char *buf`, `int size` | `int` count | Checked (`buf`, `size`). As `G_FS_GETFILELIST`; `$modlist` lists mods. |
| 18 | `UI_R_REGISTERMODEL` | `const char *name` | `qhandle_t` | `re.RegisterModel` |
| 19 | `UI_R_REGISTERSKIN` | `const char *name` | `qhandle_t` | `re.RegisterSkin` |
| 20 | `UI_R_REGISTERSHADERNOMIP` | `const char *name` | `qhandle_t` | `re.RegisterShaderNoMip` |
| 21 | `UI_R_CLEARSCENE` | none | 0 | `re.ClearScene` |
| 22 | `UI_R_ADDREFENTITYTOSCENE` | `const refEntity_t *ent` | 0 | `re.AddRefEntityToScene( ent, qfalse )` |
| 23 | `UI_R_ADDPOLYTOSCENE` | `qhandle_t shader`, `int numVerts`, `const polyVert_t *verts` | 0 | One poly |
| 24 | `UI_R_ADDLIGHTTOSCENE` | `const vec3_t org`, `float intensity`, `float r`, `float g`, `float b` | 0 | `re.AddLightToScene` |
| 25 | `UI_R_RENDERSCENE` | `const refdef_t *fd` | 0 | `re.RenderScene` |
| 26 | `UI_R_SETCOLOR` | `const float *rgba` (NULL = white) | 0 | `re.SetColor` |
| 27 | `UI_R_DRAWSTRETCHPIC` | `float x, y, w, h, s1, t1, s2, t2`, `qhandle_t shader` | 0 | `re.DrawStretchPic` (9 arguments) |
| 28 | `UI_UPDATESCREEN` | none | 0 | `SCR_UpdateScreen` |
| 29 | `UI_CM_LERPTAG` | `orientation_t *tag`, `clipHandle_t model`, `int startFrame`, `int endFrame`, `float frac`, `const char *tagName` | 0 | `re.LerpTag`. Quirk: the result is discarded and the call always returns 0 (the cgame version returns it). |
| 30 | `UI_CM_LOADMODEL` | — | — | **Not implemented.** In the enum but not in the handler; calling it is `ERR_DROP` "Bad UI system trap: 30". |
| 31 | `UI_S_REGISTERSOUND` | `const char *name`, `qboolean compressed` | `sfxHandle_t` | 0 for an empty name |
| 32 | `UI_S_STARTLOCALSOUND` | `sfxHandle_t sfx`, `int channelNum` | 0 | |
| 33 | `UI_KEY_KEYNUMTOSTRINGBUF` | `int keynum`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Key name. |
| 34 | `UI_KEY_GETBINDINGBUF` | `int keynum`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Binding text, empty if none. |
| 35 | `UI_KEY_SETBINDING` | `int keynum`, `const char *command` | 0 | Ignored for out-of-range keys; marks the config to be saved |
| 36 | `UI_KEY_ISDOWN` | `int keynum` | `qboolean` | `qfalse` for out-of-range keys |
| 37 | `UI_KEY_GETOVERSTRIKEMODE` | none | `qboolean` | |
| 38 | `UI_KEY_SETOVERSTRIKEMODE` | `qboolean state` | 0 | |
| 39 | `UI_KEY_CLEARSTATES` | none | 0 | Releases all keys |
| 40 | `UI_KEY_GETCATCHER` | none | `int` | Current `KEYCATCH_*` bits |
| 41 | `UI_KEY_SETCATCHER` | `int catcher` | 0 | Keeps `KEYCATCH_CONSOLE` as it was, so the UI can't close the console |
| 42 | `UI_GETCLIPBOARDDATA` | `char *buf`, `int size` | 0 | Checked (`buf`, `size`). System clipboard text, empty if none. |
| 43 | `UI_GETGLCONFIG` | `glconfig_t *config` | 0 | Checked (`config`, `sizeof(glconfig_t)`). Copies `re.GetConfig()` (the cgame call copies the client's cached copy). |
| 44 | `UI_GETCLIENTSTATE` | `uiClientState_t *state` | 0 | Checked (`state`, `sizeof(uiClientState_t)`). Connection state, connect packet count, server name, update info, server message and client number. |
| 45 | `UI_GETCONFIGSTRING` | `int index`, `char *buf`, `int size` | `qboolean` | Checked (`buf`, `size`). `qfalse` for an out-of-range index (buffer untouched) or an unset string (buffer emptied). |
| 46 | `UI_LAN_GETPINGQUEUECOUNT` | none | `int` | Pending pings |
| 47 | `UI_LAN_CLEARPING` | `int n` | 0 | |
| 48 | `UI_LAN_GETPING` | `int n`, `char *buf`, `int size`, `int *pingtime` | 0 | Checked (`buf`, `size`). Address and ping time of ping slot `n`. |
| 49 | `UI_LAN_GETPINGINFO` | `int n`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Info string of ping slot `n`. |
| 50 | `UI_CVAR_REGISTER` | `vmCvar_t *vmCvar`, `const char *name`, `const char *defaultValue`, `int flags` | 0 | `Cvar_Register`, as `G_CVAR_REGISTER` |
| 51 | `UI_CVAR_UPDATE` | `vmCvar_t *vmCvar` | 0 | `Cvar_Update` |
| 52 | `UI_MEMORY_REMAINING` | none | `int` | `Hunk_MemoryRemaining` |
| 53 | `UI_GET_CDKEY` | `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Copies 16 key characters plus a terminator (17 bytes, regardless of `size`). Uses the mod's own key when `UI_HASUNIQUECDKEY` is true and `fs_game` is set. Empty in `STANDALONE` builds. |
| 54 | `UI_SET_CDKEY` | `const char *key` | 0 | Stores 16 characters (main or mod key, as above) and marks the config to be saved. No-op in `STANDALONE` builds. |
| 55 | `UI_R_REGISTERFONT` | `const char *fontName`, `int pointSize`, `fontInfo_t *font` | 0 | `re.RegisterFont`. `font` isn't bounds-checked. |
| 56 | `UI_R_MODELBOUNDS` | `clipHandle_t model`, `vec3_t mins`, `vec3_t maxs` | 0 | `re.ModelBounds` |
| 57 | `UI_PC_ADD_GLOBAL_DEFINE` | `const char *define` | `int` | Botlib precompiler |
| 58 | `UI_PC_LOAD_SOURCE` | `const char *filename` | `int` handle | Botlib precompiler (menu scripts) |
| 59 | `UI_PC_FREE_SOURCE` | `int handle` | `int` | |
| 60 | `UI_PC_READ_TOKEN` | `int handle`, `pc_token_t *token` | `int` | Not bounds-checked here (the game version is) |
| 61 | `UI_PC_SOURCE_FILE_AND_LINE` | `int handle`, `char *filename`, `int *line` | `int` | |
| 62 | `UI_S_STOPBACKGROUNDTRACK` | none | 0 | |
| 63 | `UI_S_STARTBACKGROUNDTRACK` | `const char *intro`, `const char *loop` | 0 | |
| 64 | `UI_REAL_TIME` | `qtime_t *qtime` (may be NULL) | `int` Unix time | `Com_RealTime` |
| 65 | `UI_LAN_GETSERVERCOUNT` | `int source` | `int` | Servers in the list |
| 66 | `UI_LAN_GETSERVERADDRESSSTRING` | `int source`, `int n`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Address with port; empty if out of range. |
| 67 | `UI_LAN_GETSERVERINFO` | `int source`, `int n`, `char *buf`, `int size` | 0 | Checked (`buf`, `size`). Info string with `hostname`, `mapname`, `clients`, `sv_maxclients`, `ping`, `minping`, `maxping`, `game`, `gametype`, `nettype`, `addr`, `punkbuster`, `g_needpass`, `g_humanplayers`. |
| 68 | `UI_LAN_MARKSERVERVISIBLE` | `int source`, `int n`, `qboolean visible` | 0 | `n` -1 applies to the whole list |
| 69 | `UI_LAN_UPDATEVISIBLEPINGS` | `int source` | `qboolean` | `CL_UpdateVisiblePings_f`: queues pings for visible servers |
| 70 | `UI_LAN_RESETPINGS` | `int source` | 0 | Sets every ping in the list to -1 |
| 71 | `UI_LAN_LOADCACHEDSERVERS` | none | 0 | Reads `servercache.dat` from the home path; discards it if the stored size doesn't match this build's structures |
| 72 | `UI_LAN_SAVECACHEDSERVERS` | none | 0 | Writes `servercache.dat` |
| 73 | `UI_LAN_ADDSERVER` | `int source`, `const char *name`, `const char *address` | `int` | 1 added, 0 already present, -1 list full or bad source |
| 74 | `UI_LAN_REMOVESERVER` | `int source`, `const char *address` | 0 | |
| 75 | `UI_CIN_PLAYCINEMATIC` | `const char *name`, `int x`, `int y`, `int w`, `int h`, `int bits` | `int` handle, or -1 | |
| 76 | `UI_CIN_STOPCINEMATIC` | `int handle` | `e_status` | `FMV_EOF` for a bad handle |
| 77 | `UI_CIN_RUNCINEMATIC` | `int handle` | `e_status` | |
| 78 | `UI_CIN_DRAWCINEMATIC` | `int handle` | 0 | |
| 79 | `UI_CIN_SETEXTENTS` | `int handle`, `int x`, `int y`, `int w`, `int h` | 0 | |
| 80 | `UI_R_REMAP_SHADER` | `const char *oldShader`, `const char *newShader`, `const char *timeOffset` | 0 | `re.RemapShader` |
| 81 | `UI_VERIFY_CDKEY` | `const char *key`, `const char *checksum` (may be NULL) | `qboolean` | `Com_CDKeyValidate`; always `qtrue` in `STANDALONE` builds |
| 82 | `UI_LAN_SERVERSTATUS` | `const char *address`, `char *buf`, `int size` | `qboolean` | Checked (`buf`, `size`). Asynchronous: the first call sends `getstatus` and returns `qfalse`; later calls return `qtrue` with the reply once it arrives, resending after `cl_serverStatusResendTime`. A NULL `address` resets all requests. |
| 83 | `UI_LAN_GETSERVERPING` | `int source`, `int n` | `int` | -1 if out of range |
| 84 | `UI_LAN_SERVERISVISIBLE` | `int source`, `int n` | `qboolean` | |
| 85 | `UI_LAN_COMPARESERVERS` | `int source`, `int sortKey`, `int sortDir`, `int s1`, `int s2` | `int` | -1, 0 or 1 by `SORT_HOST`, `SORT_MAP`, `SORT_CLIENTS`, `SORT_GAME` or `SORT_PING`; reversed if `sortDir` is non-zero. `SORT_PUNKBUSTER` compares equal. |
| 86 | `UI_FS_SEEK` | `fileHandle_t f`, `long offset`, `fsOrigin_t origin` | `int` | -1 for a bad or foreign handle |
| 87 | `UI_SET_PBCLSTATUS` | (ignored) | 0 | Stub, PunkBuster isn't supported |

## Shared traps (100–106)

See [README.md](README.md#shared-traps-100106).

## Maths (107–108)

| # | Name | Arguments | Returns | Behaviour |
|---|---|---|---|---|
| 107 | `UI_FLOOR` | `float x` | float bits | `floor`. May be inlined by the x86 JIT. |
| 108 | `UI_CEIL` | `float x` | float bits | `ceil`. May be inlined by the x86 JIT. |

## Extensions (109–111, 700, 1000)

Numbers 109–111 are implicit: they follow `UI_CEIL` in the enum. They differ from the cgame numbers for the same features, so always discover them with `trap_GetValue`.

| # | Name | GetValue key | Arguments | Returns | Behaviour |
|---|---|---|---|---|---|
| 109 | `UI_R_ADDREFENTITYTOSCENE2` | `trap_R_AddRefEntityToScene2` | `const refEntity_t *ent` | 0 | `shaderTime` read as integer milliseconds; see [cgame.md](cgame.md#extensions-112117-700-1000) |
| 110 | `UI_R_ADDLINEARLIGHTTOSCENE` | `trap_R_AddLinearLightToScene_Q3E` (only advertised if the renderer has it) | `const vec3_t start`, `const vec3_t end`, `float intensity`, `float r`, `float g`, `float b` | 0 | Line-segment dynamic light. Calls through a NULL pointer if the renderer lacks it, so only call after a successful lookup. |
| 111 | `UI_CVAR_SETDESCRIPTION` | `trap_Cvar_SetDescription_Q3E` | `const char *name`, `const char *description` | 0 | `Cvar_SetDescription2` |
| 700 | `UI_TRAP_GETVALUE` | — | `char *value`, `int size`, `const char *key` | `qboolean` | Checked (`value`, `size`). `UI_GetValue`; see [README.md](README.md#extension-discovery-trap_getvalue). |
| 1000 | `UI_DETERMINISTIC_MATH` | `trap_DeterministicMath_Q3E` | `int enable` | `qboolean`, the previous setting | Opt-in to bit-identical maths on every platform for `TRAP_SIN`, `TRAP_COS`, `TRAP_ATAN2` and `TRAP_SQRT`. Off by default and whenever the module is loaded or unloaded; also on while `com_deterministic` is set. Sin and cos return NaN beyond ±1.6e6 radians. Explicitly numbered. |
