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
"""

import os
import sys

NO_APP = "no-app"       # a folder in the home that is never made: no game data beside the binary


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
