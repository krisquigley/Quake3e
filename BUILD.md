## Build Instructions

### windows/msvc

Install Visual Studio Community Edition 2017 or later and compile `quake3e` project from solution

`code/win32/msvc2017/quake3e.sln`

It builds the engine and both renderers into `code/win32/msvc2017/output`. The renderers are `quake3e_opengl_<arch>.dll` and `quake3e_vulkan_<arch>.dll`, where `<arch>` is `x86`, `x86_64` or `arm64`. Copy the exe and the two DLLs together. The engine loads the renderer that `cl_renderer` names (`vulkan` by default), and uses OpenGL where Vulkan can't start (#317, #337). A Debug build names its renderers `quake3e-debug_<renderer>_<arch>.dll`, so Debug and Release builds can share the folder.

The older `code/win32/msvc2005` projects still link one renderer into the engine, OpenGL unless you choose `renderervk` in the `quake3e` project's dependencies, so they have no fallback.

---

### windows/msys2

Install the build dependencies:

`MSYS2 MSYS`

* pacman -Syu
* pacman -S make mingw-w64-x86_64-gcc mingw-w64-i686-gcc

Use `MSYS2 MINGW32` or `MSYS2 MINGW64` depending on your target system, then copy resulting binaries from created `build` directory or use command:

`make install DESTDIR=<path_to_game_files>`

---

### windows/mingw

All build dependencies (libraries, headers) are bundled-in

Build with either `make ARCH=x86` or `make ARCH=x86_64` commands depending on your target system, then copy resulting binaries from created `build` directory or use command:

`make install DESTDIR=<path_to_game_files>`

---

### generic/ubuntu linux/bsd

You may need to run the following commands to install packages (using fresh ubuntu-18.04 installation as example):

* sudo apt install make gcc libcurl4-openssl-dev mesa-common-dev
* sudo apt install libxxf86dga-dev libxrandr-dev libxxf86vm-dev libasound-dev
* sudo apt install libsdl2-dev

Build with: `make`

Copy the resulting binaries from created `build` directory or use command:

`make install DESTDIR=<path_to_game_files>`

---

### renderer sources

