#!/usr/bin/env python3
"""
Quake3e launcher: choose the mod, map, engine build and engine features, then
start the game. A terminal UI on the standard library's curses, so it runs on
Linux and macOS as is; on Windows install curses first (pip install
windows-curses).

    python3 launch.py                    the terminal UI
    python3 launch.py --features         which features this engine build has
    python3 launch.py --print            the command the saved settings give
    python3 launch.py --launch           start with the saved settings, no UI
    python3 launch.py --set mod=cpma --set map=cpm22 --print

The options come from features.json next to this file. Each one maps to
cvars or commands for the engine, and an option whose cvar or command isn't
in the engine binary is shown as not available, so the launcher also tells you
what a build supports. Settings are saved per user (see config_path()).

The engine runs only the first 32 '+' commands of its command line, so the
cvars go into a file the command line runs with +exec (Launch), apart from
those the engine reads while it starts.
"""

import argparse
import glob
import hashlib
import json
import os
import platform
import re
import shlex
import subprocess
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
MANIFEST = os.path.join(HERE, "features.json")
OS = {"Darwin": "darwin", "Windows": "windows"}.get(platform.system(), "linux")
LIB_EXT = {"darwin": ".dylib", "windows": ".dll"}.get(OS, ".so")

# cookers that "also_cooks" names (features.json): the script that cooks a
# file, and where its output goes under build/
HRTF_COOK = os.path.join(REPO, "tools", "audio", "hrtf_cook.py")
COOKERS = {"hrtf_tables": (HRTF_COOK, "hrtf", ".hrtf")}


def cooked_path(cooker, path):
    """Where the cooker writes its copy of path."""
    _, folder, suffix = COOKERS[cooker]
    name = os.path.splitext(os.path.basename(path))[0]
    return os.path.join(REPO, "build", folder, name + suffix)


def cook_stamp(cooker, src):
    """What a cooked file was made from: the scripts beside the cooker and the
    source file's path, size and time. Saved beside the cooked file
    (<file>.stamp); when it differs, the file is cooked again."""
    folder = os.path.dirname(COOKERS[cooker][0])
    h = hashlib.sha1()
    for name in sorted(os.listdir(folder)):
        if name.endswith(".py"):
            with open(os.path.join(folder, name), "rb") as f:
                h.update(name.encode() + b"\0" + f.read())
    st = os.stat(src)
    h.update(f"{os.path.abspath(src)} {st.st_size} {int(st.st_mtime)}".encode())
    return h.hexdigest()


def stamp_of(dst):
    try:
        with open(dst + ".stamp") as f:
            return f.read().strip()
    except OSError:
        return None


# ---------------------------------------------------------------- settings

def config_path():
    if OS == "windows":
        base = os.environ.get("APPDATA", os.path.expanduser("~"))
    else:
        base = os.environ.get("XDG_CONFIG_HOME", os.path.expanduser("~/.config"))
    return os.path.join(base, "quake3e", "launcher.json")


def load_manifest():
    with open(MANIFEST, encoding="utf-8") as f:
        data = json.load(f)
    options = []
    for section in data["sections"]:
        for opt in section["options"]:
            opt["section"] = section["title"]
            options.append(opt)
    return data["sections"], options


def default_value(opt):
    return opt.get("default_by_os", {}).get(OS, opt.get("default"))


def when_holds(when, values):
    """A "when" (features.json) with these option values: a dict holds when
    every option it names has one of its values; a list of dicts, when any one does."""
    if isinstance(when, list):
        return any(when_holds(w, values) for w in when)
    return all(values.get(other) in allowed for other, allowed in when.items())


def saved_value_ok(opt, val):
    """A saved value an option can still take: options and values that are
    gone (Steam Audio's, #340) keep their defaults."""
    if opt["type"] == "toggle":
        return isinstance(val, bool)
    if opt["type"] == "number":
        return isinstance(val, (int, float)) and not isinstance(val, bool)
    if opt["type"] == "choice" and "values" in opt:
        return val in opt["values"]
    return val is None or isinstance(val, str)


def load_settings(options):
    values = {o["id"]: default_value(o) for o in options}
    by_id = {o["id"]: o for o in options}
    try:
        with open(config_path(), encoding="utf-8") as f:
            saved = json.load(f)
        if isinstance(saved, dict):
            values.update({k: v for k, v in saved.items() if k in by_id and saved_value_ok(by_id[k], v)})
    except (OSError, ValueError):
        pass
    return values


