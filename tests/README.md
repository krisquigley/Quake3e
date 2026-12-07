# Tests

## What CI runs

`.github/workflows/ci.yml` runs on every pull request and every push to `main`.
Its jobs run in parallel. Nothing in it downloads, caches or uploads id's retail
Quake 3 data: the tests that need `pak0.pk3` to `pak8.pk3` stay local (below).

| Job | What it checks |
|---|---|
| Linux gcc, engine tests | `make release` with gcc, with warnings annotated on the PR; `make qvm-pk3` (q3lcc); `tools/tests/run_all.sh`; the shipped HRTF tables against a fresh cook (`tests/audio/check_shipped_hrtf.py`); `tests/audio/run_retail_free.py` |
| Linux native tests | `tests/physics`, `tests/skeleton`, `tests/detmath`, `tests/rollback` (30 s of play per row); `tests/launcher`; the HRTF cooker's unit tests (`tests/audio/run_cooker_tests.py`) |
| Asset cook | `tests/assets --only cook` with q3map2 and bspc at their pinned commits, on Ubuntu (#184) |
| Windows MSVC x64 | `code/win32/msvc2017/quake3e.sln`: the client, which installs the shipped HRTF tables, and both renderer DLLs; the dedicated server; `tests/renderer/run_renderer_dlls.py` (below), with LunarG's Vulkan loader for its run with no driver; `tests/launcher` |
| Windows MSVC Win32, ARM64, x64 Debug, build only | the same solution for the other two platforms, and x64's Debug configuration with its `quake3e-debug` names (#356); `run_renderer_dlls.py --build-only` |
| Windows MinGW x64 | `make release USE_SDL=0` under MSYS2; the tracer's fields with the Makefile's MinGW flags for x86-64 and x86 (`tools/tests/tracer_build.sh`, #357) |
| macOS arm64 clang | `make release` and `make qvm-pk3`; the tracer's fixed field hashes, with clang at -O2 and -O0 (`tools/tests/run_all.sh <dir> tracer_parts tracer_parts_clang_O0`, #362). In its own workflow, `.github/workflows/macos.yml`: on pushes to main and by hand (`workflow_dispatch`) only, because macOS runners are scarce (#314) |

When a job fails, its JSON and text results are kept as an artifact of the run.

### Audio without retail data

`tests/audio/run_retail_free.py` runs groups of `run_audio_tests.py` on a game
folder made from this repository alone. That folder holds a stub `default.cfg`,
this repo's QVMs, and a generated test sound (pink noise, fixed seed) in place of
the retail footstep. It runs the harness on that folder through the harness's
own options:

- `--basegame ciboot`: the engine starts with `fs_basegame ciboot`, so it doesn't look for id's pak files;
- `--sound sound/ci/burst.wav`: the test sound in place of the retail footstep;
- `--no-golden`: the golden hashes are not checked (below);
- `--json`: the result rows, which the wrapper collects.

The image-source A/B half skips itself when the data has no q3dm1. It runs these groups:

- **imagesource:** the shoebox rooms against Allen and Berkley's images, and a panel placed as a mover against the same panel built in place (#229), and the faces across a T-junction, on a curved wall and on a patch (#273). On q3dm1, `s_reflections 0` turns them off and reads no faces. The A/B half and that check need q3dm1, the door check q3dm2.
- **positional:** with the engine's renderers, ITD and ILD against the tables; and `s_hrtfData`'s default, found in `baseq3/hrtf/` beside the build (#340).
- **distance:** air absorption against ISO 9613-1, and the Doppler pitch.
- **motion:** repeatable renders.
- **width** and **cost:** reported.

They run with the HRTF tables shipped in `data/hrtf` (#340).

CI also cooks SADIE II D1 with `tools/audio/hrtf_cook.py`, and
`tests/audio/check_shipped_hrtf.py` checks the shipped tables against that
cook: the chunks the cooker makes the same on every platform (directions,
triangles, neighbours, inverses, cell table) byte for byte, the HRIRs and decoders within
1e-6 of their peak, since they go through the platform's FFT and LAPACK
(#343). So a change to the cooker that changes the tables fails until
`data/hrtf/sadie2-d1-48k.hrtf` is cooked again (`tools/audio/README.md`).

The golden hashes are not checked there. They are renders of the retail sound,
kept per build (`linux-x86_64` is Kris's machine, `darwin-aarch64` Matt's), and
they change with the compiler and CPU. CI checks only what holds on any machine:

- symmetry;
- tolerances against the HRTF tables and ISO 9613-1;
- Allen and Berkley's images to float rounding;
- the same render twice giving the same bytes.

The asset cook works the same way: the two cooks must be byte-identical, and the
goldens are only reported.

Downloads, pinned by SHA-256 and cached:

- **SADIE II D1:** from [Zenodo 12092466](https://zenodo.org/records/12092466), Apache-2.0 (University of York), for the cooker check. The tests' tables are the shipped ones.
- **q3map2 and bspc:** built at their pinned commits by `tools/assets/build_maptools.py`. They are GPL tools that the cook only runs.
- **LunarG's Vulkan runtime:** the X64 components zip of SDK 1.4.363.0, MIT and Apache-2.0 (Khronos, LunarG, Valve). Only its `x64/vulkan-1.dll` is kept, for the MSVC x64 job's run with a Vulkan loader and no driver (#356). The DLL is pinned by its own SHA-256 too, and checked whether it was downloaded or restored from the cache.

### The MSVC build's renderer DLLs

`tests/renderer/run_renderer_dlls.py` checks a Windows build that loads its renderers at run time (#337), in stages, and prints how far it got:
- **Files:** the engine and both renderer DLLs are there, under the names `cl_main.c` asks for. The engine holds `CL_InitRef`'s format for those names, such as `quake3e-debug_%s_x86_64.dll`, so it asks for those files (#356). In CI this stage runs for each build, Debug's `quake3e-debug` names included (`--prefix quake3e-debug --engine quake3e-debug.x64.exe`).
- **DLLs:** each is a PE file for the build's machine, and exports `GetRefAPI`.
- **Runs (x64 only):** the engine started with no `cl_renderer`, so with the build's default, then with the other renderer by name: `cl_renderer opengl` when the default is Vulkan, `cl_renderer vulkan` when it's OpenGL.
  - With OpenGL asked for, the log must show the OpenGL DLL starting OpenGL directly, with no fallback line.
  - The game folder holds only a stub `default.cfg` (`fs_basegame ciboot`), so no retail data is needed.
  - CI's Windows runners have no GPU, so with Vulkan asked for, the log must show #317's fallback line, then the OpenGL DLL loading and running `R_Init`.
  - Whether OpenGL then starts in the runner's software OpenGL 1.1 is reported, not checked. So is how start-up ended. Without `ui.qvm` it ends at the UI, in an error dialog that waits for a click. The check stops the engine after an error, after 10 s with no new line, or at a timeout.
- **A Vulkan loader with no driver (`--vulkan-loader`, #356):** one more run, with `cl_renderer vulkan`. The runs above have no Vulkan loader at all, since CI's runners have none. The common failure on Windows is a VM or remote desktop whose drivers install the loader but give no usable device. This run copies the engine and its DLLs to a folder of their own, with the loader beside them as `vulkan-1.dll`, and points `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` at a driver file that doesn't exist.
  - The log must show that loader loading, then `CL_VulkanCanStart` saying why Vulkan can't start: `...Vulkan can't make an instance (VkResult <n>)` or `...Vulkan lists no device`.
  - Then come the same checks as for Vulkan asked for above: the fallback line, and the OpenGL DLL running `R_Init`.
  - The loader's own errors and warnings are in that run's `stdout.txt`.

Nothing in CI starts Vulkan on Windows: nobody on the project has a Windows machine with a GPU to run it on.

## What stays local

These tests need the retail data (`--basepath`, default `~/Downloads/q3a`), so
they are run by hand before a PR:

```sh
make -j$(nproc) release qvm-pk3
tests/audio/run_audio_tests.py
tests/assets/run_asset_tests.py                 # load, bots and stale need pak0; cook doesn't
tests/renderer/run_screenshot_tests.py          # goldens per machine, in ~/.cache
tests/benchmark/run_timedemo.py                 # baseline per machine
tests/determinism/run_determinism.py              # CPMA: --game cpma --bots arQon,rat --sv-fps 40 --skill 5
tests/relevance/run_relevance.py              # bsp, everyone and interest providers; optin (#171) needs qvm-pk3
tests/compat/run_compat.py
tests/bots/run_bot_speed.py
tests/bots/run_bot_fight.py                     # needs qvm-pk3
tests/bots/run_bot_perception.py                # needs qvm-pk3
tests/bots/run_bot_facemove.py                  # --mod cpma --bots arQon,rat
tests/physics/run_qvm_physics.py
tests/skeleton/run_qvm_skeleton.py
```

`run_determinism.py` stops with a setup error (exit 2) when a bot it asked for isn't in the game. CPMA's bots are defined for skill 5 only; at the default skill 4 they fail to load, and the empty map gives the same frames whatever the seed, which is how the different-seed check came to fail on CPMA (#323).

The audio groups that need maps or the retail sounds stay local too:

- the audio golden hashes. The engine's renderers' goldens are for the shipped tables, `--hrtf-data`'s default, so both builds play the same bytes (#340, #343);
- `occlusion`, `reflection`, `pathing`, `speakers`, `demo`, `pull`, `latency` and `lead`;
- the image-source A/B.

## Running CI's tests locally

```sh
make -j$(nproc) release qvm-pk3
tools/tests/run_all.sh
tools/tests/tracer_build.sh <dir> PLATFORM=mingw32 CC=/usr/bin/gcc WINDRES=true   # MinGW's flags on the host gcc (ARCH=x86 too, with 32-bit libraries)
tests/audio/run_retail_free.py
tests/audio/check_shipped_hrtf.py <D1.hrtf>     # a fresh cook of SADIE II D1 (tools/audio/hrtf_cook.py)
tests/physics/run_physics_tests.py && tests/skeleton/run_skeleton_tests.py && tests/detmath/run_detmath.py
tests/rollback/run_rollback.py --seconds 30
tests/launcher/run_launcher_tests.py
tests/assets/run_asset_tests.py --only cook
```

The Python tests need numpy, scipy and h5py (`tests/requirements.txt` has the versions CI uses).

## Starting the engine

Every harness starts the engine through `engine_command(binary, basepath, homepath, renderer)` and `engine_env(**variables)` in `tests/common/engine_launch.py`, so that a run reads only the game data the harness chose and leaves the keyboard and mouse alone. A macOS build also reads the game folder beside its binary (`fs_apppath`). `make qvm-pk3` above puts this repo's QVMs there, over the retail ones (#207), so the helper points `fs_apppath` at an empty folder. A harness that wants this repo's QVMs copies `zz-quake3e-game.pk3` into its home, as `run_qvm_physics.py` and `run_compat.py`'s `-ours` cases do. `tests/assets` is standalone (MIT) and starts the engine itself.

The command sets `in_mouse 0` on every platform, so the engine never grabs the mouse. On macOS the environment has `SDL_MAC_BACKGROUND_APP=1`, so an engine's window opens behind the other windows and doesn't take the keyboard (#270). Set `SDL_MAC_BACKGROUND_APP=0` to bring the windows to the front. A window without the focus runs at most `com_maxfpsUnfocused` frames a second, 60 by default, so the command also sets `com_maxfpsUnfocused 0`: `com_maxfps` then sets the frame rate whether or not the window has the focus, and a harness's `wait` frames take the time they're sized for (#300). It also sets `cl_renderer`: `opengl` unless the harness names another, as the renderer harnesses do for each case. The engine's own default is `vulkan` (#317), and a harness that doesn't compare renderers keeps the renderer its results were recorded with. Its client may also run under SDL's offscreen driver (below), which isn't known to make a Vulkan surface. `tests/assets` does the same in its own `engine_cmd` and `run_engine`. The engine runs only the first 256 `+` commands of its command line, and the helper's command uses 6 of them.

A client that needs no display starts through `headless_client(binary, basepath, homepath, ...)` in the same file (#304). It gets SDL's `offscreen` video driver where that works, as on Linux. The SDL bundled for macOS has no offscreen driver, so there the client opens a window instead: behind the others, as above, out of fullscreen (`r_fullscreen 0`; the engine's default is 1), and small where the harness asks. Whether offscreen works is found once per run, by starting the client with it and `+quit`:
- the engine says SDL started the driver (`SDL using driver "offscreen"`), and nothing failed after: offscreen;
- the engine says the driver is missing or can't make an OpenGL context: a window;
- neither: the probe ended before the renderer started (a wrong `--basepath`, say), or the client doesn't use SDL, like the MSVC build's native win32 client. That gives a note, and on Windows and macOS, where offscreen can't work, a window, so a client that fails then fails where the probe did, not at `GLimp_Init`. Elsewhere it gives offscreen.

`run_audio_tests.py` uses the same probe through `headless_video_driver`. `tests/assets` copies both, with `find_engine` and the command's settings, in `run_asset_tests.py`, because it is MIT licensed and stands alone, so a change to `engine_launch.py` goes there too. `tests/benchmark` and `tests/renderer` keep their own `--video-driver` option: offscreen on Linux, a window elsewhere.

A harness that isn't given an engine runs `find_engine()` from the same file: the client, or with `dedicated=True` the dedicated server. It looks in this host's own release build first (`host_build()`, the Makefile's name for it, such as `darwin-aarch64`), then in the other `build/release-*` folders, then in `build/debug-*`. `run_audio_tests.py` runs exactly `host_build()`'s client, because its goldens are kept per build. `tests/assets` mirrors `find_engine`.

On macOS the Vulkan renderer runs on MoltenVK (#294). Set `SDL_VULKAN_LIBRARY` to `libMoltenVK.dylib`'s path, or build with `make MOLTENVK=<that path>`, which puts it beside the binary (`BUILD.md`); `GLW_LoadVulkanLibrary` in `code/sdl/sdl_glimp.c` says where the engine looks. When Vulkan can't start, for want of MoltenVK on macOS or of a Vulkan driver anywhere, the engine says why, prints `Vulkan can't start here: using the OpenGL renderer`, and goes on in OpenGL (#317). The harnesses then report each Vulkan case as skipped, with a note, not failed (#311): `tests/benchmark`, `tests/renderer` and the load cases in `tests/assets`.
