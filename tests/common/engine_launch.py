"""
How the test harnesses start the engine: every run reads only the game data
its harness chose (#210), and leaves the keyboard and mouse to whoever is
using the computer (#270).

engine_command(binary, basepath, homepath, renderer) is the start of an
engine command line: the binary, fs_basepath, fs_homepath, fs_apppath pointed
at an empty folder, in_mouse 0, com_maxfpsUnfocused 0 and cl_renderer. A macOS build also reads the
game folder beside its binary (fs_apppath, files.c under __APPLE__), whatever
fs_basepath is, and make qvm-pk3 puts this repo's QVMs there
(zz-quake3e-game.pk3), over the retail ones (#207). On Linux and Windows
fs_apppath is a cvar nothing reads. With in_mouse 0 the engine never takes
the mouse: IN_Init leaves it unavailable, so the window never grabs it or
puts it in relative mode (code/sdl/sdl_input.c). The harnesses never use the
mouse. A window without the focus runs at most com_maxfpsUnfocused frames a
second, 60 by default (Com_Frame in code/qcommon/common.c), and on macOS a
harness's window never has the focus (engine_env below); with 0 there is no
such cap and com_maxfps applies, focused or not, so a harness that counts
frames ("wait N") gets the frame rate it sets (#300). cl_renderer is opengl
unless the harness names another: the engine's own default is vulkan (#317),
and a harness that doesn't compare renderers keeps the renderer its results
were recorded with. Its client may also run under SDL's offscreen video
driver (headless_video_driver below), which isn't known to make a Vulkan
surface; the engine checks only that Vulkan starts, before the window. Each
'+' command counts towards the 256 the engine runs from its command line
(MAX_CONSOLE_LINES in code/qcommon/common.c); these take 6.

engine_env(**variables) is the engine's environment: this process's, with the
caller's variables over it. On macOS it adds SDL_MAC_BACKGROUND_APP=1, unless
the environment already sets it. Otherwise SDL's Cocoa code makes an engine
started from a terminal a foreground app, so its window comes to the front
and takes the keyboard. With it the window still opens and renders.

A harness that wants this repo's QVMs copies the pk3 into its homepath or
basepath, which every platform reads.

find_engine(dedicated=False) is the engine a harness runs when it isn't
given one: the client, or the dedicated server, in build/. It looks in this
host's own release build first (host_build: the Makefile's name for it, such
as darwin-aarch64 or linux-x86_64), then in the other release-* folders, then
in debug-*; in each, the first file named quake3e* (quake3e.ded* for the
server) that runs: no library or debug symbols, and on Windows an .exe.

headless_client(binary, basepath, homepath, ...) is how a client that needs
no display starts (#304): its environment, and the settings to add after the
harness's own. It runs headless with SDL's offscreen video driver where that
works; the SDL bundled for macOS (code/libsdl/macosx) has no offscreen driver,
so there the client gets SDL's default driver instead, a window that doesn't
take the focus (engine_env above), kept out of fullscreen (r_fullscreen 0;
the engine's default is 1) and, if the harness asks, small. Whether offscreen
works is found once per run (headless_video_driver): the client is started
with it and +quit. Offscreen works if the engine says SDL started it
(OFFSCREEN_STARTED) and nothing failed after; it doesn't if the engine says
the driver is missing or can't make an OpenGL context (OFFSCREEN_FAILED).
With neither, the probe ended before the renderer started (a wrong
basepath, say), or the client doesn't use SDL (Windows' MSVC build, the
native win32 client, ignores SDL_VIDEODRIVER). That gives a note, and on
Windows and macOS, where offscreen can't work (WINDOW_PLATFORMS), a window,
so a client that fails then fails where the probe did, not at GLimp_Init;
elsewhere offscreen. So where offscreen works, as on Linux, nothing changes.

tests/assets/run_asset_tests.py copies these rules (engine_command's
settings, engine_env's, host_build, find_engine, the headless probe and the
Vulkan skip's marker and note) rather than importing them, because
tests/assets is MIT licensed and stands alone (#41): a change here goes
there too.
"""