def save_settings(values):
    path = config_path()
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(values, f, indent=1, sort_keys=True)


# ---------------------------------------------------------------- the engine's command line

# The engine splits its command line into console lines at each '+' outside
# double quotes and at each line break. A build from before #265 keeps the
# first 32 and drops the rest without a word, and on Windows reads only the
# first 1023 characters of its command line (a fixed buffer in WinMain). Since
# #265 the engine keeps 256 (MAX_CONSOLE_LINES in code/qcommon/common.c) and
# warns past them, and reads the whole line on Windows (code/win32/win_main.c).
# The launcher can't tell which a build is, so it keeps within the older
# limits, below, for every build.
MAX_CONSOLE_LINES = 32
MAX_WINDOWS_CMDLINE = 1023

# the file the launcher writes the options' cvars to, and runs with +exec
LAUNCH_CFG = "q3e-launcher.cfg"
LAUNCH_CFG_HEAD = ("// Written by launch.py (tools/launcher) for the game it starts, which runs it\n"
                   "// with +exec before the commands on its command line. Each launch rewrites it.\n")


def engine_cmdline(params):
    """The command line the engine parses, from its arguments after the binary:
    joined with spaces on Linux and macOS (main in code/unix/unix_main.c), and
    as Python passes them on Windows."""
    if OS == "windows":
        return subprocess.list2cmdline(params)
    return " ".join(params)


def console_lines(cmdline):
    """Every console line the engine makes of a command line, before it drops
    those past MAX_CONSOLE_LINES."""
    lines = []
    quoted = False
    for ch in cmdline:
        if ch == '"':
            quoted = not quoted
        if (ch == "+" and not quoted) or ch in "\r\n":
            lines.append("")
        elif lines:
            lines[-1] += ch
    return lines


def console_words(line):
    """The words of a console line, as the engine's tokenizer splits them: at
    white space, a quoted part as one word without its quotes, and nothing
    after a // comment (Cmd_TokenizeString, code/qcommon/cmd.c)."""
    words = []
    i, n = 0, len(line)
    while i < n and not line.startswith("//", i):
        if line[i] <= " ":
            i += 1
        elif line[i] == '"':
            end = line.find('"', i + 1)
            end = n if end < 0 else end
            words.append(line[i + 1:end])
            i = end + 1
        else:
            end = i
            while end < n and line[end] > " " and line[end] != '"' and not line.startswith("//", end):
                end += 1
            words.append(line[i:end])
            i = end
    return words


def command_line_sets(params):
    """{cvar in lower case: value} of the '+set's in these arguments, as the
    engine applies them while it starts (Com_StartupVariable): the last wins."""
    out = {}
    for line in console_lines(engine_cmdline(params)):
        words = console_words(line)
        if len(words) >= 2 and words[0].lower() == "set":
            out[words[1].lower()] = " ".join(words[2:])
    return out


def engine_homepath(basepath):
    """The engine's fs_homepath when its command line doesn't set it: where it
    keeps its own files, such as q3config.cfg (Sys_DefaultHomePath in
    code/unix/unix_shared.c and code/win32/win_shared.c, then FS_Startup in
    code/qcommon/files.c). Windows builds have no home of their own
    (USE_PROFILES is off), so there it is the game data folder."""
    home = os.environ.get("HOME")
    if OS == "windows" or not home:
        return basepath
    if OS == "darwin":
        return os.path.join(home, "Library", "Application Support", "Quake3")
    return os.path.join(home, ".q3a")


def launch_cfg_path(engine, given):
    """Where LAUNCH_CFG goes: the base game's folder in the engine's home, which
    the engine searches whatever the mod. given: the command line's '+set's."""
    basepath = given.get("fs_basepath") or os.path.dirname(engine)
    homepath = given.get("fs_homepath") or engine_homepath(basepath)
    basegames = [g for g in given.get("fs_basegame", "").split("/") if g]
    return os.path.join(homepath, basegames[-1] if basegames else "baseq3", LAUNCH_CFG)


