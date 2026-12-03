"""
How the test harnesses start the engine, so that every run reads only the game
data its harness chose (#210).

engine_command(binary, basepath, homepath) is the start of an engine command
line: the binary, fs_basepath, fs_homepath, and fs_apppath pointed at an empty
folder. A macOS build also reads the game folder beside its binary
(fs_apppath, files.c under __APPLE__), whatever fs_basepath is, and
make qvm-pk3 puts this repo's QVMs there (zz-quake3e-game.pk3), over the
retail ones (#207). On Linux and Windows fs_apppath is a cvar nothing reads.

A harness that wants this repo's QVMs copies the pk3 into its homepath or
basepath, which every platform reads.
"""

import os

NO_APP = "no-app"       # a folder in the home that is never made: no game data beside the binary


def engine_command(binary, basepath, homepath):
    """[binary, fs_basepath, fs_homepath, fs_apppath]: the start of an engine
    command line, for the caller to extend with its own settings."""
    return [binary,
            "+set", "fs_basepath", basepath,
            "+set", "fs_homepath", homepath,
            # an empty value would not clear it: the engine joins its arguments with spaces
            "+set", "fs_apppath", os.path.join(homepath, NO_APP)]