The OpenGL (`code/renderer`) and Vulkan (`code/renderervk`) renderers share their frontend (#40): the files in `code/renderercommon` that include `"tr_local.h"` (`tr_marks.c`, `tr_curve.c`, ...) are compiled once into each of the two renderers, with that renderer's folder on the include path so they pick up its `tr_local.h`. Where the two differ, the shared file uses `#ifdef USE_VULKAN`, which `renderervk/tr_common.h` defines. Any build of these renderers (Makefile, CMake, a Visual Studio project) has to add `code/renderer` or `code/renderervk` to the include path for the `renderercommon` files; the ones in this repository do. `code/renderer2` (OpenGL2, no longer built) keeps its own copies.

A build folder made before a file moved into `code/renderercommon` still lists the old path in its `.d` dependency files, so its next `make` stops with "No rule to make target ...". Run `make clean` (or delete the `.d` files of the moved sources) once after updating past such a move. (`-MP` keeps moved headers from doing this, but not moved `.c` files.) A CMake build folder lists `code/renderercommon` when it is configured, so re-run `cmake` on it after such a move.

---

### game QVMs (qagame, cgame, ui)

The game code (`code/game`, `code/cgame`, `code/q3_ui`, see `code/GAME_SOURCE.md`) is built with q3lcc/q3asm, which the build compiles first.

* `make qvm` builds `build/release-<platform>-<arch>/baseq3/vm/{qagame,cgame,ui}.qvm`
* `make qvm-pk3` also packs them as `baseq3/zz-quake3e-game.pk3`, which sorts after the retail paks and overrides their QVMs; copy it to `baseq3` in your homepath or basepath
* `make BUILD_GAME_QVM=1` builds the QVMs along with the engine
* CMake: `-DBUILD_GAME_QVM=ON`, target `qvm-pk3`

`zip` is needed for the pk3. Load the QVMs with `vm_game`, `vm_cgame` and `vm_ui` set to 1 or 2 (interpreted or compiled), and `sv_pure 0` unless clients have the same pk3.

---

### HRTF tables (spatial sound)

The spatial sound's HRTF renderers and reflections read HRTF tables, and the engine ships one set: `data/hrtf/sadie2-d1-48k.hrtf`, cooked from SADIE II's D1 (University of York, Apache License 2.0; #340). Every build copies it, with its `LICENSE.txt` and `NOTICE`, into `baseq3/hrtf/` beside the binary, where `s_hrtfData`'s default finds it:

* `make` (and MinGW): `build/release-<platform>-<arch>/baseq3/hrtf/`; `make install DESTDIR=...` installs it as `<DESTDIR>/baseq3/hrtf/`
* CMake: `baseq3/hrtf/` beside the client (the `hrtf_data` target, part of `all`)
* MSVC 2017 (`quake3e.vcxproj`): `code/win32/msvc2017/output/baseq3/hrtf/`. The MSVC 2005 project doesn't copy it.
* macOS: `make-macosx-app.sh` puts it in the bundle's `Contents/MacOS/baseq3/hrtf/`

Without it, the engine plays stereo panning. Keep `LICENSE.txt` and `NOTICE` with the file when you redistribute it. `docs/spatial-audio.md` ("Setting it up") and `tools/audio/README.md` say how to cook other tables.

---

### physics (Jolt)

Rigid-body physics (`code/physics`) wraps [Jolt Physics](https://github.com/jrouwe/JoltPhysics), a git submodule in `code/thirdparty/JoltPhysics`. Clone with `git clone --recurse-submodules`, or in an existing clone run:

`git submodule update --init`

It needs CMake 3.20+ and a C++17 compiler. Jolt is built in its cross-platform deterministic mode (no FMA, nothing beyond SSE4.2 on x86), so results match across compilers and CPUs. `tests/physics/run_physics_tests.py` builds it with each installed compiler at -O0 and -O2 and checks that they agree frame by frame.

The engine links it for the `trap_PhysicsBatch_KQ` extension (see `code/physics/phys_batch.h`). The Makefile builds it through CMake into `build/<config>/physics`; it is on by default and off when cross-compiling. `make USE_JOLT=0` (CMake: `-DUSE_JOLT=OFF`) builds without it, and the extension is then not advertised. The MSVC projects don't build it yet.

---

### Arch Linux

The package `quake3e-git` can either be installed through your favourite AUR helper, or manually using these commands:

Download the snapshot from AUR:

`curl -O https://aur.archlinux.org/cgit/aur.git/snapshot/quake3e-git.tar.gz`

Extract the snapshot:

`tar xfz quake3e-git.tar.gz`

Enter the extracted directory:

`cd quake3e-git`

Build and install `quake3e-git`:

`makepkg -risc`

---

### raspberry pi os

Install the build dependencies:

* apt install libsdl2-dev libxxf86dga-dev libcurl4-openssl-dev

Build with: `make`

Copy the resulting binaries from created `build` directory or use command:

`make install DESTDIR=<path_to_game_files>`

---

### macos

The build uses the SDL2 bundled in `code/libsdl/macosx`, and copies it beside the engine binary.

Build with: `make`

As on Linux, the renderers are libraries beside the engine binary, `quake3e_opengl_<arch>.dylib` and `quake3e_vulkan_<arch>.dylib`, and `cl_renderer` picks one (`vulkan` by default; where Vulkan can't start, the engine uses OpenGL, #317). Copy the resulting binary and libraries together from the created `build` directory. `make USE_RENDERER_DLOPEN=0` links one renderer into the engine instead: OpenGL, unless `RENDERER_DEFAULT=vulkan`.

The app bundle that `make-macosx-ub2.sh` builds holds a universal binary for x86_64 and aarch64, and each architecture's renderer libraries, in `quake3e.app/Contents/MacOS`. The engine looks for its renderers there first, then beside the `.app` (#333). `MOLTENVK=<path to libMoltenVK.dylib> ./make-macosx-ub2.sh` puts MoltenVK in the bundle too, with its licence in `Contents/Resources`. MoltenVK's release dylib is universal, so one copy serves both architectures. That copy stays in the build folders until `PLATFORM=darwin ARCH=x86_64 make clean` and `PLATFORM=darwin ARCH=aarch64 make clean` remove it, so a later `make-macosx-ub2.sh` without `MOLTENVK` still bundles it.

A macOS build folder from before #294, or one that `make-macosx-ub2.sh` built before #333, has objects built for a linked-in renderer, so the renderer libraries fail to link in it (undefined symbols such as `_Com_Error`): run `make clean` in it once.

The Vulkan renderer runs on MoltenVK, which macOS doesn't come with. Any one of these will do:

* `brew install molten-vk`; the engine also looks in `/opt/homebrew/lib`, where Homebrew puts it on Apple silicon
* `libMoltenVK.dylib` from a [MoltenVK release](https://github.com/KhronosGroup/MoltenVK/releases) (`MoltenVK-macos.tar`, in `MoltenVK/MoltenVK/dynamic/dylib/macOS`), put beside the engine binary (beside the file itself, not beside a symlink to it). `make MOLTENVK=<path to libMoltenVK.dylib>` puts it there, with its Apache 2.0 licence as `libMoltenVK-LICENSE.txt`. The licence is by default the release's own `MoltenVK/LICENSE`; for another copy of MoltenVK, name its licence with `MOLTENVK_LICENSE=<path>`.
* the LunarG Vulkan SDK, installed system-wide so that its loader is in `/usr/local/lib`
* any copy of `libMoltenVK.dylib` or of the loader, named by the `SDL_VULKAN_LIBRARY` environment variable

The engine starts in Vulkan by default (`cl_renderer`). If it finds no MoltenVK, the console says so, and the engine uses OpenGL instead (#317).

---

### ppc64le / ppc64 (PowerPC 64-bit)

Install the build dependencies (same as generic linux above), then build with:

`make`

The JIT compiler (`vm_powerpc.c`) supports optional ISA-level optimizations that are enabled automatically based on compiler target flags:

* **ISA 2.07 (POWER8)**: Uses direct-move instructions (`mtvsrwa`, `mfvsrwz`, `xscvdpsxws`) to eliminate memory round-trips in float/int conversions (`OP_CVIF`, `OP_CVFI`)
* **ISA 3.0 (POWER9)**: Uses hardware modulo instructions (`modsw`, `moduw`) to replace 3-instruction sequences for `OP_MODI` and `OP_MODU`

To enable these optimizations, pass the appropriate `-mcpu` flag:

`make CFLAGS='-mcpu=power8'` - enable ISA 2.07 optimizations

`make CFLAGS='-mcpu=power9'` - enable ISA 2.07 + ISA 3.0 optimizations

`make CFLAGS='-mcpu=native'` - auto-detect based on build machine (note: resulting binary may not be portable to older hardware)

Without explicit `-mcpu`, the optimizations depend on the compiler/distro defaults. The JIT gracefully falls back to baseline instruction sequences when the target ISA level is not available.

---

Several Makefile options are available for linux/mingw/macos builds:

`BUILD_CLIENT=1` - build unified client/server executable, enabled by default

`BUILD_SERVER=1` - build dedicated server executable, enabled by default

`USE_SDL=0`- use SDL2 backend for video, audio, input subsystems, enabled by default, enforced for macos

`USE_VULKAN=1` - build vulkan modular renderer, enabled by default

`USE_OPENGL=1` - build opengl modular renderer, enabled by default

`USE_RENDERER_DLOPEN=1` - do not link single renderer into client binary, compile all enabled renderers as dynamic libraries and allow to switch them on the fly via `\cl_renderer` cvar, enabled by default

`RENDERER_DEFAULT=vulkan` - set default value for `\cl_renderer` cvar or use selected renderer for static build for `USE_RENDERER_DLOPEN=0`, valid options are `opengl`, `vulkan`; `vulkan` by default, where the renderer is loaded at run time and falls back to OpenGL when Vulkan can't start (#317); `opengl` with `USE_VULKAN=0`, and for `USE_RENDERER_DLOPEN=0`, whose one renderer has no fallback

`MOLTENVK=<path to libMoltenVK.dylib>` - macOS only: copy MoltenVK beside the engine binary for the Vulkan renderer, with its licence (`MOLTENVK_LICENSE`, see above); unset by default

`USE_SYSTEM_JPEG=0` - use current system JPEG library, disabled by default

Example:

`make BUILD_SERVER=0 USE_RENDERER_DLOPEN=0 RENDERER_DEFAULT=vulkan` - which means do not build dedicated binary, build client with single static vulkan renderer