class Launch:
    """How the launcher starts the engine: a command line of commands, a list
    of [name, args...] each passed as '+name args...', then the user's extra
    arguments as typed. sets, (cvar, value) pairs, go into the file at cfg_path,
    which the commands run with +exec before the commands that follow it."""

    def __init__(self, engine, commands, extra, sets):
        self.engine = engine
        self.commands = commands
        self.extra = extra
        self.sets = sets
        self.args = [engine] + [a for c in commands for a in ["+" + c[0]] + c[1:]] + extra
        self.cfg_path = launch_cfg_path(engine, command_line_sets(self.args[1:]))

    def cfg_text(self):
        return LAUNCH_CFG_HEAD + "".join(f'set {cvar} "{value}"\n' for cvar, value in self.sets)

    def write_cfg(self):
        """Writes the file whole, if the command line runs it."""
        if not self.sets:
            return
        os.makedirs(os.path.dirname(self.cfg_path), exist_ok=True)
        tmp = self.cfg_path + ".tmp"
        # the bytes the engine would have had on its command line: the ANSI code page on Windows
        with open(tmp, "w", encoding="mbcs" if OS == "windows" else "utf-8", newline="\n") as f:
            f.write(self.cfg_text())
        os.replace(tmp, self.cfg_path)

    def problems(self):
        """Reasons the engine wouldn't run all of this launch."""
        out = []
        cmdline = engine_cmdline(self.args[1:])
        n = len(console_lines(cmdline))
        if n > MAX_CONSOLE_LINES:
            out.append(f"The command line has {n} '+' commands, and the engine runs only the first "
                       f"{MAX_CONSOLE_LINES} (MAX_CONSOLE_LINES): fewer bots or extra arguments.")
        if OS == "windows" and len(cmdline) > MAX_WINDOWS_CMDLINE:
            out.append(f"The command line is {len(cmdline)} characters long, and the engine reads only "
                       f"the first {MAX_WINDOWS_CMDLINE} on Windows: fewer bots or extra arguments.")
        for c in self.commands:
            for word in c:
                if any(ch in word for ch in '+"\r\n'):
                    out.append(f"'{word}' has a '+', double quote or line break, at which the engine "
                               f"would split its command line.")
        for cvar, value in self.sets:
            if any(ch in value for ch in '"\r\n'):
                out.append(f"{cvar}: a double quote or line break in '{value}' can't be passed to the engine.")
        return out


# ---------------------------------------------------------------- discovery

def is_client(name):
    return re.fullmatch(r"quake3e(\.[a-z0-9_]+)?(\.exe)?", name) is not None


def is_server(name):
    return re.fullmatch(r"quake3e\.ded(\.[a-z0-9_]+)?(\.exe)?", name) is not None


def find_binary(build, server):
    """Client or dedicated-server binary in build/<build>/, or None."""
    d = os.path.join(REPO, "build", build or "")
    if not build or not os.path.isdir(d):
        return None
    for name in sorted(os.listdir(d)):
        p = os.path.join(d, name)
        if os.path.isfile(p) and (is_server(name) if server else is_client(name)):
            return p
    return None


def list_builds():
    dirs = sorted(glob.glob(os.path.join(REPO, "build", "*")))
    found = [os.path.basename(d) for d in dirs if find_binary(os.path.basename(d), False)
             or find_binary(os.path.basename(d), True)]
    # release builds first
    return sorted(found, key=lambda b: (not b.startswith("release"), b))


# renderer2 (opengl2) is no longer built; ignore a stale library from an old build
RENDERERS = ("opengl", "vulkan")


def list_renderers(build):
    d = os.path.join(REPO, "build", build or "")
    names = set()
    for p in glob.glob(os.path.join(d, "quake3e_*" + LIB_EXT)):
        m = re.fullmatch(r"quake3e_([a-z0-9]+)_.*", os.path.basename(p)[:-len(LIB_EXT)])
        if m and m.group(1) in RENDERERS:
            names.add(m.group(1))
    return sorted(names) or ["opengl"]


def list_mods(basepath):
    base = os.path.expanduser(basepath or "")
    mods = []
    if os.path.isdir(base):
        for name in sorted(os.listdir(base)):
            d = os.path.join(base, name)
            if name.startswith(".") or not os.path.isdir(d):
                continue
            if glob.glob(os.path.join(d, "*.pk3")) or os.path.isdir(os.path.join(d, "vm")):
                mods.append(name)
    if "baseq3" in mods:
        mods.remove("baseq3")
    return ["baseq3"] + mods