import glob
import os
import platform
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
NO_APP = "no-app"       # a folder in the home that is never made: no game data beside the binary

# files beside the engine in a build folder that aren't an engine: renderer
# libraries, and Windows' debug symbols and link files
NOT_ENGINE = (".so", ".dll", ".dylib", ".pdb", ".lib", ".exp", ".ilk", ".map")

# the engine's output once SDL has started the offscreen video driver
# (GLimp_SetMode in code/sdl/sdl_glimp.c), and when that driver is missing (the
# SDL bundled for macOS has none) or can't make an OpenGL context
OFFSCREEN_STARTED = 'SDL using driver "offscreen"'
OFFSCREEN_FAILED = ("offscreen not available", "could not load OpenGL subsystem")
# where a probe that shows neither still means a window: Windows' MSVC build
# ignores SDL_VIDEODRIVER, and the SDL bundled for macOS has no offscreen driver
WINDOW_PLATFORMS = ("win32", "darwin")

_video_drivers = {}     # (binary, basepath, extra): the headless client's driver, once per run


def host_build():
    """(name, client binary) of the Makefile's release build for this host.

    Mirrors the Makefile's PLATFORM, ARCH and ARCHEXT, so the name is also
    the golden tables' key where a harness keeps them per build, e.g.
    linux-x86_64 or darwin-aarch64.
    """
    machine = platform.machine().lower()
    arch = {"amd64": "x86_64", "x64": "x86_64", "arm64": "aarch64", "i386": "x86", "i686": "x86"}.get(
        machine, "arm" if machine.startswith("arm") else machine)
    if sys.platform == "darwin":
        plat, ext = "darwin", "." + arch
    elif sys.platform in ("win32", "cygwin", "msys"):
        plat, ext = "mingw64", {"x86_64": ".x64"}.get(arch, "") + ".exe"
    else:
        plat = sys.platform.rstrip("0123456789")
        ext = {"x86_64": ".x64", "x86": ""}.get(arch, "." + arch)
    name = f"{plat}-{arch}"
    return name, os.path.join(REPO, "build", "release-" + name, "quake3e" + ext)


def find_engine(dedicated=False, root=None, configs=("release", "debug")):
    """The client, or with dedicated the dedicated server, in root (default
    this repo's build/), or None. Each config's folders in turn, this host's
    own first (host_build), then the others in name order; in each, the first
    file named quake3e* (quake3e.ded*) that runs."""
    root = root or os.path.join(REPO, "build")
    host = host_build()[0]
    for config in configs:
        own = os.path.join(root, f"{config}-{host}")
        folders = [own] + [d for d in sorted(glob.glob(os.path.join(root, f"{config}-*"))) if d != own]
        for d in folders:
            for p in sorted(glob.glob(os.path.join(d, "quake3e*"))):
                name = os.path.basename(p)
                if not os.path.isfile(p) or name.endswith(NOT_ENGINE) or name.startswith("quake3e.ded") != dedicated:
                    continue
                if name.endswith(".exe") if sys.platform == "win32" else os.access(p, os.X_OK):
                    return p
    return None


def engine_command(binary, basepath, homepath, renderer="opengl"):
    """[binary, fs_basepath, fs_homepath, fs_apppath, in_mouse,
    com_maxfpsUnfocused, cl_renderer]: the start of an engine command line,
    for the caller to extend with its own settings. renderer=None leaves
    cl_renderer at the build's default, for a test of that default."""
    command = [binary,
               "+set", "fs_basepath", basepath,
               "+set", "fs_homepath", homepath,
               # an empty value would not clear it: the engine joins its arguments with spaces
               "+set", "fs_apppath", os.path.join(homepath, NO_APP),
               "+set", "in_mouse", "0",
               # no unfocused cap: com_maxfps applies whether or not the window has the focus
               "+set", "com_maxfpsUnfocused", "0"]
    if renderer is not None:
        # not the build's default (see above)
        command += ["+set", "cl_renderer", renderer]
    return command


