"""
How the test harnesses start the engine: every run reads only the game data
its harness chose (#210), and leaves the keyboard and mouse to whoever is
using the computer (#270).

engine_command(binary, basepath, homepath) is the start of an engine command
line: the binary, fs_basepath, fs_homepath, fs_apppath pointed at an empty
folder, in_mouse 0 and com_maxfpsUnfocused 0. A macOS build also reads the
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
frames ("wait N") gets the frame rate it sets (#300). Each '+' command counts
towards the 256 the engine runs from its command line (MAX_CONSOLE_LINES in
code/qcommon/common.c); these take 5.

engine_env(**variables) is the engine's environment: this process's, with the
caller's variables over it. On macOS it adds SDL_MAC_BACKGROUND_APP=1, unless
the environment already sets it. Otherwise SDL's Cocoa code makes an engine
started from a terminal a foreground app, so its window comes to the front
and takes the keyboard. With it the window still opens and renders.

A harness that wants this repo's QVMs copies the pk3 into its homepath or
basepath, which every platform reads.

headless_client(binary, basepath, homepath, ...) is how a client that needs
no display starts (#304): its environment, and the settings to add after the
harness's own. It runs headless with SDL's offscreen video driver where that
works; the SDL bundled for macOS (code/libsdl/macosx) has no offscreen driver,
so there the client gets SDL's default driver instead, a window that doesn't
take the focus (engine_env above), kept out of fullscreen (r_fullscreen 0;
the engine's default is 1) and, if the harness asks, small. Whether offscreen
works is found once per run (headless_video_driver): the client is started
with it and +quit, and offscreen counts as working unless the engine says the
driver is missing or can't make an OpenGL context (OFFSCREEN_FAILED). So where
offscreen works, as on Linux, nothing changes.
"""

import os
import subprocess
import sys

NO_APP = "no-app"       # a folder in the home that is never made: no game data beside the binary

# the engine's output when SDL's offscreen video driver is missing (the SDL
# bundled for macOS has none) or can't make an OpenGL context
OFFSCREEN_FAILED = ("offscreen not available", "could not load OpenGL subsystem")

_video_drivers = {}     # (binary, basepath, extra): the headless client's driver, once per run


def engine_command(binary, basepath, homepath):
    """[binary, fs_basepath, fs_homepath, fs_apppath, in_mouse,
    com_maxfpsUnfocused]: the start of an engine command line, for the caller
    to extend with its own settings."""
    return [binary,
            "+set", "fs_basepath", basepath,
            "+set", "fs_homepath", homepath,
            # an empty value would not clear it: the engine joins its arguments with spaces
            "+set", "fs_apppath", os.path.join(homepath, NO_APP),
            "+set", "in_mouse", "0",
            # no unfocused cap: com_maxfps applies whether or not the window has the focus
            "+set", "com_maxfpsUnfocused", "0"]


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
    key = (os.path.realpath(binary), basepath, tuple(extra))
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
        failed = any(s in out for s in OFFSCREEN_FAILED)
        if failed:
            print("note: SDL has no working offscreen video driver here; "
                  "headless clients use its default driver, so each opens a window", flush=True)
        _video_drivers[key] = None if failed else "offscreen"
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
