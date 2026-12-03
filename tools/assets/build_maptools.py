#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Fetches q3map2 and bspc at pinned commits and builds them (#140, step 1 of #41).

    python3 tools/assets/build_maptools.py                   # into ~/workspace/maptools
    python3 tools/assets/build_maptools.py --prefix DIR

Sources go to DIR/src/<tool>, binaries to DIR/bin/q3map2 and DIR/bin/bspc, each
with a <tool>.commit stamp that tools/assets/cook_map.py checks, and a
<tool>.compiler stamp (gcc's version, or clang's first line), which the
cook records: the output can change with the compiler as well as with the
commit.
An existing checkout is reused only when it is at the pinned commit and has no
local changes; otherwise the build stops. The tools are GPL-2.0-or-later and
stay outside this repository: the pipeline only runs them, it never links or
copies their code (see the licence notes on #41).

The upstream Makefile and SCons builds are not used. Each tool is compiled
straight from its own source list (the vcxproj ClCompile entries for q3map2,
GAME_OBJS in bspc's Makefile) with the upstream optimisation flags
(q3map2 -O2 -fno-strict-aliasing; bspc -O3 -ffast-math -fno-common, without
its -D_FORTIFY_SOURCE=2), plus what current GCC needs: -std=gnu99 (bspc
defines its own 'false' and 'true') and -fpermissive (implicit declarations).

On macOS, gcc is Apple's clang (q3e-coord #9). Clang has no -fpermissive and,
since version 16, makes those diagnostics errors, so they are lowered to
warnings one by one. bspc's q_platform.h knows macOS only on ppc, i386 and
x86_64, so on arm64 the build says what the architecture and byte order are.
Homebrew's libjpeg comes from pkg-config, and unzip.c's zlib from the system.

On Debian and Ubuntu, libxml2 is built with ICU, which includes stdbool.h
and so breaks bytebool.h's own bool; the q3map2 build keeps stdbool.h out (#184).

Needs git, gcc and pkg-config, with glib-2.0, libxml-2.0, libpng and libjpeg
for q3map2 (on macOS, Homebrew's; on Ubuntu, libglib2.0-dev, libxml2-dev,
libpng-dev and libjpeg-dev). Exit status 0 built, 1 failed, 2 setup missing.
"""

import argparse
import os
import platform
import re
import shlex
import shutil
import subprocess
import sys

TOOLS = {
    "q3map2": {
        "url": "https://github.com/TTimo/GtkRadiant.git",
        "branch": "1.6-release",
        "commit": "270af88f3c2471f6773bded0b5760a3115b52965",
        "dir": "GtkRadiant",
    },
    "bspc": {
        "url": "https://github.com/TTimo/bspc.git",
        "branch": "master",
        "commit": "10d23c5ebd042ddc5d03e17de0f560f5076649dc",
        "dir": "bspc",
    },
}

Q3MAP2_PROJECTS = [
    "tools/quake3/common/quake3-common.vcxproj",
    "libs/mathlib/mathlib.vcxproj",
    "libs/l_net/l_net.vcxproj",
    "libs/ddslib/ddslib.vcxproj",
    "libs/picomodel/picomodel.vcxproj",
    "libs/md5lib/md5lib.vcxproj",
    "tools/quake3/q3map2/q3map2.vcxproj",
]


def run(cmd, **kw):
    print("+ " + " ".join(shlex.quote(c) for c in cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def git_out(src, *args):
    return subprocess.run(["git", "-C", src, *args], check=True, capture_output=True, text=True).stdout.strip()


def checkout(prefix, name):
    """Clones the tool at its pinned commit, or checks an existing clone; returns its path."""
    t = TOOLS[name]
    src = os.path.join(prefix, "src", t["dir"])
    if not os.path.isdir(os.path.join(src, ".git")):
        os.makedirs(os.path.dirname(src), exist_ok=True)
        run(["git", "clone", "--quiet", "--branch", t["branch"], t["url"], src])
        run(["git", "-C", src, "checkout", "--quiet", "--detach", t["commit"]])
    head = git_out(src, "rev-parse", "HEAD")
    if head != t["commit"]:
        raise SystemExit(f"{src} is at {head}, not the pinned {t['commit']}; check it out or remove it")
    if git_out(src, "status", "--porcelain", "--untracked-files=no"):
        raise SystemExit(f"{src} has local changes; the pinned build needs a clean checkout")
    return src


def is_clang():
    """On macOS, gcc is Apple's clang."""
    out = subprocess.run(["gcc", "--version"], check=True, capture_output=True, text=True).stdout
    return "clang" in out


def compiler_version():
    if is_clang():
        out = subprocess.run(["gcc", "--version"], check=True, capture_output=True, text=True).stdout
        return out.splitlines()[0].strip()
    out = subprocess.run(["gcc", "-dumpfullversion"], check=True, capture_output=True, text=True).stdout.strip()
    return f"gcc {out}"


def lenient():
    """What the old C needs to build: gcc's -fpermissive. Since clang 16 the
    same diagnostics are errors by default, and -w doesn't lower them."""
    if is_clang():
        return ["-Wno-error=implicit-function-declaration", "-Wno-error=implicit-int",
                "-Wno-error=int-conversion", "-Wno-error=incompatible-function-pointer-types"]
    return ["-fpermissive"]


def has_pkg(name):
    return subprocess.run(["pkg-config", "--exists", name]).returncode == 0


def pkg(flag, *packages):
    out = subprocess.run(["pkg-config", flag, *packages], check=True, capture_output=True, text=True).stdout
    return out.split()


def build_q3map2(src, out):
    sources = []
    for proj in Q3MAP2_PROJECTS:
        with open(os.path.join(src, proj), encoding="utf-8") as f:
            text = f.read()
        folder = os.path.dirname(proj)
        for name in re.findall(r'<ClCompile Include="([^"]+)"', text):
            name = name.replace("\\", "/")
            if name.endswith("l_net_wins.c"):
                name = "l_net_berkeley.c"  # what GtkRadiant's SConscript.lib does off Windows
            sources.append(os.path.join(src, folder, name))
    # on macOS libjpeg by pkg-config: Homebrew's isn't on the default paths
    libs = ("glib-2.0", "libxml-2.0", "libpng") + (("libjpeg",) if sys.platform == "darwin" and has_pkg("libjpeg") else ())
    # Debian and Ubuntu build libxml2 with ICU, whose umachine.h includes
    # stdbool.h; then bytebool.h's 'typedef qboolean bool' fails (#184). So
    # bytebool.h comes first, and gcc's stdbool.h is kept out: bool stays
    # q3map2's qboolean everywhere, as it is where libxml2 has no ICU. (ICU 74
    # includes stdbool.h only for true and false, and in C its UBool is int8_t;
    # no header q3map2 includes uses bool)
    no_stdbool = [] if sys.platform == "darwin" else ["-D_STDBOOL_H", "-include", "bytebool.h"]
    cmd = (["gcc", "-std=gnu99", "-O2", "-fno-strict-aliasing"] + lenient() + no_stdbool + ["-w",
            "-DQ_NO_STLPORT", "-DPOSIX", "-DXWINDOWS",
            # tools/quake3/common first: libs/ has a different cmdlib.h
            "-I" + os.path.join(src, "tools/quake3/common"), "-I" + os.path.join(src, "include"),
            "-I" + os.path.join(src, "libs")]
           + pkg("--cflags", *libs) + sources + ["-o", out] + pkg("--libs", *libs)
           + ([] if "libjpeg" in libs else ["-ljpeg"])
           # unzip.c's zlib: on Linux libxml2's flags bring it, on macOS the system's
           + (["-lz"] if sys.platform == "darwin" else []) + ["-lm", "-lpthread"])
    run(cmd)


def build_bspc(src, out):
    with open(os.path.join(src, "Makefile"), encoding="utf-8") as f:
        text = f.read()
    block = re.search(r"^GAME_OBJS\s*=(.*?)^\s*$", text, re.S | re.M).group(1)
    sources = [os.path.join(src, o[:-2] + ".c") for o in re.findall(r"[\w/]+\.o", block)]
    # its q_platform.h knows macOS only on ppc, i386 and x86_64: say what arm64 is
    apple_arm = ['-DARCH_STRING="arm64"', "-DQ3_LITTLE_ENDIAN"] if sys.platform == "darwin" and platform.machine() == "arm64" else []
    cmd = (["gcc", "-std=gnu99", "-O3", "-ffast-math"] + lenient() + apple_arm + ["-w", "-fno-common",
            "-Dstricmp=strcasecmp", "-DCom_Memcpy=memcpy", "-DCom_Memset=memset",
            "-DMAC_STATIC=", "-DQDECL=", "-DLINUX", "-DBSPC",
            "-I" + src, "-I" + os.path.join(src, "deps")]
           + sources + ["-o", out, "-lm", "-lpthread"])
    run(cmd)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--prefix", default="~/workspace/maptools", help="where src/ and bin/ go")
    ap.add_argument("--only", choices=sorted(TOOLS), help="build one tool")
    args = ap.parse_args()
    prefix = os.path.abspath(os.path.expanduser(args.prefix))
    for need in ("git", "gcc", "pkg-config"):
        if not shutil.which(need):
            print(f"{need} not found", file=sys.stderr)
            return 2
    bindir = os.path.join(prefix, "bin")
    os.makedirs(bindir, exist_ok=True)
    builders = {"q3map2": build_q3map2, "bspc": build_bspc}
    try:
        for name in [args.only] if args.only else sorted(TOOLS):
            src = checkout(prefix, name)
            out = os.path.join(bindir, name)
            tmp = out + ".tmp"
            builders[name](src, tmp)
            os.replace(tmp, out)
            with open(out + ".commit", "w", encoding="utf-8") as f:
                f.write(TOOLS[name]["commit"] + "\n")
            with open(out + ".compiler", "w", encoding="utf-8") as f:
                f.write(compiler_version() + "\n")
            print(f"built {out} from {TOOLS[name]['url']} at {TOOLS[name]['commit']}")
    except subprocess.CalledProcessError as e:
        print(f"failed: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