_map_cache = {}


def list_maps(basepath, mod):
    base = os.path.expanduser(basepath or "")
    maps = set()
    for game in {"baseq3", mod or "baseq3"}:
        d = os.path.join(base, game)
        for pk3 in glob.glob(os.path.join(d, "*.pk3")):
            key = (pk3, os.path.getmtime(pk3))
            if key not in _map_cache:
                try:
                    with zipfile.ZipFile(pk3) as z:
                        _map_cache[key] = [n[5:-4] for n in z.namelist()
                                           if n.lower().startswith("maps/") and n.lower().endswith(".bsp")
                                           and "/" not in n[5:]]
                except (OSError, zipfile.BadZipFile):
                    _map_cache[key] = []
            maps.update(m.lower() for m in _map_cache[key])
        for bsp in glob.glob(os.path.join(d, "maps", "*.bsp")):
            maps.add(os.path.basename(bsp)[:-4].lower())
    return sorted(maps)


_probe_cache = {}
_found_cache = {}


def binary_strings(path):
    """The engine binary's bytes, to look for cvar and command names in."""
    if not path:
        return b""
    key = (path, os.path.getmtime(path))
    if key not in _probe_cache:
        with open(path, "rb") as f:
            _probe_cache[key] = f.read()
    return _probe_cache[key]


def binary_has(path, name):
    """Whether the file holds name as a C string. Searching the 4 MB engine
    for every option took about 0.1 s a redraw, so the answer is kept until
    the file changes."""
    if not path:
        return False
    key = (path, os.path.getmtime(path), name)
    if key not in _found_cache:
        _found_cache[key] = name.encode() + b"\0" in binary_strings(path)
    return _found_cache[key]


