#!/usr/bin/env python3
"""
The launcher's command line stays within what the engine runs (#262).

The engine runs only the first 32 '+' commands of its command line and drops
the rest without a word, so a launch with many options lost +map: the game
played the intro and asked for a CD key. The launcher now writes the options'
cvars into a file that the command line runs with +exec. These tests build
launches from tools/launcher/features.json with every option available (no
engine build or game data needed) and check:

- every option's cvars reach the engine, once, on the command line or in the file;
- the command line has at most MAX_CONSOLE_LINES '+' commands, and its +exec
  comes after the '+set's and before the options' commands, the map and the bots;
- the guard reports a command line the engine would cut;
- an extra argument's '+set' still wins over an option;
- where the file goes on Linux, macOS and Windows.

    python3 tests/launcher/run_launcher_tests.py
"""

import contextlib
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tools", "launcher"))
import launcher  # noqa: E402

ENGINE = os.path.join(REPO, "build", "test", "quake3e.test")
BASEPATH = os.path.join(REPO, "build", "test", "q3a")
MODES = ["play", "menu", "dedicated", "connect"]


class AllAvailable(launcher.State):
    """Every option available, as with an engine build that has every probe."""

    def refresh(self):
        self.builds, self.mods, self.maps, self.renderers = ["test"], ["baseq3", "cpma"], ["q3dm1"], ["opengl"]
        self.client = self.server = ENGINE

    def available(self, opt):
        return True


def state(**values):
    _, options = launcher.load_manifest()
    v = {o["id"]: launcher.default_value(o) for o in options}
    v.update(basepath=BASEPATH, map="q3dm1", bots="", extra="", hrtf_cook=False)
    v.update(values)
    return AllAvailable(options, v)


def scenarios():
    """Settings that between them make every option active: for each option and
    mode, its own "when" met (each of a list's); and the brief's reproduction with everything on."""
    _, options = launcher.load_manifest()
    out = [dict(mode="play", sound_profile="reflections", reflection_setup="engine", map="q3dm1", bots="sarge"),
           dict(mode="play", sound_profile="reflections-high", reflection_setup="custom", reflection_early="imagesource",
                reflection_order="3", hrtf_renderer="hoa5", vm_mode="qvm", mod="cpma", pure=True, fullscreen=True,
                bots="sarge,doom,major,keel,ranger,visor", near_field=True, ambient_sizes=True)]
    for o in options:
        whens = o.get("when", {})
        for when in whens if isinstance(whens, list) else [whens]:
            for mode in o.get("modes", MODES):
                s = dict(mode=mode, bots="sarge,doom")
                for other, allowed in when.items():
                    s[other] = allowed[0]
                for value in o.get("values", [None]):
                    out.append(dict(s, **({o["id"]: value} if value is not None else {})))
    return out


def option_cvars(st, o):
    """The cvars an active option sets with the current values."""
    v = st.values.get(o["id"])
    val = ("1" if v else "0") if o["type"] == "toggle" else str(v)
    cvars = [o["set"]] if "set" in o and (o["type"] != "path" or v) else []
    cvars += list(o.get("set_map", {}).get(val, {}))
    if o["type"] == "path" and v:
        cvars += [cvar for _, cvar in st.products(o)]
    return cvars