def engine_env(**variables):
    """The environment to start the engine with: os.environ and the caller's
    variables, and on macOS SDL_MAC_BACKGROUND_APP=1 (see above)."""
    env = dict(os.environ)
    if sys.platform == "darwin":
        env.setdefault("SDL_MAC_BACKGROUND_APP", "1")
    env.update(variables)
    return env


def headless_video_driver(binary, basepath, homepath, extra=(), timeout=60):
    """SDL_VIDEODRIVER for a client that needs no display: "offscreen" where
    it works, else None (SDL's default driver, a window). Found by starting
    the client once with offscreen and +quit, in homepath, with extra after
    the start of its command line (settings it needs to start at all, such as
    fs_basegame); the answer is kept for the rest of the run."""
    key = (os.path.realpath(binary), os.path.realpath(os.path.expanduser(basepath)), tuple(extra))
    if key not in _video_drivers:
        os.makedirs(homepath, exist_ok=True)
        cmd = engine_command(binary, basepath, homepath) + list(extra) + ["+quit"]
        try:
            out = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 text=True, errors="replace", timeout=timeout,
                                 env=engine_env(SDL_VIDEODRIVER="offscreen", SDL_AUDIODRIVER="dummy")).stdout
        except subprocess.TimeoutExpired as e:
            out = e.stdout or ""
            out = out.decode(errors="replace") if isinstance(out, bytes) else out
        if any(s in out for s in OFFSCREEN_FAILED):
            print("note: SDL has no working offscreen video driver here; "
                  "headless clients use its default driver, so each opens a window", flush=True)
            driver = None
        elif OFFSCREEN_STARTED in out:
            driver = "offscreen"
        else:
            # no SDL video (the native win32 client), or the probe ended before the renderer started
            driver = None if sys.platform in WINDOW_PLATFORMS else "offscreen"
            print(f"note: starting {binary} with +quit didn't show whether SDL's offscreen video driver works; "
                  f"headless clients use {driver or 'a window'}", flush=True)
        _video_drivers[key] = driver
    return _video_drivers[key]


def headless_client(binary, basepath, homepath, extra=(), window=None, **variables):
    """(environment, settings) for a client that needs no display: the
    environment is engine_env(**variables), with SDL_VIDEODRIVER=offscreen
    where that works (headless_video_driver, probed in homepath with extra).
    Where it doesn't, the client opens a window: the settings keep it out of
    fullscreen and, given window=(width, height), that size. Add the settings
    after the harness's own, so they win; with offscreen there are none."""
    driver = headless_video_driver(binary, basepath, homepath, extra)
    if driver:
        return engine_env(SDL_VIDEODRIVER=driver, **variables), []
    settings = ["+set", "r_fullscreen", "0"]
    if window:
        settings += ["+set", "r_mode", "-1", "+set", "r_customwidth", str(window[0]),
                     "+set", "r_customheight", str(window[1])]
    return engine_env(**variables), settings


# the line the engine prints when it loads OpenGL because Vulkan can't start
# here (CL_VULKAN_FALLBACK in code/client/cl_main.c, #317): no MoltenVK on
# macOS (#294), or no Vulkan driver or device anywhere. The lines before it
# say why, so the note points there. A harness skips a Vulkan case that
# prints it, because what ran was OpenGL (#311). Change the two together
VULKAN_FALLBACK = "Vulkan can't start here: using the OpenGL renderer"
VULKAN_FALLBACK_NOTE = "Vulkan can't start here, so the engine used OpenGL: its log says why (tests/README.md)"


def vulkan_missing(output):
    """VULKAN_FALLBACK_NOTE when the engine's output says Vulkan can't start
    here and it loaded OpenGL instead, else None."""
    return VULKAN_FALLBACK_NOTE if VULKAN_FALLBACK in output else None