class State:
    """Settings plus everything discovered from the build and the game data."""

    def __init__(self, options, values):
        self.options = options
        self.values = values
        self.refresh()

    def refresh(self):
        v = self.values
        self.builds = list_builds()
        if v.get("build") not in self.builds and self.builds:
            v["build"] = self.builds[0]
        self.client = find_binary(v.get("build"), False)
        self.server = find_binary(v.get("build"), True)
        self.mods = list_mods(v.get("basepath"))
        self.maps = list_maps(v.get("basepath"), v.get("mod"))
        self.renderers = list_renderers(v.get("build"))

    def engine(self):
        return self.server if self.values.get("mode") == "dedicated" else self.client

    def choices(self, opt):
        src = opt.get("source")
        if src:
            return {"builds": self.builds, "mods": self.mods, "maps": self.maps,
                    "renderers": self.renderers}[src]
        return opt.get("values", [])

    def available(self, opt):
        probe = opt.get("probe")
        if not probe:
            return True
        path = self.engine()
        if path and opt.get("probe_in"):
            # a file the build makes next to the engine, such as the game QVM
            path = os.path.join(os.path.dirname(path), opt["probe_in"])
            if not os.path.isfile(path):
                return False
        return binary_has(path, probe)

    def visible(self, opt):
        modes = opt.get("modes")
        if modes and self.values.get("mode") not in modes:
            return False
        return when_holds(opt.get("when", {}), self.values)

    def active(self, opt):
        return self.visible(opt) and self.available(opt)

    def products(self, opt):
        """(cooker, cvar) of each "also_cooks" entry of a path option whose "when" holds,
        each pair once: several entries can make the same file under different conditions."""
        out = []
        for p in opt.get("also_cooks", []):
            if when_holds(p.get("when", {}), self.values) and (p["cooker"], p["set"]) not in out:
                out.append((p["cooker"], p["set"]))
        return out

    def cook(self):
        """Makes the cooked files the command line names; False if one fails."""
        for o in self.options:
            if o["type"] != "path" or not self.active(o):
                continue
            src = os.path.expanduser(self.values.get(o["id"]) or "")
            if not src:
                continue
            for cooker, _ in self.products(o):
                dst = cooked_path(cooker, src)
                stamp = cook_stamp(cooker, src)
                if os.path.exists(dst) and stamp_of(dst) == stamp:
                    continue
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                script = COOKERS[cooker][0]
                print(f"Cooking {src} into {dst}", flush=True)
                if subprocess.call([sys.executable, script, src, dst]) != 0:
                    print(f"Couldn't cook {src}; {os.path.basename(script)} needs numpy, h5py and scipy "
                          "(tools/audio/README.md), or change the option.")
                    return False
                with open(dst + ".stamp", "w") as f:
                    f.write(stamp + "\n")
        return True

    def problems(self):
        """Reasons the game can't start with these settings."""
        out = []
        v = self.values
        if not self.engine():
            what = "dedicated server" if v.get("mode") == "dedicated" else "engine"
            out.append(f"No {what} binary in build/{v.get('build') or '...'} (press B to build).")
        base = os.path.expanduser(v.get("basepath") or "")
        if not os.path.isfile(os.path.join(base, "baseq3", "pak0.pk3")):
            out.append(f"No baseq3/pak0.pk3 in the game data folder {base}.")
        for o in self.options:
            if o["type"] == "path" and self.active(o) and v.get(o["id"]) \
                    and not os.path.exists(os.path.expanduser(v[o["id"]])):
                out.append(f"{o['label']}: file not found.")
        return out + self.launch().problems()

    def launch(self):
        """The Launch for the current settings. The cvars of options marked
        "startup" (features.json), the mod and dedicated are '+set's, which the
        engine applies while it starts. The other options' cvars go into the
        file, which runs, as the '+set's did, before the options' commands, the
        map and the bots. An extra argument's '+set' of an option's cvar wins
        over the option, as it did when the option was a '+set' before it."""
        v = self.values
        mode = v.get("mode")
        startup, sets, cmds = [], [], []
        for o in self.options:
            if not self.active(o):
                continue
            out = startup if o.get("startup") else sets
            val = v.get(o["id"])
            if o["type"] == "toggle":
                val = "1" if val else "0"
            elif o["type"] == "path":
                val = os.path.expanduser(val or "")
                if val:
                    for cooker, cvar in self.products(o):
                        out.append((cvar, cooked_path(cooker, val)))
            elif val is None:
                continue
            val = str(val)
            if "set" in o:
                if o["type"] == "path" and not val:
                    continue
                out.append((o["set"], val))
            for cvar, cv in o.get("set_map", {}).get(val, {}).items():
                out.append((cvar, cv))
            if "cmd" in o and val:
                cmds.append(o["cmd"].format(value=val).split())
        if v.get("mod") and v["mod"] != "baseq3":
            startup.append(("fs_game", v["mod"]))
        if mode == "dedicated":
            startup.append(("dedicated", "1"))
        if mode in ("play", "dedicated") and v.get("map"):
            cmds.append(["map", v["map"]])
            for bot in [b.strip() for b in str(v.get("bots") or "").split(",") if b.strip()]:
                cmds.append(["addbot", bot, str(v.get("bot_skill", 2))])
        extra = shlex.split(v["extra"]) if v.get("extra") else []
        overridden = command_line_sets(extra)
        sets = [(cvar, val) for cvar, val in sets if cvar.lower() not in overridden]
        commands = [["set", cvar, val] for cvar, val in startup] \
            + ([["exec", LAUNCH_CFG]] if sets else []) + cmds
        return Launch(self.engine() or "<engine>", commands, extra, sets)


def format_value(opt, val):
    if opt["type"] == "toggle":
        return "on" if val else "off"
    if val in (None, ""):
        return "(none)"
    return opt.get("labels", {}).get(val, str(val))


def features_report(state):
    lines = [f"Engine:   {state.client or '(not built)'}",
             f"Server:   {state.server or '(not built)'}",
             f"Builds:   {', '.join(state.builds) or '(none)'}",
             f"Renderers: {', '.join(state.renderers)}",
             f"Mods:     {', '.join(state.mods)}",
             f"Maps:     {len(state.maps)} found", ""]
    for o in state.options:
        if o.get("probe"):
            mark = "yes" if state.available(o) else "no "
            where = f" in {o['probe_in']}" if o.get("probe_in") else ""
            lines.append(f"  [{mark}] {o['section']}: {o['label']}  ({o['probe']}{where})")
    return lines


# ---------------------------------------------------------------- running