class CommandLine(unittest.TestCase):

    def test_every_option_within_the_limit(self):
        """Each scenario: within the limit, every option's cvars passed once, and the order kept."""
        seen = set()
        for values in scenarios():
            st = state(**values)
            launch = st.launch()
            with self.subTest(values=values):
                self.assertEqual(launch.problems(), [])
                lines = launcher.console_lines(launcher.engine_cmdline(launch.args[1:]))
                self.assertLessEqual(len(lines), launcher.MAX_CONSOLE_LINES)
                names = [launcher.console_words(l)[0] for l in lines]

                passed = [c[1] for c in launch.commands if c[0] == "set"] + [c for c, _ in launch.sets]
                self.assertEqual(len(passed), len(set(p.lower() for p in passed)), "a cvar passed twice")
                for o in st.options:
                    if st.active(o):
                        for cvar in option_cvars(st, o):
                            self.assertIn(cvar, passed, o["id"])
                            seen.add(o["id"])
                            on_line = cvar in [c[1] for c in launch.commands if c[0] == "set"]
                            self.assertEqual(on_line, bool(o.get("startup")), cvar)
                        if "cmd" in o:
                            self.assertIn(o["cmd"].split()[0], names)
                            seen.add(o["id"])

                # every '+set' first, then +exec, then the commands in the old order
                if launch.sets:
                    self.assertIn("exec", names)
                    first_cmd = next((i for i, n in enumerate(names) if n not in ("set", "exec")), len(names))
                    self.assertEqual(names.index("exec"), first_cmd - 1)
                    self.assertNotIn("set", names[names.index("exec"):])
                    self.assertEqual(launcher.console_words(lines[names.index("exec")])[1], launcher.LAUNCH_CFG)
                cmds = [n for n in names if n not in ("set", "exec")]
                expect = [o["cmd"].split()[0] for o in st.options if st.active(o) and "cmd" in o]
                if values["mode"] in ("play", "dedicated"):
                    expect += ["map"] + ["addbot"] * len(values["bots"].split(","))
                self.assertEqual(cmds, expect)
        _, options = launcher.load_manifest()
        unseen = [o["id"] for o in options if (o.get("set") or o.get("set_map") or o.get("cmd")) and o["id"] not in seen]
        self.assertEqual(unseen, [], "options no scenario made active: add a scenario")

    def test_when_any(self):
        """A list "when" holds when any of its entries does: the early part's
        controls show wherever the image sources play, and nowhere else (#275)."""
        cases = [(dict(reflection_setup="engine"), True),
                 (dict(reflection_setup="imagesource"), True),
                 (dict(reflection_setup="steamaudio"), False),
                 (dict(reflection_setup="custom", reflection_early="imagesource"), True),
                 (dict(reflection_setup="custom", reflection_early="steamaudio"), False),
                 (dict(reflection_setup="custom", reflection_early="none"), False),
                 (dict(sound_profile="hrtf", reflection_setup="engine"), False)]
        for values, shown in cases:
            st = state(**dict(dict(mode="play", sound_profile="reflections"), **values))
            for oid in ("reflection_early_tone", "reflection_early_level"):
                with self.subTest(option=oid, values=values):
                    self.assertEqual(st.visible(next(o for o in st.options if o["id"] == oid)), shown)

    def test_reproduction(self):
        """The command that lost +map (#262): 36 '+' commands before, now a few."""
        launch = state(mode="play", sound_profile="reflections", reflection_setup="engine",
                       mod="baseq3", map="q3dm1", bots="sarge").launch()
        plus = [a for a in launch.args if a.startswith("+")]
        self.assertLessEqual(len(plus), 10)
        self.assertEqual(plus[-4:], ["+exec", "+s_profile", "+map", "+addbot"])
        self.assertIn(("s_reflectionEngine", "engine"), launch.sets)
        self.assertIn('set s_reflectionEngine "engine"\n', launch.cfg_text())

    def test_guard(self):
        """Too many '+' commands: a problem, so the launcher won't start it."""
        st = state(mode="play", sound_profile="classic", bots=",".join(f"bot{i}" for i in range(40)))
        self.assertTrue(any("MAX_CONSOLE_LINES" in p for p in st.problems()))
        with mock.patch.object(launcher.subprocess, "call") as call, contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(launcher.run_game(st), -1)
            call.assert_not_called()
        self.assertEqual(len(launcher.console_lines('+set a 1 +set b "x+y" +map q3dm1\naddbot sarge')), 4)
        self.assertEqual(launcher.console_words('set b "x y" z // note'), ["set", "b", "x y", "z"])

    def test_guard_windows_length(self):
        with mock.patch.object(launcher, "OS", "windows"):
            st = state(mode="play", extra="+set sv_hostname " + "x" * 1100)
            self.assertTrue(any("characters long" in p for p in st.problems()))

    def test_split_values(self):
        """A '+' in a value on the command line would split it; a '"' can't go in the file."""
        self.assertTrue(state(basepath=os.path.join(BASEPATH, "a+b")).launch().problems())
        self.assertTrue(state(sound_profile="hrtf", steamaudio='/x/"lib"').launch().problems())

    def test_extra_set_wins(self):
        launch = state(mode="play", sound_profile="hrtf", extra="+set s_limiter 0 +set r_mode -1").launch()
        self.assertNotIn("s_limiter", [c for c, _ in launch.sets])
        self.assertEqual(launch.args[-6:], ["+set", "s_limiter", "0", "+set", "r_mode", "-1"])

    def test_limits_match_engine(self):
        """The launcher's limits are no larger than the engine source's. They
        are older builds' (#264): this source keeps MAX_CONSOLE_LINES console
        lines, and on Windows the whole command line, not a fixed buffer (#265)."""
        with open(os.path.join(REPO, "code", "qcommon", "common.c"), encoding="utf-8", errors="replace") as f:
            lines = int(re.search(r"#define\s+MAX_CONSOLE_LINES\s+(\d+)", f.read()).group(1))
        self.assertLessEqual(launcher.MAX_CONSOLE_LINES, lines)
        with open(os.path.join(REPO, "code", "qcommon", "q_shared.h"), encoding="utf-8", errors="replace") as f:
            chars = int(re.search(r"#define\s+MAX_STRING_CHARS\s+(\d+)", f.read()).group(1))
        with open(os.path.join(REPO, "code", "win32", "win_main.c"), encoding="utf-8", errors="replace") as f:
            self.assertNotRegex(f.read(), r"sys_cmdline\s*\[")
        self.assertLessEqual(launcher.MAX_WINDOWS_CMDLINE, chars - 1)


