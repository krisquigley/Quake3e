# Quake3e

[![build](../../workflows/build/badge.svg)](../../actions?query=workflow%3Abuild) * <a href="https://discord.com/invite/X3Exs4C"><img src="https://img.shields.io/discord/314456230649135105?color=7289da&logo=discord&logoColor=white" alt="Discord server" /></a>

This is a modern Quake III Arena engine aimed to be fast, secure and compatible with all existing Q3A mods.
It is based on last non-SDL source dump of [ioquake3](https://github.com/ioquake/ioq3) with latest upstream fixes applied.

Go to [Releases](../../releases) section to download latest binaries for your platform or follow [Build Instructions](#build-instructions)

*This repository does not contain any game content so in order to play you must copy the resulting binaries into your existing Quake III Arena installation*

**Key features**:

* optimized OpenGL renderer
* optimized Vulkan renderer
* raw mouse input support, enabled automatically instead of DirectInput(**\in_mouse 1**) if available
* **\in_minimize** - hotkey for minimize/restore main window (win32-only, direct replacement for Q3Minimizer)
* **\video-pipe** - to use external ffmpeg binary as an encoder for better quality and smaller output files
* significally reworked QVM (Quake Virtual Machine)
* improved server-side DoS protection, much reduced memory usage
* raised filesystem limits (up to 20,000 maps can be handled in a single directory)
* reworked Zone memory allocator, no more out-of-memory errors
* non-intrusive support for SDL2 backend (video, audio, input), selectable at compile time
* tons of bug fixes and other improvements

## Launcher

A terminal launcher picks the mod, map, engine build and engine features, then starts the game:

```
python3 launch.py
```

It needs Python 3 and nothing else on Linux and macOS. On Windows, install curses first: `pip install windows-curses`.

| Key | Action |
|---|---|
| ↑ ↓ | Move between options |
| ← → or Space | Change the value |
| Enter | Edit a text or path, or open a list you can filter by typing (maps, mods) |
| L | Launch. You're back in the launcher when the game exits |
| B | Build the engine (`make release`, or `make debug` for a debug build) |
| F | Show which engine features this build has |
| S | Save the settings |
| Q | Quit |

* **Modes:** play a map on a local server, open the main menu, run a headless dedicated server, or connect to a server.
* **Found automatically:** engine builds under `build/`, renderer libraries next to the binary, mods in the game data folder, and the maps inside their pk3 files.
* **Feature detection:** an option shows as "not in this build" when its cvar or command isn't in the engine binary (or, for the game code's bot options, in the build's game QVM).
* **Before launching**, the bottom of the screen shows the exact command line and any problem that would stop the game starting, such as no engine build, no `baseq3/pak0.pk3`, or a missing file.
* **The settings file:** the engine runs only the first 32 `+` commands of its command line. So the launcher writes the options' cvars to `q3e-launcher.cfg` in the engine's home, under `baseq3/` (`~/.q3a` on Linux, `~/Library/Application Support/Quake3` on macOS, the game data folder on Windows), and the command line runs it with `+exec` before the sound profile, the map and the bots. Only the cvars the engine reads while it starts stay `+set`s. `--print` shows the command line and the file.
* **Settings** are saved to `~/.config/quake3e/launcher.json` (`%APPDATA%\quake3e\launcher.json` on Windows).

The game data folder defaults to `~/Downloads/q3a`; it must contain `baseq3/` with the retail pak files.

**Without the UI**, for scripts and tests:

```
python3 launch.py --features                 # what this build supports
python3 launch.py --print                    # the command line the saved settings give, and its settings file
python3 launch.py --launch                   # start with the saved settings
python3 launch.py --set mod=cpma --set map=cpm22 --set bots=arQon,rat --launch
python3 launch.py --set sound_profile=hrtf --save   # change a saved default
```

Option ids for `--set` are in `tools/launcher/features.json`. For a headless client (CI, demo tests), set `SDL_VIDEODRIVER=offscreen`.

**Spatial sound** (sound profiles `pan` and above): [docs/spatial-audio.md](docs/spatial-audio.md) says what each stage does, what it needs (the engine's own renderers need only HRTF tables, which ship with it in `data/hrtf` and the build installs, or others cooked by `tools/audio/hrtf_cook.py`), and lists every sound cvar. Steam Audio was removed in #340.

**Adding an engine feature to the launcher:** add an entry to `tools/launcher/features.json` with the cvar it sets (`set`) or the command it runs (`cmd`), and a `probe` string to look for in the engine binary (usually the cvar's name); for a cvar of the game code, add `"probe_in": "baseq3/vm/qagame.qvm"` to look for it in the build's game QVM instead (`make qvm`). Add `"startup": true` if the engine reads the cvar while it starts, before it runs any command (the file system, window, renderer or UI). No launcher code changes are needed; the format is described at the top of the file. `tests/launcher/run_launcher_tests.py` checks that every option still reaches the engine.

## Vulkan renderer

The default renderer in builds that load their renderers (`make`, CMake): where Vulkan can't start, for want of a driver or of MoltenVK on macOS, the engine says why and uses the OpenGL renderer (#317).

Based on [Quake-III-Arena-Kenny-Edition](https://github.com/kennyalive/Quake-III-Arena-Kenny-Edition) with many additions:

* high-quality per-pixel dynamic lighting
* very fast flares (**\r_flares 1**)
* anisotropic filtering (**\r_ext_texture_filter_anisotropic**)
* greatly reduced API overhead (call/dispatch ratio)
* flexible vertex buffer memory management to allow loading huge maps
* multiple command buffers to reduce processing bottlenecks
* [reversed depth buffer](https://developer.nvidia.com/content/depth-precision-visualized) to eliminate z-fighting on big maps
* merged lightmaps (atlases)
* multitexturing optimizations
* static world surfaces cached in VBO (**\r_vbo 1**)
* useful debug markers for tools like [RenderDoc](https://renderdoc.org/)
* fixed framebuffer corruption on some Intel iGPUs
* offscreen rendering, enabled with **\r_fbo 1**, all following requires it enabled:
* `screenMap` texture rendering - to create realistic environment reflections
* multisample anti-aliasing (**\r_ext_multisample**)
* supersample anti-aliasing (**\r_ext_supersample**)
* per-window gamma-correction which is important for screen-capture tools like OBS
* you can minimize game window any time during **\video**|**\video-pipe** recording
* high dynamic range render targets (**\r_hdr 1**) to avoid color banding
* bloom post-processing effect
* arbitrary resolution rendering
* greyscale mode

In general, not counting offscreen rendering features you might expect from 10% to 200%+ FPS increase comparing to KE's original version

Highly recommended to use on modern systems

## OpenGL renderer

Based on classic OpenGL renderers from [idq3](https://github.com/id-Software/Quake-III-Arena)/[ioquake3](https://github.com/ioquake/ioq3)/[cnq3](https://bitbucket.org/CPMADevs/cnq3)/[openarena](https://github.com/OpenArena/engine), features:

* OpenGL 1.1 compatible, uses features from newer versions whenever available
* high-quality per-pixel dynamic lighting, can be triggered by **\r_dlightMode** cvar
* merged lightmaps (atlases)
* static world surfaces cached in VBO (**\r_vbo 1**)
* all set of offscreen rendering features mentioned in Vulkan renderer, plus:
* bloom reflection post-processing effect

Performance is usually greater or equal to other opengl1 renderers

## OpenGL2 renderer

The original ioquake3 renderer (`code/renderer2`) is no longer built: it did not compile, and nothing used it. Its source stays in the tree as a reference for physically based materials and shadows in the Vulkan renderer, and will be deleted after that; see [`code/renderer2/README.md`](code/renderer2/README.md).

## [Build Instructions](BUILD.md)

## Contacts

Discord channel: https://discordapp.com/invite/X3Exs4C

## Links

* https://bitbucket.org/CPMADevs/cnq3
* https://github.com/ioquake/ioq3
* https://github.com/kennyalive/Quake-III-Arena-Kenny-Edition
* https://github.com/OpenArena/engine