def run_game(state):
    if not state.cook():
        return -1
    launch = state.launch()
    probs = launch.problems()
    if probs:
        print("Can't launch:", " ".join(probs))
        return -1
    launch.write_cfg()
    print("Starting:", " ".join(shlex.quote(a) for a in launch.args), flush=True)
    if launch.sets:
        print("Settings it runs:", launch.cfg_path, flush=True)
    try:
        return subprocess.call(launch.args, cwd=os.path.dirname(launch.engine))
    except OSError as e:
        print("Couldn't start the engine:", e)
        return -1


def run_build(state):
    if OS == "windows":
        print("Build the engine with the Visual Studio project or MSYS2 make, then come back.")
        return -1
    target = "debug" if (state.values.get("build") or "").startswith("debug") else "release"
    jobs = str(os.cpu_count() or 4)
    print(f"Building: make -j{jobs} {target}", flush=True)
    return subprocess.call(["make", f"-j{jobs}", target], cwd=REPO)


# ---------------------------------------------------------------- terminal UI

def tui(state, sections):
    os.environ.setdefault("ESCDELAY", "25")   # Esc closes pickers without a 1 s wait
    import curses

    rows = []      # option dicts, in screen order (headers are drawn from opt["section"])
    pos = [0]
    message = [""]

    def visible_rows():
        return [o for o in state.options if state.visible(o)]

    def edit_line(scr, y, prompt, text):
        curses.curs_set(1)
        buf = list(text)
        cur = len(buf)
        h, w = scr.getmaxyx()
        while True:
            line = prompt + "".join(buf)
            start = max(0, len(prompt) + cur - (w - 2))
            scr.move(y, 0)
            scr.clrtoeol()
            scr.addstr(y, 0, line[start:start + w - 1], curses.A_BOLD)
            scr.move(y, min(len(prompt) + cur - start, w - 2))
            k = scr.get_wch()
            if k in ("\n", "\r", curses.KEY_ENTER):
                curses.curs_set(0)
                return "".join(buf)
            if k == "\x1b":
                curses.curs_set(0)
                return None
            if k in (curses.KEY_BACKSPACE, "\x7f", "\b"):
                if cur:
                    del buf[cur - 1]
                    cur -= 1
            elif k == curses.KEY_DC:
                if cur < len(buf):
                    del buf[cur]
            elif k == curses.KEY_LEFT:
                cur = max(0, cur - 1)
            elif k == curses.KEY_RIGHT:
                cur = min(len(buf), cur + 1)
            elif k == curses.KEY_HOME:
                cur = 0
            elif k == curses.KEY_END:
                cur = len(buf)
            elif isinstance(k, str) and k.isprintable():
                buf.insert(cur, k)
                cur += 1

    def pick(scr, opt, items):
        """Full-screen list with type-to-filter. Returns the chosen item or None."""
        filt = ""
        sel = 0
        current = state.values.get(opt["id"])
        if current in items:
            sel = items.index(current)
        while True:
            shown = [i for i in items if filt.lower() in format_value(opt, i).lower()]
            sel = max(0, min(sel, len(shown) - 1))
            h, w = scr.getmaxyx()
            scr.erase()
            scr.addstr(0, 0, f"{opt['label']}: type to filter, Enter to choose, Esc to cancel"[:w - 1], curses.A_BOLD)
            scr.addstr(1, 0, f"Filter: {filt}"[:w - 1])
            space = h - 3
            top = max(0, sel - space + 1)
            for i, item in enumerate(shown[top:top + space]):
                attr = curses.A_REVERSE if top + i == sel else 0
                scr.addstr(2 + i, 2, format_value(opt, item)[:w - 3], attr)
            if not shown:
                scr.addstr(2, 2, "(nothing matches)", curses.A_DIM)
            k = scr.get_wch()
            if k in ("\n", "\r", curses.KEY_ENTER):
                return shown[sel] if shown else None
            if k == "\x1b":
                return None
            if k == curses.KEY_UP:
                sel -= 1
            elif k == curses.KEY_DOWN:
                sel += 1
            elif k == curses.KEY_PPAGE:
                sel -= space
            elif k == curses.KEY_NPAGE:
                sel += space
            elif k in (curses.KEY_BACKSPACE, "\x7f", "\b"):
                filt = filt[:-1]
            elif isinstance(k, str) and k.isprintable():
                filt += k
                sel = 0

    def change(opt, step):
        v = state.values
        oid = opt["id"]
        if opt["type"] == "toggle":
            v[oid] = not v.get(oid)
        elif opt["type"] == "number":
            n = int(v.get(oid) or 0) + step * opt.get("step", 1)
            v[oid] = max(opt.get("min", n), min(opt.get("max", n), n))
        elif opt["type"] == "choice":
            items = state.choices(opt)
            if items:
                i = items.index(v[oid]) if v.get(oid) in items else -step
                v[oid] = items[(i + step) % len(items)]
        if oid in ("build", "basepath", "mod", "mode"):
            state.refresh()

    def draw(scr):
        h, w = scr.getmaxyx()
        scr.erase()
        title = "Quake3e launcher"
        eng = state.engine()
        sub = os.path.relpath(eng, REPO) if eng else "engine not built"
        scr.addstr(0, 0, f"{title}  ·  {sub}"[:w - 1], curses.A_BOLD)
        rows[:] = visible_rows()
        pos[0] = max(0, min(pos[0], len(rows) - 1))

        # lines: (text, attr, row index or None)
        lines = []
        last = None
        for i, o in enumerate(rows):
            if o["section"] != last:
                if last is not None:
                    lines.append(("", 0, None))
                lines.append((o["section"].upper(), curses.A_BOLD | curses.A_UNDERLINE, None))
                last = o["section"]
            avail = state.available(o)
            val = format_value(o, state.values.get(o["id"])) if avail else "not in this build"
            if o.get("source") and avail and state.values.get(o["id"]) not in state.choices(o):
                val += "  (not found)"
            label = f"  {o['label']}"
            text = f"{label:<34}{val}"
            attr = curses.A_DIM if not avail else 0
            if i == pos[0]:
                attr |= curses.A_REVERSE
            lines.append((text, attr, i))

        foot = 5
        space = max(1, h - 2 - foot)
        cur_line = next((n for n, l in enumerate(lines) if l[2] == pos[0]), 0)
        top = max(0, cur_line - space + 2)
        for n, (text, attr, _) in enumerate(lines[top:top + space]):
            scr.addstr(1 + n, 0, text[:w - 1].ljust(min(w - 1, 60)) if attr & curses.A_REVERSE else text[:w - 1], attr)

        y = h - foot
        sel = rows[pos[0]] if rows else None
        if sel:
            scr.addstr(y, 0, (sel.get("help") or "")[:w - 1], curses.A_DIM)
        probs = state.problems()
        if message[0]:
            scr.addstr(y + 1, 0, message[0][:w - 1], curses.A_BOLD)
        elif probs:
            scr.addstr(y + 1, 0, ("! " + probs[0])[:w - 1], curses.A_BOLD)
        cmd = " ".join(shlex.quote(a) for a in state.launch().args[1:])
        scr.addstr(y + 2, 0, ("$ " + cmd)[:2 * (w - 1)])
        keys = "↑↓ move  ←→ change  Enter edit/pick  L launch  B build  F features  S save  Q quit"
        scr.addstr(h - 1, 0, keys[:w - 1], curses.A_REVERSE)

    def features_screen(scr):
        lines = features_report(state)
        top = 0
        while True:
            h, w = scr.getmaxyx()
            scr.erase()
            scr.addstr(0, 0, "Engine features (Esc to go back)"[:w - 1], curses.A_BOLD)
            for n, line in enumerate(lines[top:top + h - 2]):
                scr.addstr(1 + n, 0, line[:w - 1])
            k = scr.get_wch()
            if k in ("\x1b", "q", "f", "F", "\n"):
                return
            if k == curses.KEY_DOWN:
                top = min(max(0, len(lines) - h + 2), top + 1)
            elif k == curses.KEY_UP:
                top = max(0, top - 1)

    def main(scr):
        curses.curs_set(0)
        scr.keypad(True)
        try:
            curses.use_default_colors()
        except curses.error:
            pass
        while True:
            draw(scr)
            k = scr.get_wch()
            message[0] = ""
            if not rows:
                continue
            opt = rows[pos[0]]
            if k == curses.KEY_UP:
                pos[0] = max(0, pos[0] - 1)
            elif k == curses.KEY_DOWN:
                pos[0] = min(len(rows) - 1, pos[0] + 1)
            elif k in (curses.KEY_LEFT, curses.KEY_RIGHT, " ") and state.available(opt):
                change(opt, -1 if k == curses.KEY_LEFT else 1)
            elif k in ("\n", "\r", curses.KEY_ENTER) and state.available(opt):
                h, _ = scr.getmaxyx()
                if opt["type"] in ("text", "path"):
                    new = edit_line(scr, h - 4, f"{opt['label']}: ", str(state.values.get(opt["id"]) or ""))
                    if new is not None:
                        state.values[opt["id"]] = new
                        if opt["id"] == "basepath":
                            state.refresh()
                elif opt["type"] == "number":
                    new = edit_line(scr, h - 4, f"{opt['label']}: ", str(state.values.get(opt["id"])))
                    if new is not None and new.strip().lstrip("-").isdigit():
                        n = int(new)
                        state.values[opt["id"]] = max(opt.get("min", n), min(opt.get("max", n), n))
                elif opt["type"] == "choice":
                    new = pick(scr, opt, state.choices(opt))
                    if new is not None:
                        state.values[opt["id"]] = new
                        if opt["id"] in ("build", "mod", "mode"):
                            state.refresh()
                else:
                    change(opt, 1)
            elif k in ("l", "L"):
                probs = state.problems()
                if probs:
                    message[0] = "Can't launch: " + probs[0]
                else:
                    save_settings(state.values)
                    return "launch"
            elif k in ("b", "B"):
                return "build"
            elif k in ("f", "F"):
                features_screen(scr)
            elif k in ("s", "S"):
                save_settings(state.values)
                message[0] = f"Saved to {config_path()}"
            elif k in ("q", "Q"):
                return "quit"
            elif k == curses.KEY_RESIZE:
                pass

    return curses.wrapper(main)