class CfgPath(unittest.TestCase):

    def path(self, os_name, home, **values):
        env = {"HOME": home} if home else {}
        with mock.patch.object(launcher, "OS", os_name), mock.patch.dict(os.environ, env, clear=True):
            return state(**values).launch().cfg_path

    def test_per_os(self):
        home = os.path.join(os.sep, "home", "kq")
        self.assertEqual(self.path("linux", home), os.path.join(home, ".q3a", "baseq3", "q3e-launcher.cfg"))
        self.assertEqual(self.path("darwin", home),
                         os.path.join(home, "Library", "Application Support", "Quake3", "baseq3", "q3e-launcher.cfg"))
        # Windows builds keep their files in the game data folder
        self.assertEqual(self.path("windows", None), os.path.join(BASEPATH, "baseq3", "q3e-launcher.cfg"))
        self.assertEqual(self.path("linux", None), os.path.join(BASEPATH, "baseq3", "q3e-launcher.cfg"))

    def test_mod_and_extras(self):
        home = os.path.join(os.sep, "home", "kq")
        # the base game's folder is searched whatever the mod
        self.assertEqual(self.path("linux", home, mod="cpma"), os.path.join(home, ".q3a", "baseq3", "q3e-launcher.cfg"))
        other = os.path.join(os.sep, "tmp", "my home")
        self.assertEqual(self.path("linux", home, extra=f"+set fs_homepath '{other}' +set fs_basegame ciboot"),
                         os.path.join(other, "ciboot", "q3e-launcher.cfg"))

    def test_write_and_print(self):
        """--print shows the command line and the file; a launch writes the file."""
        tmp = tempfile.mkdtemp()
        try:
            env = dict(os.environ, HOME=tmp, XDG_CONFIG_HOME=tmp, APPDATA=tmp)
            out = subprocess.run([sys.executable, os.path.join(REPO, "launch.py"), "--print",
                                  "--set", f"basepath={tmp}", "--set", "mode=play", "--set", "map=q3dm1",
                                  "--set", "bots=sarge"], env=env, capture_output=True, text=True, check=True).stdout
            # with an engine build in this checkout, +s_profile comes between them
            self.assertIn(" +exec q3e-launcher.cfg ", out)
            self.assertIn(" +map q3dm1 +addbot sarge 4\n", out)
            self.assertIn("q3e-launcher.cfg, which +exec q3e-launcher.cfg runs:", out)
            self.assertIn('set sv_pure "0"', out)
            with mock.patch.dict(os.environ, {"HOME": tmp}):
                launch = state(mode="play", sound_profile="hrtf", basepath=tmp,
                               steamaudio=os.path.join(tmp, "a b", "lib")).launch()
                launch.write_cfg()
            self.assertTrue(launch.cfg_path.startswith(tmp))
            with open(launch.cfg_path, encoding="utf-8") as f:
                text = f.read()
            self.assertEqual(text, launch.cfg_text())
            self.assertIn(f'set s_steamAudioLib "{os.path.join(tmp, "a b", "lib")}"\n', text)
            self.assertFalse(os.path.exists(launch.cfg_path + ".tmp"))
        finally:
            shutil.rmtree(tmp)


if __name__ == "__main__":
    unittest.main(verbosity=2)
