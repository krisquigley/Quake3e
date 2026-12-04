# Quake3e → Continually Upgradable Engine: Context & Plan

Handoff from planning conversations. Read this before working on the Quake3e codebase.

## Goal

Turn Quake3e (https://github.com/ec-/Quake3e) into a **continually upgradable, maintainable game engine** with migration paths, so each subsystem can be modernised in turn **without rebuilding from scratch**. Performance must be preserved.

Non-goal: reaching Unreal Engine 5 parity directly. UE5-class features (Nanite, Lumen and the like) need changes to interfaces and data formats, not just swapped implementations. This plan builds the foundation that makes those changes possible over time.

## Codebase facts (measured at commit dec793d, Nov 2026)

Counted with a cloc-style script (code / comment / blank lines):

| Part | Code | Total incl. comments & blanks |
|---|---|---|
| Engine's own code | 220,794 | 312,635 |
| — C | 177,915 | |
| — Headers | 39,626 | |
| — GLSL | 2,040 | |
| Bundled third-party (`code/libcurl`, `libjpeg`, `libogg`, `libsdl`, `libvorbis`) | 99,931 | 141,267 |
| **Repo total** | | **453,902** |

Source folders under `code/`: asm, botlib, cgame, client, game, qcommon, renderer, renderer2, renderercommon, renderervk, sdl, server, ui, unix, win32 (plus the bundled libraries above).

### Verified against the code

**The game code is not in this repo** (as first surveyed; phase 0 has since imported it). `code/game`, `code/cgame` and `code/ui` contained only the API headers (`g_public.h`, `bg_public.h`, `cg_public.h`, `ui_public.h`). All gameplay came from compiled QVMs in the game data (retail `pak8.pk3` from the 1.32 point release, or a mod).

**Every boundary is already versioned.**

| Interface | Version | Size |
|---|---|---|
| Game (server ↔ qagame) | `GAME_API_VERSION 8` | ~192 system calls |
| Client game (client ↔ cgame) | `CGAME_IMPORT_API_VERSION 4` | ~115 system calls |
| UI | `UI_API_VERSION 6` | ~106 system calls |
| Renderer (`renderercommon/tr_public.h`) | `REF_API_VERSION 8` | 39 exports + 57 imports |
| Bot library (`botlib/botlib.h`) | via `GetBotLibAPI` | 22 imports |

Quake3e also has a feature-discovery call, `trap_GetValue`, handled at `server/sv_game.c:354` (`SV_GetValue`) and `client/cl_cgame.c:428` (`CL_GetValue`). A module asks by name whether an engine feature exists. This is the natural mechanism for opt-in extensions: old mods never ask, so they keep working.

**The BSP coupling is through the file format, not shared memory.**
- Each renderer parsed the BSP itself (`renderer*/tr_bsp.c`) and had its own visibility (PVS) code (`renderer*/tr_world.c`); since #40 the OpenGL and Vulkan renderers share both from `renderercommon`, and only `renderer2` keeps its own.
- Collision parses it separately (`qcommon/cm_load.c`).
- The one in-memory link is network relevance: `server/sv_snapshot.c` uses the collision code's PVS (`CM_ClusterPVS`) to decide what each client is sent.
- **Collision runs on the client too.** The cgame calls `CM_BoxTrace` and related functions (`client/cl_cgame.c:554-578`) to predict player movement. Client and server must give bit-identical collision results or prediction breaks, so any replacement collision system must be shared by both.
- **Bots are a fourth BSP consumer.** They navigate with AAS files compiled offline from the BSP (the bspc tool); `botlib/be_aas_bspq3.c` also reads BSP entities. A world-format change breaks bots unless AAS generation moves into the asset pipeline.

**The renderers are heavily duplicated.**

| Renderer | Lines |
|---|---|
| `renderer` (OpenGL, default) | 32.5k |
| `renderervk` (Vulkan) | 39.9k |
| `renderer2` (OpenGL2, from ioquake3; not built since #119) | 50.5k |
| `renderercommon` (shared) | 4.4k |

Comparing `renderer` with `renderervk` file by file: `tr_marks.c`, `tr_curve.c` and `iqm.h` are identical; `tr_model.c`, `tr_world.c`, `tr_mesh.c`, `tr_animation.c` and `tr_shade_calc.c` differ by 8 lines or fewer; `tr_bsp.c` differs in 92 of 2,408 lines. Real differences sit in `tr_shader`, `tr_shade`, `tr_backend`, `tr_init` and `tr_image`. The natural seam is a **shared frontend** (world and model loading, visibility, scene building) with **separate drawing backends**, not separate whole renderers.

Since #40 (phase 3) the OpenGL and Vulkan renderers share that frontend from `renderercommon`: `tr_marks.c`, `tr_curve.c`, `iqm.h`, `tr_model.c`, `tr_model_iqm.c`, `tr_world.c`, `tr_mesh.c`, `tr_animation.c`, `tr_shade_calc.c`, `tr_bsp.c`, `tr_scene.c`, `tr_light.c` and `tr_main.c` (and since #119 `tr_sky.c`, `tr_surface.c`, `tr_shadows.c`, `tr_cmds.c`, the shader script parser `tr_shader_parse.c` shader registration `tr_shader_registry.c`, image loading `tr_image_load.c`, skins `tr_skin.c`, screenshots `tr_screenshot.c` and the body of `tr_local.h` as `tr_local_common.h`), with Vulkan-only code behind `#ifdef USE_VULKAN`. Lines of `.c` and `.h` after #119: `renderer` 10.7k (31.3k before #40), `renderervk` 17.7k (was 38.7k), `renderercommon` 27.2k (was 5.6k), 20.0k fewer in all; the table above is the earlier survey.

**Global state is concentrated.** About 750 `extern` declarations in the engine's own code (an earlier count of 564 used a different method). About 450 are in the three renderers, mostly `r_*` cvar pointers, which are trivial to move. The structural work is about ten large global structs: `cl`, `clc`, `cls` (client), `sv`, `svs` (server), `cm` (collision), `tr`, `backEnd` (renderer) and the sound mixer state.

**Determinism blockers are few and located.**
- `G_MILLISECONDS` (`server/sv_game.c:397`) returns the real wall clock to game code.
- The bot library is given the wall clock (`server/sv_bot.c:584`).
- The random seed comes from the clock: `srand( Com_Milliseconds() )` (`server/sv_init.c:528`).
- A fixed frame time already exists: the `fixedtime` cheat cvar (`qcommon/common.c:4336`).
- Native game code and QVMs may give slightly different floating-point results, so determinism tests should run QVMs.

**Build systems.** A 1,555-line `Makefile` and a 233-line `CMakeLists.txt` coexist. The CMake build's gaps haven't been checked yet.

### Verified by running it

- `make -j` builds the client, dedicated server and OpenGL/Vulkan renderer libraries with no changes.
- Headless runs work: with `SDL_VIDEODRIVER=offscreen` the engine still renders on the GPU through EGL and opens no window, so CI needs no display server. Use `+set nextdemo quit` to exit after a demo.
- Timedemo of `four.dm_68` at 1280×720, five runs each: OpenGL 2423–2466 fps, Vulkan 2456–2540 fps (1260 frames).
- `four.dm_68` runs in about 0.5 s and the engine reports whole milliseconds, so run-to-run noise is around 2–3%. Benchmarks need longer demos and the median of several runs to catch ~1% regressions.
- A demo replay exercises the client and renderer only. Demos store server snapshots, so server-side game logic, physics and collision never run during playback.

## Target game

The first game on the engine: a **medieval, physics-based melee game, 1v1 (2v2 at most)**, multiplayer.

### What the engine lacks for it

- **Skeletons on the server.** Renderers can draw IQM skeletal models (`renderercommon/tr_model_iqm.c`), but the server has no notion of bones: there is no bone system call in `g_public.h`, and the only tag lookup (`CG_R_LERPTAG`) is client-side. Server-side hit detection uses box or capsule traces (`qcommon/cm_local.h:198`). Melee needs weapon positions from bone poses on the server, so a skeleton and animation module (pose evaluation, blending, later IK) must be shared by client and server and exposed as opt-in API extensions.
- **A physics engine.** There are no rigid bodies or ragdolls; movement is scripted (`bg_pmove`) plus brush traces. Embed **Jolt Physics** (MIT licensed, fast, has a cross-platform deterministic mode) behind the collision interface, controlled from game code through batched system calls. Because the client also runs collision for prediction, client and server must use the same physics.
- **Network protocol extensions.** Entities send a fixed list of fields (`entityStateFields`, `qcommon/msg.c:680`) and inputs are a small fixed struct (`usercmd_t`, `qcommon/q_shared.h:1284`). Melee inputs (swing direction, guard, feint) need opt-in protocol extensions; old mods keep the current protocol.
- **Terrain.** BSP suits castle interiors and courtyards; open terrain and foliage would need the world-model and asset-pipeline phases first. Start with enclosed arenas.

### What carries over

Authoritative server with client prediction, file system, network transport, console and cvars, input, audio, QVM sandboxing for mods, and the Vulkan renderer once its frontend is shared (PBR materials and dynamic shadows matter for the look).

### Why the small player count matters

- Entity and player limits (`MAX_CLIENTS` 64, `MAX_GENTITIES` 1024, `MAX_SNAPSHOT_ENTITIES` 256) are irrelevant, and there's enough bandwidth to send full bone poses if needed.
- `sv_fps` already allows up to 125 Hz (`server/sv_init.c:790`).
- Two to four physics-driven characters are cheap enough to re-simulate several frames per frame.
- This makes **fully simulated combat** (active ragdolls, weapon momentum decides damage) realistic, not just animation-driven combat with cosmetic physics.

### Networking: rollback with a server referee

Every machine runs the same deterministic simulation and only inputs are sent. When a late input arrives, rewind and re-simulate. A dedicated server runs the same simulation as a referee to catch cheating clients. Rationale: the opponent's actions show almost immediately, which timing-dependent parries and reads need; server authority with lag compensation shows them about one round trip late.

Existing footholds:
- Inputs already travel as a small per-tick command (`usercmd_t`, ~20 bytes).
- The client already rewinds and replays its own player through the shared movement code (`bg_pmove`). Rollback applies that idea to the whole match.
- QVM game state is one contiguous block (`dataBase` / `dataLength` in `qcommon/vm_local.h`) with offset-based pointers, so saving and restoring it is a single `memcpy` of a few MB, well under a millisecond. Natively compiled game code can't do this, so **keep game code in QVMs**.
- QVM trig and square roots are system calls (`server/sv_game.c:945` calls libm `sin`), so deterministic maths is a change in one place.
- The other nondeterminism sources (wall clock, random seed) are listed under "Determinism blockers" above.

New work:
1. Clients run the full game module as well as the cgame, much like a listen server.
2. Save and restore engine-side state alongside the QVM: Jolt (has state save/restore), the server's entity links (`server/sv_world.c`) and animation state.
3. Identical results on every machine: Jolt's deterministic mode, fixed compiler floating-point settings (no FMA contraction), deterministic maths functions. Verified by the harness: two machines, same inputs, same hash every frame.
4. Hide corrections: blend toward corrected state rather than snapping, plus a small input delay to reduce rollbacks.
5. Combat systems: shared skeletons, IK, active ragdolls that try to hold poses.

### Biggest risk: prototype first

Before committing, build a stripped-down prototype: two capsules with Jolt-driven sword bodies, rolled back over a simulated 100 ms connection. The question is whether corrections during close contact feel acceptable. That's the risk most likely to sink the design, and it's cheap to test early.

## Audio track: 3D sound with height and reflections

Runs before the target game. It only touches the client (no effect on simulation, networking or mods), it's one of the "easy seams", and it carries straight into the melee game.

**Target: headphones only.** No speaker-specific mode.

### Why height is inaudible today

All positioning happens in `S_SpatializeOrigin` (`code/client/snd_dma.c:393`). It rotates the sound direction into the listener's frame and keeps **only the left/right component** (`dot = -vec[1]`) for the stereo volumes. Forward/back and up/down are discarded, so a sound above, below, in front or behind all sound the same. The only other cue is distance falloff; there is no filtering, delay, reverb or reflection anywhere in the ~4.8k lines of sound code. Output is mono or stereo only (`s_sdlChannels`, `code/sdl/sdl_snd.c:214`). Quake's vertical axis is **Z** (`[2]`), not Y.

### How height becomes audible

1. **HRTF (head-related transfer function) filtering** reproduces how the ear shape filters sound, mostly in the 5–16 kHz range. Works on headphones. A personal HRTF profile (SOFA file) can be loaded later.
2. **Reflections** from floor and ceiling near the listener and the source.

Content limit: 572 of the 575 sound files in retail `pak0.pk3` are 22,050 Hz and 3 are 11,025 Hz, so nothing above 11 kHz exists in the source. HRTF and reflections still help, but the melee game should author sounds at 48 kHz.

### Approach: a new sound backend using Steam Audio

**Steam Audio has since been removed (#340).** The backend began on it, and the engine's own parts replaced it one at a time: the `voice` and `hoa5` renderers (#9, #10), MagLS decoders (#11), pathing (#87), and the reflections (the tracer, the image sources, the early fill and the field tail, #17). Each was chosen over Steam Audio's by ear, and the engine's reflections cost less: on macOS with the `reflections` profile, 36 s of CPU against 43, about 300 MB less memory, and a 128-frame period where Steam Audio's needed 256 (#17). Without it, Linux arm64 and Windows arm64 (which its SDK has no library for) get the same sound as everyone else, and there is no third-party binary or Intel IPP licence to ship. The engine ships its own HRTF tables instead (SADIE II D1, `data/hrtf/`). Lost with it: Steam Audio's order-3 early reflections (#12), and Steam Audio as the reference for calibration. The entries below are kept as history; the Steam Audio renderer, reflections, lane and pathing they describe, and their cvars, went in #340.

- **The seam exists.** `soundInterface_t` (`code/client/snd_local.h`) is a 21-function interface (start sound, update listener, looping sounds, ...). The new backend implements it next to the current one, selected by a cvar, so the old mixer stays as a fallback and for A/B comparison. The cgame-facing sound API doesn't change, so mods get the improvement for free.
- **Steam Audio** (Apache 2.0, C API, Linux/Windows/macOS): per-sound HRTF, distance and air absorption, occlusion, and reflections computed from the actual level geometry. Quake level geometry is static, so reflections can later be precomputed per map in the asset pipeline (core principle 2).
- Rejected alternative: OpenAL Soft. Good HRTF and quicker to wire up, but its reverb is preset-based and doesn't follow level geometry.

### Stages

1. **Audio test harness.** Render audio offline to WAV deterministically: a test sound at known positions around the listener (above, below, level, behind) plus demo playback. Golden files compare backends and guard regressions. Test data: retail files in `~/Downloads/q3a/baseq3`.
2. **New mixer backend.** Floating point, 48 kHz, SDL output, implementing `soundInterface_t`. Old mixer kept as fallback.
3. **HRTF on every sound** (Steam Audio binaural effect, then the engine's own renderers; Steam Audio removed in #340). This is the step that adds height.
4. **Occlusion** via collision traces; the client already has the collision map loaded (`CL_CM_LoadMap`, `code/client/cl_cgame.c:367`).
5. **Geometry-based reflections.** Feed BSP surfaces to Steam Audio (later the engine's own tracer; Steam Audio removed in #340), with materials from surface flags (metal, stone, ...). Later, precompute per map in the asset pipeline.

Rough effort: stages 1–3 a few weeks, reflections a few more (estimates).

### Status (Nov 2026)

- **Stages 1–3 done** on branch `audio-spatial`. Test runner: `tests/audio/run_audio_tests.py` (see its docstring). New backend: `code/client/snd_spatial.c`; Steam Audio wrapper: `code/client/snd_steamaudio.c` (loaded at runtime via `s_steamAudioLib`; both removed in #340).
- **Full-sphere HRTF.** Steam Audio's built-in HRTF has no data below about −45°, so directly below sounded like 45° down in front. `s_hrtfFile` loads a SOFA file instead (removed in #340; the engine's renderers read cooked tables, `s_hrtfData`, and the engine now ships SADIE II D1's). Recommended: SADIE II KU100 (`D1_48K_24bit_256tap_FIR_SOFA.sofa`, University of York, Apache 2.0, https://zenodo.org/records/12092466), 8,802 directions from −90° to +90°. Adds ~0.4 s to sound start-up. The HRTF gain is measured at start-up (pink noise from straight ahead) so loudness matches the classic mixer whatever dataset is loaded.
- Measured cost of HRTF: about 3.5% of one core during the `four` demo, no underruns.
- **Stage 4 (occlusion) done.** Five line-of-sight traces per sound against the world collision map (≈30 Hz per sound). Each blocked ray is followed through every wall it crosses (up to 8), measuring each wall's thickness; the loss per wall follows the mass law in three bands (below 500 Hz / 500 Hz–2 kHz / above 2 kHz): a 16-unit (≈0.5 m) stone wall costs 6/18/30 dB, +6 dB per doubling of thickness, metal surfaces (`SURF_METALSTEPS`) count as twice as dense. Rays are combined by energy, so a partly open path dominates. The worst band is capped at `s_occlusionMaxLoss` (30 dB) with the other bands scaled down with it, so sounds behind many walls stay audible and still sound muffled; `s_occlusionStrength` scales everything. Applied per voice as a 3-band split (complementary one-pole pairs, which sum back to the input exactly) with gains gliding in dB. q3dm1: one floor −8.6 dB overall (−7 dB below 300 Hz, −29 dB at 3–11 kHz); across the map −14 dB (−13 / −30 dB). Cost ≤ 30 µs per update (≈3% of a core with 40 occluded sounds). Doors, lifts and platforms (`SOLID_BMODEL` entities, at their current snapshot position) occlude too (`s_occlusionMovers`): a closed q3dm2 door costs 7/19/30 dB where the world alone gives 0. Materials other than metal/stone aren't known to the collision map.
- **Stage 5 (reflections) done.** `snd_geometry.c` reads the world's visible BSP surfaces (curves tessellated; sky, nodraw, non-solid and brush entities skipped) as triangles with a material guessed from shader names. Steam Audio (removed in #340; the engine's own tracer and tail replaced it, #17) traces reflections with Embree on a worker thread and each sound position gets a first-order Ambisonics impulse response, convolved and decoded once per block through the same HRTF. Steam Audio's late field is almost all omnidirectional (a mono tail), so decorrelated copies of W are spread into X/Y/Z to make it diffuse (ear correlation above 1 kHz ≈0.2–0.35). Sounds within ~5 m share a reflection position (`s_reflectionSources` caps how many). Video capture and tests simulate synchronously; Steam Audio's ray tracing is randomised, so reflection tests compare measurements, not hashes.
- **Sound profiles:** `s_profile classic | pan | hrtf | reflections-low | reflections | reflections-high`. Measured on the 63 s `four` demo (q3dm6, quiet machine): classic ≈10% of a core, hrtf ≈13%, reflections-low ≈0.3 cores, reflections ≈0.5 cores, reflections-high ≈1.9 cores, no underruns. Full convolution turned out cheaper than Steam Audio's hybrid reverb once positions are grouped.
- Measuring performance while the GPU is busy (e.g. running AudioSR) gives misleading numbers on this machine: CPU and GPU share memory bandwidth and power.
- Steam Audio's GPU features (Radeon Rays, TrueAudio Next) were Windows-only in the prebuilt SDK (moot since #340).
- **Bandwidth extension (personal use only for id's assets):** `tools/audio/bandwidth_extend.py` uses AudioSR (MIT) to add content above the retail sounds' 11 kHz limit, keeping the original below the crossover. It also adds bass to thin sounds with a subharmonic synthesiser (an octave below the lowest strong band, ≥40 Hz; footsteps most, weapons and impacts some, voices and UI none). Crossover detection uses the quantisation floor (the earlier energy-percentile method cut bass-heavy sounds at ~1 kHz). AudioSR results are cached, so the bass can be retuned in seconds. Output is a pk3 that overrides the originals; all 602 retail sounds take ≈2.5 h. The melee game should author at 48 kHz with real low end instead.
- **Sound paths around corners** (`s_pathing`, Steam Audio pathing; the engine's own since #87, Steam Audio's removed in #340). Probes are placed on every walkable floor on a grid (`s_pathingSpacing`, 96 units) using collision traces, then baked when the map loads (q3dm6 0.1 s, q3dm12 0.2 s for 1,260 probes) and cached in `spatial/<map>.paths`. The energy a sound loses to occlusion is sent along the baked paths and decoded with the reflections, so a fight round a corner comes from the corner instead of through the wall. Calibrated so an unobstructed path matches the direct sound (−46.4 vs −46.1 dB); `s_pathingGain` tunes it by ear. q3dm1, blocked: direct −69 dB, paths −60.6 dB. Limit: the paths are first-order Ambisonics, so their direction is vague (≈1 dB left/right difference vs 2.6 dB for the direct sound).
- **Paths as point sources** (`s_pathingRender source`, #20; default `ambisonic` until judged by ear; removed with Steam Audio's pathing in #340). Each reflection slot's path arrival direction and spread r come from the order-1 part of Steam Audio's `shCoeffs`. The share r of the path goes through an HRTF voice at that direction, with Steam Audio's three path bands; the remaining √(1 − r²) stays at order 1. A path at 90° on q3dm6 / cpm22: ITD 792 / 812 µs and ILD 3.0 / 2.8 dB, against 792 µs and 3.3 dB for a direct sound from the same side (ambisonic: 417 µs, 1.7 dB). Order-1 decoding is about 1.2 dB quieter ahead and behind than at the side; the point source is level in every direction, like the direct sound.
- **Mixing on its own thread** (`s_spatialThread`, SDL output only). Collision traces stay on the main thread; the mixer thread renders blocks under one lock. At 5 fps: 0 underruns (22 without the thread). Video capture still mixes on the main thread so it stays deterministic.
- **Master limiter** (`s_limiter`, on). HRTF, reflections and paths add energy, so loud fights went over full scale and were hard-clipped, heard as pops: a 5-minute CPMA demo clipped 42 times with the reflections profile (classic mixer 12, hrtf 5). A peak limiter with no lookahead (instant attack, 80 ms release; #2 allows no lookahead on the direct path) keeps the peak at 0.98 with no clipping.
- The mixer thread only starts with the SDL sound driver; MSVC builds use WASAPI (`win_snd.c`), so they mix on the main thread.
- Fixed: the hang on map change (#53, PR #65). Stale mover handles raised an error under the mixer lock, and the error's cleanup deadlocked on that lock. 320 map changes in a stress test now pass.
- **Motion and latency measurements (#3)**, on macOS arm64 (M4 Max) with Steam Audio 4.8.1 and SADIE II D1. `tests/audio/run_audio_tests.py` runs on Linux and macOS and keeps one golden table per build (`linux-x86_64`, `darwin-aarch64`). Not yet measured on Linux or Windows.
  - **Interaural time difference** (`run_audio_tests.py --steamaudio <libphonon> --hrtf-file <SADIE II D1 SOFA> --only motion`). With `IPL_HRTFINTERPOLATION_BILINEAR`, Steam Audio keeps about 50 µs of the ITD: a footstep at 90° left/right measures −46/+49 µs, against −794/+789 µs in the SADIE II D1 HRIRs, and −791/+786 µs with nearest (built-in HRTF: −68/+77 µs bilinear, −715/+711 µs nearest). The ILD stays at about 11 dB. (#28 adds `s_hrtfInterpolation`; removed with the `steamaudio` renderer in #340.)
  - **Direction steps** (`s_spatialSweepTest`, nearest, game-thread schedule). RMS deviation of the ITD track from a smoothed track: 6–7 µs for a 90 °/s turn; at 60/125/250 updates/s, 17.5/12.4/11.0 µs for 360 °/s and 34.0/25.8/22.0 µs for 720 °/s. With bilinear the ITD's 95th percentile is about 140 µs, and the deviation measures noise.
  - **Glide between updates (#4, `s_spatialGlide`).** Same motion test, with the cooked SADIE II D1 set and nearest, on the game-thread schedule. RMS deviation of the ITD track from a smoothed track for glide 0 (each update over one block, as before) / 1 (interpolate) / 2 (interpolate, with the direction extrapolated one update ahead), and the lag of 1 and 2 behind 0:

    | Sweep | 0 | 1 | 2 | lag of 1 / 2 |
    |---|---|---|---|---|
    | yaw 360 °/s, 60 updates/s | 17.0 µs | 10.0 µs | 10.4 µs | +6.7 / −10.1 ms |
    | yaw 720 °/s, 60 updates/s | 34.7 µs | 18.6 µs | 20.8 µs | +6.3 / −9.4 ms |
    | yaw 360 °/s, 125 updates/s | 12.2 µs | 10.0 µs | 10.2 µs | +0.6 / −5.1 ms |
    | pass 320 u/s, 60 updates/s | 6.0 µs | 3.9 µs | 4.1 µs | +6.1 / −8.4 ms |

    At 250 updates/s the glides change nothing, as updates come faster than the 256-frame blocks; what remains there (10.8 µs at 360 °/s) is the step between neighbouring measured directions of nearest interpolation. The default is 2: as smooth as 1, and ahead of 0 instead of behind. A constant-rate sweep does not show its cost, an overshoot of one update's turn when a turn stops.
  - **Voice renderer (#9, `s_hrtfRenderer voice`).** The engine's own binaural renderer reads the `.hrtf` tables of #70 (`s_hrtfData`): per block, a barycentric blend of the three measured directions around the end direction, and per ear a fractional delay that moves per sample. Against Steam Audio with nearest, both from the cooked SADIE II D1 (`--only motion`, game-thread schedule, glide 2), RMS deviation of the ITD track:

    | Sweep | steamaudio, nearest | voice |
    |---|---|---|
    | yaw 360 °/s, 60 updates/s | 10.4 µs | 9.0 µs |
    | yaw 720 °/s, 60 updates/s | 20.6 µs | 18.2 µs |
    | yaw 360 °/s, 250 updates/s | 10.6 µs | 8.5 µs |
    | yaw 720 °/s, 250 updates/s | 21.4 µs | 17.0 µs |
    | pass 320 u/s, 60 updates/s | 4.1 µs | 3.6 µs |

    The measure has a floor that grows with speed: a sample-exact rendering of D1's own ITD curve along the horizontal ring, through the same ITD track, gives 6.2 µs at 360 °/s and 13.9 µs at 720 °/s. With the direction exact at every block (an update per sample, glide 0), the voice renderer gives 8.0 and 16.2 µs and Steam Audio with nearest 10.3 and 20.3 µs. At the updates the game makes, the rest comes from the updates themselves: at 250 updates/s they fall between the 256-frame blocks, so the direction a block ends on is one or two updates old. Cost over the `four` demo (`s_info`, "HRTF cost", M4 Max): 6.3 µs per voice per block against 4.9 µs for Steam Audio with the same set (0.12% and 0.09% of a core per voice). `s_hrtfRenderer` stays `steamaudio` until the two are compared by ear.
  - **Order-5 renderer (#10, `s_hrtfRenderer hoa5`).** Every voice is encoded at order 5 (36 channels, ACN, N3D; `snd_sh.c`) into one bus per mix, with weights that move linearly across the block, and the bus is decoded once per block by the 128-tap MagLS decoder of #8 (`DEC5` in the `.hrtf` tables) through direct-form FIRs. It adds 8 samples, as the voice renderer does. Against the voice renderer and Steam Audio with nearest, from the cooked SADIE II D1:

    | Measure | steamaudio, nearest | voice | hoa5 |
    |---|---|---|---|
    | Time per 256-frame block, 8 / 32 / 96 moving voices (`--only cost`, M4 Max) | 33 / 161 / 468 µs | 52 / 204 / 657 µs | 83 / 105 / 168 µs |
    | Share of a core at 96 voices | 8.8% | 12.3% | 3.1% |
    | ITD track, RMS deviation, yaw 720 °/s at 250 updates/s (glide 2) | 21.4 µs | 17.0 µs | 15.5 µs |
    | ITD at the side, 95th percentile (yaw 90 °/s) | 788 µs | 786 µs | 772 µs |
    | ITD error against the measured set, RMS | | 8.1 µs (leave-one-ring-out) | 8.2 µs (at the measured directions) |
    | Spectral distortion, mean | | 0.85 dB (leave-one-ring-out) | 1.20 dB (at the measured directions) |
    | ILD error per ERB band, RMS | | 1.03 dB (leave-one-ring-out) | 1.84 dB (at the measured directions) |

    The order-5 renderer costs about 74 µs per block for the decode and 0.9 µs per voice, so it is the cheaper of the engine's two from about 14 voices. Its ITD and ILD tracks deviate less than the voice renderer's in all 72 sweeps of the motion test (median 9% and 10% lower), in part because order 5 averages the HRTF over neighbouring directions: its ITD at the side is 14 µs smaller, and its spectra and ILD are further from the measured set's than the voice renderer's interpolation across D1's widest gaps. Compared by ear against `steamaudio` and `voice`, `hoa5` was chosen as the default of `s_hrtfRenderer`.
  - **Reflections through MagLS (#11, `s_reflectionDecoder magls`; the cvar went in #340, when MagLS became the only decoder).** Steam Audio's reflection bus, converted to the engine's Ambisonics (`SPH_ReflectionsBus`: its channels are the engine's harmonics over √(4π), in a frame turned 90° about the vertical, measured with its encoder), is rotated each block into the listener's frame and decoded by the tables' order-1 MagLS decoder, at the level of the order-5 decoder's front response, as `hoa5`'s direct sound. On q3dm1 (`--only reflection`, two positions), against Steam Audio's decoder:

    | Measure | steamaudio | magls |
    |---|---|---|
    | Tail's ear coherence against the HRTF's diffuse field (`COHR`), RMS over 29 ERB bands, 100 Hz to 8 kHz | 0.78, 0.79 | 0.26, 0.29 |
    | Ear correlation above 1 kHz | 0.81, 0.82 | about 0 |
    | Reflections against the direct sound, MagLS minus Steam Audio, 125–1,000 Hz | | −0.2 to +1.2 dB |
    | the same, 2–8 kHz | | +1.5 to +2.5 dB |

    Steam Audio's decoder plays a tail far more coherent between the ears than a diffuse field through the same HRTF (0.67 to 0.99 below 3 kHz, where the diffuse field's is within 0.13 of 0 above 500 Hz); MagLS, with the diffuse-field covariance constraint of #8, follows the HRTF's curve, and keeps the high band an order-1 decoder otherwise loses. `SA_DIFFUSE_GAIN` stays 1: from 0 to 1 the coherence comes closest to the curve at 1 (RMS 0.64 and 0.76 at 0). Compared by ear, `magls` became the default of `s_reflectionDecoder`: its reflections sound stronger, and better.
  - **Pathing without Steam Audio (#87), first step.** `snd_pathing.c` links the probes of `SP_PlaceProbes` by Steam Audio's rule (more than 30% of 9 rays clear, up to 24 m; one home in `snd_pathing.h`, which Steam Audio's bake now reads), with collision traces, and searches the shortest paths from a sound to the listener (A* towards the listener, pulled taut, alternatives from other directions). `s_pathingCompare` prints both systems' answers for two points; `--only pathing` runs it between spawn points whose straight line is blocked:

    | | q3dm1 | q3dm6 |
    |---|---|---|
    | Probes, links, bake | 287, 6,924, 0.0 s | 565, 11,559, 0.1 s |
    | Blocked pairs: both find a way round; neither; Steam Audio only | 14; 0; 0 | 33; 11; 1 |
    | Steam Audio's mean arrival against the engine's nearest path: median, 90th percentile | 5.2°, 16.2° | 6.7°, 40.0° |

    Second step, `s_pathingEngine engine` (default `steamaudio`; the cvar and Steam Audio's pathing went in #340): each path's gain per band is 1 / its length in metres and a loss from the angle it turns through, (1.4 dB + 10 log10(f / 400 Hz)) over the first 15° and 0.48 dB per radian: diffraction's frequency slope, with the level and the turn's slope fitted to Steam Audio's pathing (36 one-path cases on q3dm1, q3dm6, q3dm7 and q3dm17, residual RMS 2.1, 3.0 and 4.0 dB per band). Maekawa's screen attenuation from each corner's detour lost 15 to 32 dB more than Steam Audio, as the probes stand off the edges. Each path plays through the HRTF renderer from its own arrival (`snd_pathvoice.c`); the graph bakes a slice per frame in play. Against Steam Audio's level, per band below 800 Hz, to 8 kHz and above (median over 99 blocked pairs on q3dm1, q3dm6, q3dm7 and q3dm17): shortest path alone +1.9, +1.5, −0.4 dB; all paths' powers summed +3.4, +2.9, +1.0 dB. On the `four` demo with reflections: 3,621 searches in 63 s at 41 µs each on the main thread, 5,312 paths found. Third step: the slots run without Steam Audio, so `s_pathingEngine engine` gives sound round corners with the hrtf profile and no Steam Audio library (`spatial-paths`: the pathing checks pass, and the demo repeats exactly, 3,751 searches at 32 µs). Compared by ear against Steam Audio's pathing, `engine` became the default of `s_pathingEngine`.
  - **Late tail without Steam Audio (#17, option B), first step: the room and the tail, not yet in the mixer.** New files, built on every platform but not yet called. `snd_acoustics.h` is the one home of the engine's scale (32 units a metre), speed of sound (340 m/s, Steam Audio's) and bands (800 Hz and 8 kHz), which pathing and the mixer (`snd_sp_local.h`) now read; `snd_steamaudio.c` moves to it after #104.
    - `snd_room.c` estimates the room round a point from 64 rays spread over the sphere and 4 diffuse (Lambertian) reflections from each first hit: the volume seen from the point, the mean free path and the mean absorption from the reflections (an opening to the sky absorbs everything), then Eyring's decay time and the reverberant level against the direct sound at 1 m, 16π/R. The caller traces and gives each surface's absorption, so the estimate runs on any scene and keeps no material table of its own. Against exact figures for rooms made of boxes (one-off test program):

      | Room, stone (0.05, 0.07, 0.08); listener at | Volume | Mean free path | Decay time | Level |
      |---|---|---|---|---|
      | 10 × 8 × 4 m, centre | +1% | +3% | +3% | +0.1 dB |
      | the same, 1 m from two walls, 0.7 m up | +7% | 0% | 0% | −0.3 dB |
      | the same, 0.5 m from two walls and the ceiling | −5% | −8% | −8% | −0.1 dB |
      | the same, carpet floor | +1% | +3% | −3% to −6% | −0.2 to −0.3 dB |
      | the same, ceiling open to the sky | +15% | +17% | −1% to 0% | −0.8 dB |
      | corridor 2 × 30 × 3 m, middle | −2% | +6% | +6% | +0.4 dB |
      | the same, 2 m from an end | −71% | +1% | +1% | +5.5 dB |
      | hall 40 × 40 × 16 m | +2% | 0% | 0% (low band capped at 10 s) | −0.1 dB |

      The volume comes from one viewpoint, so near the end of a long corridor the 64 rays miss most of it and the level reads high; the decay time, which needs only the mean free path, stays right.
    - `snd_reverb.c` is a feedback delay network of 16 lines (prime lengths from 20 to 60 ms, Hadamard feedback). Each line's loss per band is set by a second-order low shelf and high shelf of slope 1, whose gain never exceeds the largest band's, so the network is stable at any setting. The send's gain per band follows from the network's steady gain, mean(g²) / Σ(1 − g²). Four of the matrix's outputs are an isotropic order-1 field (W, X, Y, Z of equal power, uncorrelated) for the order-1 MagLS decoder; a diffuse field needs no rotation. At 48 kHz, against the targets (one-off test program; bands measured at 100–600 Hz, 1.2–5 kHz and 11–20 kHz):

      | Target decay time per band; level | Decay time | Level | W, X, Y, Z: spread; largest correlation | Ears' coherence through `DEC1` minus `COHR`, RMS over 30 ERB bands, 100 Hz to 8 kHz |
      |---|---|---|---|---|
      | 1.5 / 1.0 / 0.5 s; 2 / 1 / 0.5 | −3%, −2%, +3% | −0.5, 0.0, −0.1 dB | 0.5 dB; 0.05 | 0.15 |
      | 3.0 / 2.0 / 1.0 s; 1 | −3%, −2%, +2% | −0.3, 0.0, −0.3 dB | 0.4 dB; 0.04 | 0.12 |
      | 0.3 / 0.25 / 0.2 s; 4 / 3 / 2 | 0%, +1%, +3% | −0.3, +0.1, 0.0 dB | 0.4 dB; 0.17 | 0.31 |
      | The estimate's room with a carpet floor: 1.58 / 0.61 / 0.56 s; 1.43 / 0.50 / 0.46 | −5%, +2%, 0% | −0.8, +0.1, −0.2 dB | 0.5 dB; 0.05 | 0.16 |
      | All carpet: 1.0 / 0.21 / 0.19 s; 0.6 / 0.12 / 0.11 | −8%, +3%, +2% | −1.3, +0.2, 0.0 dB | 0.6 dB; 0.10 | 0.24 |

      At 44.1 kHz the decay times are within 2% of these and the levels within 0.6 dB, though X reads 1.2 dB above W in the low band. Steam Audio's tail through the same decoder measured 0.26 and 0.29 (#11). A single source's response has few independent cells in a narrow band, so the coherence strays most in short tails and low bands. Bands far apart (10 / 0.1 / 10 s) come out at 8.3 / 0.11 / 7.3 s, 3 to 6 dB low. With 8 lines the levels read about 1 dB low and the channels were more correlated (up to 0.28 in the short tail, against 0.17); with first-order shelves the low band's decay time came out 14% short with a carpet floor and 21% short in all carpet. One tail costs 8.1 µs per 256-frame block (0.15% of a core, M4 Max), and stops itself once its lines fall below −120 dB of full scale with nothing sent.
  - **The late tail in the mixer (#17, option B, second step): `s_reflectionEngine engine`** (the only reflections since #340, when the cvar went). Steam Audio's reflections aren't started; each reflection slot gets a tail, made at init (the render side runs in the device callback, #6), fed by the slot's send. The tails make one isotropic order-1 field, decoded by DEC1 at the reflections' level (no rotation; stereo from W and Y without tables). The acoustic material table moved from `snd_steamaudio.c` to `snd_geometry.c` (`spg_acoustics`), which Steam Audio's scene and the estimate both read.
    - **Rooms** (`snd_sp_room.c`): `RM_Estimate` at each slot when the slot is new or moved 2 m.
      - **Before #189:** on the collision model on the game thread, at most one a frame, about 0.3 ms each (q3dm1, three bots: 156 in 20 s). Collision traces carry no shader, so surfaces were stone unless flagged metal; sky was an opening.
      - **Since #189:** jobs on the sound worker (`snd_sp_worker.c`), at most two rooms and eight couplings a job, over the level's triangles (`SP_LoadMapGeometry`, through a BVH) with their materials' absorption. Sky, nodraw and non-solid surfaces are openings, and a ray that first meets a triangle from behind counts as starting in a solid. Video capture does each frame's on the game thread, at once. The tail takes its input from a room model (`spRoomModel_t`: decay and level per band, and the share heard), so the tracer's fields can replace the estimate (#17 steps 2–3).
    - **Coupling**: the share of the room's first-hit points the listener has a clear line to, measured again when the listener moves 1 m (64 traces, up to four slots a frame; since #189, up to eight a job, on the worker). The tail plays at its square root (an energy share), gliding over 0.1 s. Without it, the room of a sound behind a wall played at full level where Steam Audio's gave −25 to −50 dB.
    - **Calibration against Steam Audio's reflections** (`s_reflectionTest`, q3dm1, spawns 0 and 3, the source 64 to 1024 units off along ±x and ±y; one-off script):
      - Steam Audio's late reverb (after 80 ms) falls about 3.5 dB each doubling of distance in the open halls, and its decay time stays near 1 s whatever the room (its responses are 1 s long and traced 8 bounces deep). The estimate gives these stone halls 2.8 to 5.5 s.
      - So the send falls 3 dB each doubling past 2 m, and `s_reflectionDecayScale` (default 0.2) scales the decay times and the level by its inverse, keeping the reverb's energy; 0.8 dB is left over (`SP_TAIL_LEVEL` 1.2). Fitted on 13 in-room positions: late energy against Steam Audio's within ±1.5 dB at 10 of them (+4.0, −3.0 and −1.8 dB at the other three), median −0.3 dB; decay 0.6 to 1.5 s against Steam Audio's 0.9 to 1.7 s. Where the listener sees half the room, 0.8 to 6.4 dB below Steam Audio's.
      - The harness's reflection test (128 units ahead): level −1.7 and −4.9 dB against the direct sound (Steam Audio through MagLS: +0.4 and −5.6, early reflections included), T60 1.00 and 1.49 s (0.94 and 1.19), coherence 0.11 and 0.10 RMS from the HRTF's diffuse field (0.26 and 0.29).
    - **Cost**: q3dm1 with three bots, 128-frame period, Core Audio: the callback at 3.8% of its period on average, 7.8% at most, no underruns.
    - **Calibration again, for the rooms on triangles (#189):** the same method on q3dm1, q3dm6 and q3dm7.
      - In the source's room (40 places), the new rooms left the late energy a median 4.1 dB under Steam Audio's: their materials absorb more than the collision model's stone. The old rooms at `SP_TAIL_LEVEL` 1.2 were within −0.7 to +0.7 dB per map.
      - `SP_TAIL_LEVEL` 3.08 (4.9 dB) brings the median to 0.0 dB (IQR −2.0 to +1.5 dB, 28 of 40 within 3 dB; the old rooms had 30 of 40).
      - The decay scale stays 0.2: with it the tail matches Steam Audio's EDT on q3dm6 (0.58 against 0.61 s) and q3dm7 (0.78 against 0.79 s), and is short on q3dm1 (0.60 against 0.94 s).
      - The new rooms find a tail at 5 places where the collision model put the source in a solid and Steam Audio has one.
    - Still to do: the default by ear; early reflections (#16, now in: `s_reflectionEarly imagesource`); the tracer's fields as the tail's input (#17, #198; now `s_reflectionTail field`, #216, the default since #267).
  - **The engine's own tracer and energy fields (#17 step 1, #186, PR #188).**
    - **The tracer** (`snd_tracer.c`) traces from the listener over `snd_geometry.c`'s triangles (Steam Audio's scene, with its materials) through the BVH of #16, which now reports the triangle hit. At each hit a shadow ray goes to each source: diffuse rain on Steam Audio's surface model (`reflection_simulator.cpp`, matched rule for rule), with its default air absorption.
      - It fills energy fields in Steam Audio's layout: channels × 3 bands × 10 ms bins, order 0–2, in game axes.
      - It computes EDT, T20 and T30 per band by Schroeder's backward integration.
      - It is deterministic and runs on a worker.
    - **`s_reflectionTest`** prints the tracer's fields beside Steam Audio's at the same places (`SPH_ReflectionsEnergyTest`).
      - Steam Audio's field is recovered from its response by fitting each 10 ms bin, in amplitude, to the shapes its reconstructor gives each band, ramps between bins included (`SA_EnergyFit`). The fit leaves 0.01% of the energy and a round trip on a known field comes back within 0.01 dB RMS.
      - The bands can't be split by energy, because every band of its reconstructor uses the same noise.
    - The live tail still uses `RM_Estimate`; feeding it from the fields is for steps 2–3.
    - **Against Steam Audio** (`run_audio_tests.py --only field`, Linux x86-64, Ryzen AI Max+ 395; q3dm1, q3dm6, q3dm7, q3dm17, q3tourney2, three spawn points each with the source 5 m ahead):
      - At the live settings (2,048 rays, 8 bounces, 1 s), the energy per band is within −0.6 to +0.5 dB everywhere, −0.01 dB on average. The first 50 ms are within ±0.8 dB.
      - EDT: the geometric mean ratio is 1.01. T30: 0.91, but single places range from 0.34 to 2.6× because both are ray-noise and bounce-limited.
      - At 8,192 rays and 32 bounces, EDT is within 25% at all 45 place-bands and T30 at 42 of 44 (mean 1.03), energy within 0.4 dB. The rest are in q3dm17's open space, where the tracer runs up to 1.37× longer. So the two converge on the same field.
    - **Cost**, one worker against Steam Audio's 2 threads with Embree:
      - At the live settings the tracer takes 15–20 ms for one source and 22–29 ms for 4 on the big maps (1–2 ms on q3dm17), and 77–101 ms for 32. Steam Audio takes about 5 ms for 4 sources.
      - At 8,192 rays and 32 bounces the gap grows: 175–290 ms for 4 sources against 24–28 ms.
      - Memory: the scene takes 0.5–2.4 MB and a field 4.7 kB per source (order 1).
    - **For step 4:** the fields match, but the tracer is about 5× slower per update than Steam Audio at the live settings (about 2.5× per thread) and about 8× at high ones. Vectorised traversal or ray packets, and more threads, would have to close that.
    - Not yet: movers refitting the hierarchy; feeding the live tail (a worker shared with the room estimate, #186); the `darwin-aarch64` golden (q3e-coord #15).
  - **The tracer's speed (#198, PR #215): a 4-wide SIMD hierarchy and worker threads.**
    - **The hierarchy** (`snd_sp_bvh.c`): the binary SAH tree is collapsed into a 4-wide one, the largest box opened first. A segment tests a node's four boxes at once and goes on into the nearest, skipping any box it enters beyond the nearest crossing so far. A leaf's triangles are packed four to a packet and tested at once (Moeller and Trumbore).
      - SSE2 on x86, NEON on arm64, plain C elsewhere or with `BVH_SCALAR`. Each lane does the binary tree's operations in its order, with no fused multiply-add, so all three give the answers main's binary tree gave: the tracer's field hashes the same bit for bit, and the image sources' 16 repeatable renders hash the same.
      - Nodes are 128 bytes on cache lines; shadow rays take boxes in any order. With the specular lobe's power by squaring, a trace on one thread is 2.4–2.9× faster than main's for 1 source.
    - **Threads** (`snd_tracer.c`): the rays go to workers in chunks of 32. Each chunk fills a field of its own, and the chunks' fields are added in chunk order, so the field is the same on any number of threads. The default is half the logical processors (`TR_DefaultThreads`; 16 on the Ryzen AI Max+ 395). The workers start with each trace (`Snd_TaskStart`); a pool would save about 0.2 ms a trace.
    - **Cost** (`--only field`, Linux x86-64, Ryzen AI Max+ 395, the mean over each map's 3 places, ms for 1 / 4 / 32 sources). Steam Audio is its simulation alone (`SimulatorRunReflections`, Embree), now timed for the same counts.

      | Map | Tracer before, 1 thread | Tracer, 1 thread | Tracer, 2 threads | Tracer, 16 threads | Steam Audio, 2 threads (live) | Steam Audio, 16 threads |
      |---|---|---|---|---|---|---|
      | q3dm1 | 14.6 / 23.1 / 86.5 | 6.0 / 9.9 / 38.9 | 3.2 / 5.1 / 19.8 | 0.8 / 1.2 / 3.9 | 2.5 / 4.8 / 31.3 | 1.1 / 3.0 / 22.5 |
      | q3dm6 | 15.3 / 22.0 / 79.1 | 6.2 / 9.7 / 33.0 | 3.0 / 4.7 / 16.3 | 0.7 / 1.3 / 3.9 | 2.4 / 5.1 / 31.0 | 1.1 / 2.8 / 22.4 |
      | q3dm7 | 21.7 / 29.2 / 106.1 | 7.5 / 11.7 / 42.2 | 3.9 / 5.9 / 21.5 | 0.8 / 1.2 / 5.0 | 2.5 / 4.8 / 30.4 | 1.0 / 2.6 / 22.3 |
      | q3dm17 | 1.7 / 2.1 / 6.6 | 0.6 / 0.9 / 3.6 | 0.4 / 0.6 / 2.3 | 0.4 / 0.5 / 1.9 | 0.8 / 2.6 / 21.9 | 0.7 / 2.2 / 20.7 |
      | q3tourney2 | 16.5 / 24.4 / 97.1 | 6.3 / 10.4 / 40.7 | 3.4 / 5.3 / 20.7 | 0.8 / 1.3 / 4.6 | 2.4 / 4.9 / 30.7 | 1.0 / 3.0 / 22.2 |

      - At 4 sources on q3dm7 the tracer takes 11.3, 5.9, 3.2, 1.8, 1.1 and 0.9 ms on 1, 2, 4, 8, 16 and 32 threads.
      - Steam Audio's time grows by about 0.6 ms a source on every map, q3dm17's small scene included, so most of its 32-source time is work per source beyond the rays, most likely its responses (the tracer stops at the field).
      - At 8,192 rays and 32 bounces (4 sources): the tracer 71–114 ms on one thread (175–287 before), 6.7–10.0 ms on 16; Steam Audio 22–27 ms on 2 threads, 5.6–6.2 ms on 16. Per thread Steam Audio's rays are about twice as fast there.
    - **For step 4:** on cost, the tracer can replace Steam Audio's simulation. On the machine's workers, on the four large maps, it is 3–4× faster per update than Steam Audio as the engine runs it (2 threads) for 1 and 4 sources, and 6–8× for 32. On 2 threads each it is 1.3–1.6× slower for 1 source, within 0.9–1.2× for 4 and 1.4–1.9× faster for 32. Still to count: the tail from the fields (steps 2–3), since Steam Audio builds each source's response in the same call and its time most likely includes that; the CPU the workers take from the game; arm64 and Windows (built in CI, not timed).
  - **The tail fed from the tracer's fields (#17 steps 2–3, #216): `s_reflectionTail estimate|field`, default `field` (#267).**
    - **The field model** (`snd_sp_roomfield.c`, behind `spRoomModel_t`, on the sound worker):
      - It traces with the listener and the source both at the slot's place, at order 0, with the live reflections' rays, bounces and duration.
      - Decay per band: T30 by Schroeder's backward integration, else T20 or EDT. Level: the tail's energy after 80 ms is the field's.
      - The estimate still gives the room's points for the coupling, and no tail where it finds no room.
    - **Each model's calibration goes with its rooms** (`spRoomParams_t` in `SPC_ROOM`): whether `s_reflectionDecayScale` applies (the estimate's) and a level factor. `SP_TAIL_LEVEL` moved to the estimate model; its tail is bit-identical.
    - **One hierarchy:** the rooms trace the tracer's scene (`SP_TracerScene`) instead of building their own BVH of the same triangles.
    - **Against Steam Audio**, by #189's method at its 40 in-room places on q3dm1, q3dm6 and q3dm7:
      - **Without a factor** the field's late energy was 23.0 dB under Steam Audio's on each map (within 0.1 dB). The tracer's fields match Steam Audio's energy fields there within 0.25 dB, so this is between the tail's render and Steam Audio's convolution, not the rooms.
      - **With `SP_FIELD_LEVEL` 198**, the median is 0.0 dB on each map (IQR −2.3 to +2.2 dB, 23 of 40 within 3 dB; the estimate 26 of 40 in the same run).
      - **Proposed:** the 23 dB as one render-chain constant on the tail side, so models give physical levels (with Kris, beside #221's factor).
      - **Rendered T30, field against Steam Audio:** q3dm1 0.91 against 1.03 s (the estimate 0.57 s), q3dm6 0.57 against 0.54 s, q3dm7 0.78 against 0.76 s. The field fixes the estimate's short q3dm1 tail.
    - **Cost** (live, engine-only, M4 Max): on the worker's one thread, 7.3–8.5 ms a room with its couplings: 14% of a core on `four`, 8.6% on `cpma65`. On `TR_DefaultThreads` each room was 3.2× faster, but the process took 4–12 s more CPU per 65 s demo, so the tracer stays on one thread (`SP_ROOM_THREADS`).
    - **The default by ear (#267):** in the engine-only setting, Matt preferred the field's tail to the estimate's on q3dm1, q3dm6, q3dm7 and cpm22 (q3e-coord #7), so `field` is the default. The estimate stays for a cheaper tail, with `s_reflectionDecayScale`; the launcher's "Reverb rooms (engine)" picks between them.
    - **Cost at the new default (#267):** `four` live on the M4 Max, engine-only, SDL's dummy driver, each model twice, interleaved. The field: 1,189 and 1,223 rooms at 7.0 ms each on the worker, 8.3–8.5 s over the 64 s demo (13% of a core). The estimate: 1,185 and 1,195 at 0.3 ms (0.6%). No underruns with either; the game thread's stage that posts the rooms took 2–3.5 µs a frame. Process CPU differed by only 0.4–1.0 s, because with the estimate the other threads ran slower (the callback 376–413 µs a block against 281–285, the fill's traces 5.1–5.4 ms against 3.5–3.7), most likely on efficiency cores or lower clocks, so on Apple silicon the worker's own time is the measure.
    - Still to do: whether to move the 23 dB to the tail side.
  - **Near field in the renderers (#13 part 2): `s_nearField` (off by default) and `s_nearFieldMaxBoost` (9 dB).**
    - **The pose:** `srPose_t` gains the distance in metres, where 0 means far. The mixer sets it with `s_nearField`. The glide doesn't blend across 0, since 0 means far, not nearest.
    - **The renderers:** voice shelves each ear's output (`NF_Begin`, `NF_Process`). hoa5 sends a near voice's shelved copy for each ear to a bus of that ear's own, decoded for that ear only; the ear buses cost nothing while no near voice feeds them. A voice that starts near starts with its shelves; one that comes near while playing glides in from flat.
    - **Harness** (`distance` group, voice and hoa5): at 0.25 and 0.5 m each ear changes by the sphere's shelf within 0.08 dB per octave, at every placement. At 2 m, on equals off. A pass at 1 m, which crosses the set's 1.2 m twice, has the same largest ILD step (1.14 and 1.21 dB) and block-boundary flux as with it off.
    - **Tables:** they need the shelves (`NFRD`, `NFTH`, `NFLD`), so tables cooked before #13 must be cooked again. Without them the renderers print a line and play as before. The harness's `hrtf-data` golden is the re-cooked D1 tables'.
    - Not done: listening; Steam Audio's renderer has no near field.
  - **Distance cues (#15): `s_airAbsorption` and `s_dopplerOneShot`, both off by default** as they change how the game sounds; the launcher has a toggle for each.
    - **Air absorption**: ISO 9613-1 (20 °C, 50% humidity) as two equal one-pole low-passes per voice after occlusion, their pole set from the distance so that together they lose ISO's loss at 10 kHz (`snd_air.c`). Within 0.3 dB RMS of ISO from 200 Hz to 11 kHz up to 42 m (1,330 units). A fourth band in occlusion's filter, as #15 planned, did worse: 0.5 dB RMS, 2.2 dB at most (`tools/audio/air.py`). At the game's ranges the effect is small: 3.3 dB at 8 kHz and 0.9 dB at 4 kHz at 1,000 units.
    - **One-shot Doppler**: a one-shot that starts with it on is read at 1 − v/c, where v is the rate at which its distance changed between the game's last two updates. That rate is measured over game time, which the snapshot now carries, and glided over 25 ms. A distance that jumps faster than half the speed of sound (a teleport) keeps the last rate. One-shots off their samples are read with the voice renderer's fractional-delay kernel, now one table (`SND_FracDelayKernel`). Reading ahead in the sound's samples while the source approaches needs no delay line and no start delay, so it adds no latency, where #15 planned 5 ms of headroom. Loops keep the game's own Doppler (`s_doppler`).
    - **Harness** (`--only distance`): a footstep's loss per band at 500 and 1,000 units within 0.35 dB of ISO's on the same render, in every direct variant. With stereo panning, the pitch through a 1 m pass at 320 u/s swings ±50.9 cents, as 1 − v/c does, and stays within 0.2 cents RMS of 1 − v/c glided over 25 ms, 16–23 ms behind it (the update and the mix ahead); at 1000 u/s, ±159 cents, within 0.7 cents. The pitch comes from the delay of the render with Doppler against the one without, tracked in windows; with an HRTF the delays between the ears change with direction during that delay, so the pass is measured with stereo panning.
    - **Cost** (one-off benchmark of the same loops, M4 Max, 256-frame blocks): the reader 2.5 µs per block for a one-shot off its samples (0.05% of a core per voice), the air filters 0.55 µs per channel.
    - Not done: by ear; air absorption for the paths round corners and the reflections' sends.
  - **Mix lead** (`run_audio_tests.py --only lead`: q3dm6, 8 bots at skill 4, 125 fps, 5 minutes per setting after 20 s of play, macOS's audio device through SDL at `s_volume 0`). SDL's device position moves in 512-frame (10.7 ms) steps (`s_info`), so a lead below one step underruns on every step:

    | `s_spatialMixAhead` | main thread: underruns | mixer thread: underruns | mixer thread: longest lock wait / fill | mixer thread: lowest lead before a fill (last second) |
    |---|---|---|---|---|
    | 0.01 (480 frames) | 28,100 | 28,147 | 4 / 2 ms | 0 |
    | 0.015 (720) | 36 | 0 | 6 / 1 ms | 208 frames (4.3 ms) |
    | 0.02 (960) | 29 | 0 | 3 / 1 ms | 448 frames (9.3 ms) |
    | 0.04 (1,920) | 0 | 0 | 6 / 3 ms | 1,408 frames (29.3 ms) |

    With the mixer thread, 20 ms ran 5 minutes with no underrun and kept a margin above the longest lock wait: 20 ms less latency than the 40 ms default. 15 ms also ran with no underrun, but its lowest margin (4.3 ms) is below the longest lock wait seen (6 ms). On the main thread at 125 fps, only 40 ms ran clean.

    The table is the stereo-pan backend (no `--steamaudio`; the option went in #340). With Steam Audio's HRTF, reflections, occlusion and pathing (`--steamaudio`, `--hrtf-file` SADIE II D1), the same test gives: mixer thread at 0.015, 0.02 and 0.04, no underruns, longest lock wait 3 ms, longest fill 1 ms; main thread at 0.04, 1 underrun in 5 minutes.

    `s_spatialMixAhead` defaults to 0, which picks 0.02 s with the mixer thread and 0.04 s on the main thread (`SP_MixAhead`); a set value still wins.
  - **macOS against Linux.** The reflection tail's ear correlation above 1 kHz measures 0.81–0.83 on macOS (harness limit 0.75; ≈0.2–0.35 on Linux), where Steam Audio uses its built-in ray tracer because Embree is not loaded. Spawn 0's T60 measured 0.78–0.99 s over three runs. The renders without Steam Audio (`positional/spatial`, `occlusion/spatial`) hash the same on macOS arm64 and Linux x86-64.
  - **The reflection lane (#14, `s_reflectionBlock`, default 512; removed with Steam Audio in #340).**
    - **What moved:** Steam Audio's reflection convolution, diffusion and decode left the device callback for a thread of their own (`snd_sp_lane.c`). They work in blocks of 512 frames, and play the block plus two periods less a mix block after the direct sound (16 ms at a 256-frame period).
    - **What stays in the mix block:** the paths, the image sources and the engine's tail.
    - **`auto`:** it now renders heavy settings in the callback, where before it mixed them ahead (#106). `s_reflectionBlock 0` restores the old path.
    - **Cost:** Linux, 256-frame period, before → after.
      - Callback mean: four reflections 37% → 9%; four reflections-high 81% → 9% of the period; bots reflections-high 45% → 6%.
      - Device underruns under pull with reflections-high: four 960 → 0; bots 832 → 0.
      - The lane at 512 uses 10–28% of its block on average. At 256 it costs about twice as much.
    - **Follow-ups:** waking the lane instead of polling it, an exact `cut`, and the extra delay by ear.
  - **The voices' occlusion against the device period (#196, #148 row 5).**
    - **Cause:** the 30 Hz retrace schedule read the render clock, which moves in whole blocks. A voice came due on the first frame after the clock had moved 1,600 frames: about 27 Hz at 256-frame blocks and 29 Hz at 128. With SDL's dummy driver the clock also ran about 20% fast at 128 (Linux). The cost of each trace didn't change with the period. Neither did the snapshot, and no lock was involved.
    - **Fix:** live voices go by the game's clock (`cls.realtime`, 33 ms). The test commands keep the render clock.
    - **Spikes:** voices that start together also fall due together. A frame now retraces at most twice its share of the voices' rate, and at most 2,000 a second over all voices (16 a frame at 125 fps), the most overdue first. A voice's first trace is outside the budget.
    - **Goldens:** unchanged. Capture's 20 ms frames trace every second frame under both clocks, and the budget covers every due voice there. A cap of 1,200 a second did change the demo goldens.
    - **Linux, 125 fps, per voice:** 0.243–0.255 traces per voice per frame at 128 against 0.175–0.205 at 256 before; 0.202–0.205 at both after. The most retraces in one frame fell from 13–57 to 16–27.
    - **Wall-clock maxima:** the longest frames, 1–6 ms of wall time, are mostly the thread being descheduled. One 744 µs trace used 21 µs of CPU. The longest frame's trace CPU stays at 0.5–0.95 ms, since one trace through many walls can take 190 µs.
    - **Not checked:** macOS. Its 72 µs at 256 against 101–138 µs at 128 in #148 compared Steam Audio's run with the HRTF and engine-only runs. On Linux, Steam Audio doesn't change the game side's cost (85 µs against 86 µs on `four`).
  - **Image sources' per-block spikes (#190, PR #202): `s_imageSourceMaxTaps` (default 128).**
    - **What a spike was:** compute. A block costs about as much as the taps it renders, and on `four` the busiest blocks had all 64 image voices and 260 to 306 taps: 1.7 to 2.5 ms of CPU, 105% of a 128-frame period at worst. Validity updates and new taps played no part; about 10% of taps read the silence of sounds that had stopped.
    - **The fix:** the loudest taps render, at most `s_imageSourceMaxTaps` a block; a tap over the cap fades out over a block. A tap whose sound has stopped stops once its echo has passed. The band split and the order-5 encode vectorise, with the same arithmetic (a tap's split 3,231 cycles → 978).
    - **Cost, Linux x86-64, engine only, pull:** the image stage's worst block on `four` is 673 µs of CPU at 128 frames (was 2,477) and 370 µs at 64 (was 1,447), against periods of 2,667 and 1,333 µs; p99.9 479 and 256 µs. Callback mean at 64 frames: `four` 12.3%, `cpma65` 16.1%, `bots` 8.5% of the period, no underruns. The cap held taps back in 3.3% of `four`'s blocks and never on `cpma65` or `bots`.
  - **Second-order image sources (#154, PR #204): `s_imageSourceOrder 2`, off by default.**
    - **Search, on the worker:** pairs of faces whose two reflection points both lie within the faces' bounds are traced and their three legs tested; a source's pairs are searched every third update (at once for a new sound) and its paths of order 2 checked again in between.
    - **Cost, Linux x86-64, 64 frames:** a validation of all sources on `four` takes 2.0 ms on average and 8.6 ms at worst (0.26 and 1.0 ms at order 1), with 62 paths against 31; before the second point's test and the spread it took 9.2 and 34 ms. The callback stays within #190's bound (image stage 46 µs mean, 443 µs longest; no underruns).
    - **Sound, `s_reflectionTest` at six places on q3dm1 and q3dm6 against Steam Audio's order-1 reflections:** the image sources' first 100 ms rise by up to 2.4 dB and their early decay comes closer to Steam Audio's; in the first 20 ms, before the engine's tail, by up to 5.6 dB. With the tail the 100 ms change by 0.2 dB at most. The image sources' first 20 ms stay 15 to 26 dB under Steam Audio's diffuse early energy at either order.
    - Still to do: by ear; the default.
  - **A new sound's attack (#212, PR #219).**
    - **What was wrong:** the image sources faded each new sound's reflections in over 20 ms, plus its first block. Live, they also waited up to `s_imageSourceInterval` for the worker. An impulse's image sources were silent.
    - **The fix:** taps start whole while what they read is still the silence before the sound, and the worker finds a new sound's paths within about a millisecond.
    - **Result:** on `four`, a new sound's first paths come 1.4 ms after its first send on average, against 19 ms before. With a click, the first 10 ms against Steam Audio went from −36..−48 dB to −5.6..−11.8 dB.
  - **The early fill (#212): `s_reflectionFill`, on by default with the engine's tail and the image sources.**
    - **What it plays:** the tracer's field (#188) over the first `s_reflectionEarlyTime`, less the image sources' specular paths. It is traced every `s_reflectionInterval` (4 threads, 3.5 ms mean on `four`), and at once for a new slot. Since #253 the traces are a kept job on the sound worker, which the render side asks for without a lock, ahead of the rooms' jobs.
    - **How:** about 140 velvet-noise taps per slot from all round, at order 1, into the tail's field, with no added latency. The level per band is calibrated against Steam Audio's render (+25.0, +24.3, +32.0 dB over the field's energy).
    - **The tail (item 6):** it starts at the early part's end (an 80 ms pre-delay) and is lowered per band by its own decay over that delay. After 150 ms it is unchanged (±0.2 dB); 100–150 ms is +0.7 dB, the network's first pass.
    - **Sound, click, six places on q3dm1 and q3dm6, against Steam Audio's order-1 response:**
      - first 10 ms: −4.5 to −0.2 dB (−11.8 to −5.6 without the fill);
      - first 100 ms: −5.3 to −0.1 dB (−7.9 to +0.2).
      - `s_reflectionFill 2`, the whole field with the image sources' share counted twice: first 10 ms +1.4 to +5.3, first 100 ms −1.1 to +2.0.
      - 10–20 ms stays 9 to 12 dB low at three places in either mode. Cause (#229): Steam Audio's reconstructor (`Linear`) ramps each bin's amplitude in from the bin before, so the bin after a strong one carries part of it: +8.9 and +8.2 dB at the two places checked, of the 12. The fill plays the field's bins where they arrive, and stays so.
    - **Cost, Linux x86-64, `four`, engine only, pull:** 15–16 µs a block at 64 frames and 35 µs at 128, under `s_reflectionFillMaxTaps` (1,024). The callback mean is 12–28 µs and 33–52 µs higher; no underruns.
    - **For #17 step 4:** the engine's own early part (image sources, fill, tail) now comes within a few dB of Steam Audio's over the first 100 ms with no Steam Audio at all. Still to do: by ear, 1 against 2 (q3e-coord #7).
  - **The image-voice pool by loudness (#212 item 8).**
    - **Rule:** with all 64 in use, a sound 6 dB louder (send level over distance) than the quietest takes that one. The quiet one fades out over `s_imageSourceFade`, and the voice is held 50 ms for the loud one.
    - **No chains:** a sound whose image voice a louder one took takes only free ones for a second. Without this, an 8-voice test pool gave about 90,000 steals for 1,850 sounds; with it, 889.
    - **In play:** the full pool of #16's measurement (12% of blocks) no longer happens after #202 and the idle release: no refusals on `four` or `cpma65`.
    - **8-voice stress test on `four`:** in the blocks where a sound found none free, the sounds with image voices carried 54% of the sends' loudness, against 28% without the rule.
    - **A claim tied to its sound (#226, #229):** the voice given up keeps the token of the sound it was given up for, and only that sound's claim takes it. A voice whose sound took another or stopped is no longer kept for it. An 8-voice pool on `cpma65`: 233 voices given up (main 231), 0 claims found theirs gone to another sound, the loudness share as before (82.5% against main's 82.7%).
  - **Paths coming and going (#229 item 9, Linux part).** `s_info` counts, over the worker's answers for sounds already answered, the paths that appear and go. On `cpma65` (65 s, q3dm7) at order 1: `s_imageSourceEdge 8` 16.3 appeared and 16.6 went a second, 94.2% of paths held from one check to the next; at 0, 27.4 and 28.4, 91.4%. The edge's hysteresis takes away about 40% of the comings and goings. The arm64 render cost per voice is Matt's.
  - **Doors and platforms in the image sources and the fill (#229 item 2).**
    - **How:** each inline model is read in its own frame, with faces of its own. Its pose (from the snapshot, at `cl.serverTime`) reaches the render side with the snapshot and the workers with their requests. The image sources' worker places the movers' faces at each check and builds a hierarchy of their triangles for the legs only when a pose has changed. The fill's tracer traces them as a second scene. A tap's path off a mover's face is placed anew every block.
    - **Checks:** `s_imageSourceTest mover` (no retail data, in CI): a panel placed as a mover by four poses gives the paths of the same panel built in place, to 7e-5 units. At q3dm2's door, it gives a path to a listener in front of it, and the paths and the fill through its doorway go.
    - **Cost, `cpma65` (q3dm7, two doors), pull, Linux x86-64:** the worker's check 155–157 µs → 166–169 µs; placing the movers anew 26 µs, in 35 of 2,200 checks. Callback mean at 64 frames 166 → 163 µs; at 128, over three runs each, 401 → 422 µs (main's own runs spread 379–429), image render 22.4 → 24.5 µs a block, fill render unchanged; no underruns.
    - **Not covered:** a mover out of the snapshot (out of the client's PVS) has no faces. Steam Audio's scene (removed in #340) and the tracer's field test (`SP_FieldTest`) stay world-only.
  - **Faces across T-junctions, and the movers in the engine's reverb (#273, #232 items 3–4).**
    - **Faces:** `SP_BuildFaces` matches edges that overlap on one line of the weld grid, so triangles meet across T-junctions on edges along an axis or of a simple slope (a slanted edge's split vertex is rarely on its line in the grid), and grows each face from its largest triangle on that triangle's plane, so a curved soup can't drift. The outline is where the triangles' edges don't cancel along a line. On the retail maps q3map2 had already fixed the T-junctions (1 split face pair on q3dm1 and 1 on q3dm7 before), so the change there is the old merge's plane test, which compared plane distances of different normals and so depended on the distance from the origin: q3dm1 3,828 → 3,627 faces, q3dm6 6,165 → 5,832, q3dm7 (and `cpma65`) 7,357 → 7,141, kqcook1 42 → 42; outline edges 15,140 → 13,569, 26,220 → 23,172, 33,213 → 28,658, 198 → 190, up to 4% shorter (q3dm1). The old merge's faces drifted at most 0.13 units off their planes on these maps, so leaving the face's own triangles out of its legs wasn't needed. Paths on `cpma65` per check and coming and going were unchanged (edge 8: 15.5/16.1 against 15.5/15.9 a second; edge 0: 26.0/27.1 against 26.1/27.3), and the engine tail's A/B rows on q3dm1 (the early level and the click's first 10 ms) unchanged. `s_imageSourceTest faces` (CI): a T-junction, a curved wall (the old merge drifted 99 units on it) and a patch.
    - **Movers out of view:** not done. On `cpma65` (7 brush entities, 3 with faces, 1.4 in the snapshot on average), keeping every mover at its last known or spawn position gave 9.5 paths a check against 9.4, none off a mover either way, and the same comings and goings. The listener can't see a mover out of its PVS, so no first-order path reaches it.
    - **The engine's reverb:** the rooms (estimate and field) trace the movers as a second scene placed by each job's poses, and a pose change measures the couplings again. Through q3dm2's closed door the source's room is heard 0.00 (0.73 before). The field test traces the movers after the world's alone; its fields with them are the same on 16, 2 and 1 threads, and from the SSE2 and plain-C hierarchies.

## Core principles

1. **The versioned game API is the contract.** Document the system-call ABI and support versions N and N-1 side by side through compatibility shims. New features are opt-in extensions discovered through `trap_GetValue`. Engine upgrades must never force game or mod rewrites, only opt-in migrations.
2. **Keep source assets separate from runtime formats.** Store content in open source formats (glTF or USD plus our own level description) and "cook" it into runtime formats, including bot navigation data. A renderer upgrade then means a new cooker and a re-cook, not rebuilt content.
3. **No subsystem owns the world model.** Use a neutral scene description that separate providers consume: a render world, a physics/collision world (shared by client and server) and network relevance, each replaceable independently.
4. **Every swap is guarded by tests.** Nothing gets replaced without the harness proving behaviour and performance stay the same.
5. **Performance:** keep indirection off the per-frame hot paths. Prefer data-oriented designs and resolve abstractions at load time, not per call.

## Phased plan

### Progress (Dec 2026)

| Phase | State | Where |
|---|---|---|
| 0. Own the game code | **Done.** ioquake3's GPL game, cgame and ui, built as QVMs (`make qvm`, `make qvm-pk3`) | #31, PR #56 |
| 1. Test harness | **Done**, run locally on retail data (no CI runner yet, #33) | #32 |
| — deterministic test mode and snapshot hashing | `com_deterministic`, `com_seed`, `sv_snapshotHash` (`sv_snapshotHashDetail 2` adds each client's snapshot); `tests/determinism/run_determinism.py` | #34, #35, PR #57 |
| — screenshot tests and timedemo benchmarks | `tests/renderer/run_screenshot_tests.py`, `tests/benchmark/run_timedemo.py` | #36, #37, PR #60 |
| — retail baseq3 and CPMA regression | `tests/compat/run_compat.py` | #38, PR #59 |
| — deterministic maths | `DM_*` in `q_math.c`, opt-in `trap_DeterministicMath_KQ` (syscall 1000), `-ffp-contract=off`; `tests/detmath/run_detmath.py` | #45, PR #58 |
| 2. Formalise the game API | **Done.** `docs/game-api/`: every syscall, the compatibility policy, explicit extension numbers from 1000, key suffix `_KQ`. Bugs found and fixed: #62, PR #66 | #39, PRs #61, #63 |
| 3, 6 | Phase 3 under way (the shared frontend, #40, #119); 6 not started | #40 |
| 5. Separate the world model | **Under way.** Design and decisions on #42. Step 1: collision (`colProvider_t`, `qcommon/col_public.h`) and network relevance (`svRelevance_t`, `server/sv_relevance.c`) behind interfaces with BSP the only provider, no behaviour change; `run_determinism.py --snapshots --against <build>` checks snapshots against another build. Next: #168 to #172 | #42, #167, PR #166 |
| 4. Asset pipeline | **Done** (#139–#145): q3map2 and bspc pinned and built by `tools/assets/build_maptools.py`; `tools/assets/cook_map.py` cooks our test map to byte-identical BSP and AAS, and `tests/assets/run_asset_tests.py` loads it with both renderers and checks bots reach both ledges in real time; `compare_retail_aas.py` measures bspc against id's AAS. bspc is forked into `code/bspc` and built against the engine's own botlib and collision code (`--bspc engine`; byte-identical on the test map, within a few per cent on retail maps with curves). `tools/assets/cook_model.py` (MIT, our own glTF reader) cooks glTF to IQM and MD3. `tools/assets/cook_level.py` cooks a `.map` plus its `<level>.level.json` manifest (glTF props, physics materials with sound classes, cook settings) into BSP, AAS and a props file. Decisions D1–D5 in #139. Left for later, after other work: #165 (per-map audio bake, physics shapes, moving props, engine-side checks, macOS) | #41, PRs #153, #156, #158, #160, #164 |
| Target game: rollback prototype, Jolt, animation, protocol, netcode | Not started; next on the critical path is the rollback prototype | #43, #44, #46–#49 |
| Bots: strafe-jump physics from the mod | PR #64, into #19's branch | #52 |
| Housekeeping: one build system, system libraries | Not started | #50, #51 |

Tools: `launch.py` is a terminal launcher for choosing the mod, map and engine features (PR #55).

Not yet verified: the deterministic maths on ARM, macOS and Windows (run `tests/detmath/run_detmath.py` there and compare the hashes in PR #58).

0. **Own the game code.** Bring in the GPL Quake III game, cgame and ui source (as carried by ioquake3), build it as QVMs, and confirm it plays identically to the retail QVMs. It stays a separate module that talks to the engine only through the API. Phases 1 and 2 depend on this.
1. **Test harness.**
   - Deterministic test mode: route `G_MILLISECONDS` and the bot library's clock through a test clock, fix the random seed, and run with `fixedtime`.
   - Server determinism: run the dedicated server with bots in that mode and hash every snapshot; repeated runs must match.
   - Client and renderer: demo playback with screenshots at fixed frames, compared against golden images with a small per-pixel tolerance, for each renderer.
   - Timedemo benchmarks (longer demos, median of several runs) in CI as a performance guard.
   - Open decision: where CI runs. Retail `pak0.pk3` is copyrighted and can't go into GitHub-hosted CI. Options are a self-hosted runner with retail data, or freely licensed content such as OpenArena's assets.
2. **Formalise the game API.** Document every system call, write down the N/N-1 compatibility policy, and add new features as `trap_GetValue` extensions. Version numbers and discovery already exist, so this is mostly documentation and policy.
3. **Share the renderer frontend.** Move the duplicated frontend code (BSP and model loading, world traversal, marks, curves, scene building) into `renderercommon`, leaving the OpenGL and Vulkan backends separate. Estimated 10–15k duplicated lines removed. Guarded by screenshot tests. Decided (#119): `renderer2` is no longer built; its source stays as a reference for Vulkan PBR materials and shadows, then gets deleted (`code/renderer2/README.md`). Vulkan is the forward path.
4. **Asset pipeline.** Source formats in, cooked formats out, including AAS bot navigation data. First reproduce today's BSP/MD3/AAS behaviour exactly (verified by the harness).
5. **Separate the world model.** Split collision and network relevance away from BSP behind their own interfaces, with BSP as the first provider of each. Rendering is already independent at load time, so the hard parts are collision (client and server must stay bit-identical for prediction) and bots.
6. **Upgrade subsystems one at a time** behind those interfaces: renderer features (physically based materials, dynamic shadows and lighting), physics, audio and so on.

**Order for the target game.** The deterministic test mode from phase 1 becomes the foundation the netcode runs on, not just a test feature. Critical path:
1. Phase 0: own the game code.
2. Phase 1: determinism and the harness.
3. Rollback prototype (see "Biggest risk" above).
4. Jolt behind the collision interface (pulls phase 5 forward for collision; network relevance can wait).
5. Shared client/server skeleton and animation module.
6. Rollback netcode with server referee.
7. Combat game code.

Renderer work (phase 3, then PBR and dynamic shadows from phase 6) runs in parallel and doesn't block the game.

Rough effort: phases 0–4 take about a year for a small team and deliver most of the long-term benefit. A full clean-architecture refactor would take roughly 2–4 person-years. Both are estimates, not measurements.

Refactoring approach throughout: strangler-fig. Add tests around one subsystem, pull it behind an interface, then remove the global state it uses. Global-state removal means turning the ~10 large global structs listed above into explicitly passed context objects. Start with the easy seams (file system, network transport, audio, input) before the renderer and world.

Housekeeping, any time: standardise on one build system (probably CMake, so tests can use `ctest`), and replace the bundled third-party libraries with system or package-manager versions.

## Prior art worth studying

- **ioquake3**: the baseline community port (CMake, SDL2) and the source of the GPL game code for phase 0.
- **Daemon engine** (Unvanquished): a descendant of ioq3 and XreaL, an earlier attempt at modernising the renderer. Useful lessons on where incremental upgrades hit limits.

## Suggested next tasks for Claude Code

1. The rollback prototype for the target game (#44), with Jolt behind an opt-in physics API (#46).
2. Cross-platform check of the deterministic maths (ARM, macOS, Windows).
3. Phase 3, sharing the renderer frontend (#40), guarded by the screenshot tests.
4. Housekeeping: one build system (#50), then system libraries (#51).