# ---------------------------------------------------------------- entry point

def main():
    ap = argparse.ArgumentParser(description="Choose the mod, map, engine build and features, then start Quake3e.")
    ap.add_argument("--features", action="store_true", help="list the engine features this build has, then exit")
    ap.add_argument("--print", action="store_true",
                    help="print the command line for the settings and the file it runs, then exit")
    ap.add_argument("--launch", action="store_true", help="start the game with the settings, without the UI")
    ap.add_argument("--set", action="append", default=[], metavar="ID=VALUE",
                    help="override a setting for this run (option ids are in features.json)")
    ap.add_argument("--save", action="store_true", help="save the --set values as the new defaults")
    args = ap.parse_args()

    sections, options = load_manifest()
    values = load_settings(options)
    by_id = {o["id"]: o for o in options}
    for item in args.set:
        key, _, val = item.partition("=")
        if key not in by_id:
            sys.exit(f"Unknown option '{key}'. Options: {', '.join(by_id)}")
        t = by_id[key]["type"]
        values[key] = (val.lower() in ("1", "on", "yes", "true")) if t == "toggle" else \
            int(val) if t == "number" else val
    state = State(options, values)
    if args.save:
        save_settings(values)

    if args.features:
        print("\n".join(features_report(state)))
        return 0
    if args.print:
        launch = state.launch()
        print(" ".join(shlex.quote(a) for a in launch.args))
        if launch.sets:
            print(f"\n{launch.cfg_path}, which +exec {LAUNCH_CFG} runs:")
            print(launch.cfg_text(), end="")
        for p in state.problems():
            print("warning:", p, file=sys.stderr)
        return 0
    if args.launch:
        probs = state.problems()
        if probs:
            sys.exit("Can't launch: " + "; ".join(probs))
        return run_game(state)

    try:
        import curses  # noqa: F401
    except ImportError:
        sys.exit("The terminal UI needs curses. On Windows: pip install windows-curses")
    while True:
        action = tui(state, sections)
        if action == "launch":
            code = run_game(state)
            input(f"\nThe game exited (code {code}). Press Enter to return to the launcher...")
        elif action == "build":
            code = run_build(state)
            state.refresh()
            input(f"\nBuild finished (code {code}). Press Enter to return to the launcher...")
        else:
            return 0


if __name__ == "__main__":
    sys.exit(main())
