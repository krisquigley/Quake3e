#!/usr/bin/env python3
"""
A Windows build that loads its renderers at run time (#337): the renderer DLLs
beside the engine, and the engine's choice between them on a machine with no
Vulkan driver.

The MSVC build used to link one renderer into the engine. It now builds
quake3e_opengl_<arch>.dll and quake3e_vulkan_<arch>.dll and loads the one
cl_renderer names, with #317's fallback to OpenGL where Vulkan can't start.
CI's Windows runners have no GPU, so they are such a machine. The check runs
in stages and says how far it got:

1. files: the engine and both DLLs, under the names cl_main.c asks for
   (RENDERER_PREFIX "_<renderer>_" ARCH_STRING ".dll"), and the engine holds
   CL_InitRef's format for that name, so it asks for those files (#356);
2. DLLs: each is a PE file for the right machine, and exports GetRefAPI,
   which CL_InitRef looks up;
3. runs (not with --build-only): the engine with no cl_renderer, so the
   build's default, and with the other renderer by name (cl_renderer opengl
   when the default is vulkan, vulkan when it's opengl). Each run's log must
   show:
   - the renderer it chose: OpenGL's or Vulkan's start-up in
     code/win32/win_glimp.c. With OpenGL asked for, OpenGL with no fallback
     line. With Vulkan asked for, either #317's fallback line and OpenGL, or
     Vulkan, where the machine has a driver;
   - the renderer DLL loaded: CL_InitRef's "Initializing Renderer", then the
     DLL's own R_Init, with no "Failed to load renderer".
   What happened after that is reported, not checked: whether the runner can
   open a window, and whether its software OpenGL 1.1 is enough for the
   OpenGL renderer (r_allowSoftwareGL 1, since a runner has no other).
4. with --vulkan-loader, one more run (#356): cl_renderer vulkan with a
   Vulkan loader but no driver, as on a VM or a remote desktop whose drivers
   install the loader but give no device. The engine and its DLLs are copied
   to a folder of their own with the loader beside them as vulkan-1.dll,
   where LoadLibrary looks first, so the build's folder keeps no loader for
   the runs above. VK_DRIVER_FILES and VK_ICD_FILENAMES (the loader's older
   name for it) name a driver file that doesn't exist, so the loader finds
   no driver. Besides stage 3's checks with Vulkan asked for, the log must show
   that loader loading (QVK_Init, code/win32/win_qvk.c), then
   CL_VulkanCanStart saying why Vulkan can't start with one of its two lines
   for a loader with no usable driver (code/client/cl_vulkan.c): it can't
   make an instance, or the instance lists no device. The loader's own
   errors and warnings go to the run's stdout.txt (VK_LOADER_DEBUG).

The game folder holds only a stub default.cfg (fs_basegame ciboot, like
tests/audio/run_retail_free.py's), so no retail data is needed. With no
ui.qvm, start-up ends after the renderer, when the UI module can't load. On
Windows that error waits in a dialog for a click (Sys_Error in
code/win32/win_main.c). So the check reads the log as the engine runs, and
stops the engine after an error, once the log has been quiet for a while, or
at a timeout.

    python tests/renderer/run_renderer_dlls.py --output code/win32/msvc2017/output --arch x86_64 --default vulkan
    python tests/renderer/run_renderer_dlls.py --output code/win32/msvc2017/output --arch x86_64 --default vulkan \
        --vulkan-loader <VulkanRT>/x64/vulkan-1.dll
    python tests/renderer/run_renderer_dlls.py --output code/win32/msvc2017/output --arch arm64 --build-only
    python tests/renderer/run_renderer_dlls.py --output code/win32/msvc2017/output --arch x86_64 --build-only \
        --prefix quake3e-debug --engine quake3e-debug.x64.exe
"""

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import VULKAN_FALLBACK, engine_command, engine_env  # noqa: E402  (tests/common: every harness starts the engine through it)

RENDERERS = ("opengl", "vulkan")
# PE machine types (IMAGE_FILE_MACHINE_*) for ARCH_STRING's Windows values (q_platform.h)
MACHINES = {"x86": 0x014c, "x86_64": 0x8664, "arm64": 0xaa64}
# the MSVC Release client's name for each (TargetName in quake3e.vcxproj)
MSVC_ENGINES = {"x86": "quake3e.exe", "x86_64": "quake3e.x64.exe", "arm64": "quake3e.arm64.exe"}
EXPORT = "GetRefAPI"
GAME = "ciboot"

# the console's lines, from the log (logfile 2 writes each line as it comes)
INIT_RENDERER = "----- Initializing Renderer ----"            # CL_InitRef, before it loads the DLL
LOAD_FAILED = "Failed to load renderer"                       # CL_InitRef, when neither DLL loads
R_INIT = "----- R_Init -----"                                 # the renderer DLL's own R_Init
STARTS = {"opengl": "Initializing OpenGL driver",             # GLimp_Init, code/win32/win_glimp.c
          "vulkan": "Initializing Vulkan subsystem"}          # VKimp_Init, the same file
STARTED = {"opengl": "GL_RENDERER:", "vulkan": "VK_RENDERER:"}  # each renderer, once it has started
ERROR = "ERROR:"                                              # Com_Error's banner
SHUTDOWN = "----- Client Shutdown ("                          # CL_Shutdown, which any fatal error runs
# the run with a Vulkan loader and no driver (--vulkan-loader)
LOADER = "vulkan-1.dll"                                       # the first name QVK_Init loads
LOADED = ("...loading '", "' : success")                      # QVK_Init, around the loader's full path
NO_DRIVER = ("...Vulkan can't make an instance (VkResult ",   # CL_VulkanCanStart, code/client/cl_vulkan.c
             "...Vulkan lists no device")
QUIET = 10              # seconds without a new line before the check stops the engine
GRACE = 3               # seconds after an error, for the log's last lines


class Report:
    def __init__(self):
        self.failed = 0

    def check(self, ok, what):
        print("  [%s] %s" % ("PASS" if ok else "FAIL", what))
        self.failed += not ok
        return ok

    @staticmethod
    def note(what):
        print("  [INFO] %s" % what)


def pe_info(path):
    """(machine, exported names) of a PE file, read from its headers."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:2] != b"MZ":
        raise ValueError("not a PE file")
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        raise ValueError("not a PE file")
    machine, nsections = struct.unpack_from("<HH", data, pe + 4)
    optional_size = struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    pe32_plus = struct.unpack_from("<H", data, optional)[0] == 0x20b
    export_rva = struct.unpack_from("<I", data, optional + (112 if pe32_plus else 96))[0]
    sections = []
    for i in range(nsections):
        size, rva, raw_size, raw = struct.unpack_from("<IIII", data, optional + optional_size + 40 * i + 8)
        sections.append((rva, max(size, raw_size), raw))

    def offset(rva):
        for start, size, raw in sections:
            if start <= rva < start + size:
                return rva - start + raw
        raise ValueError("RVA %#x is in no section" % rva)

    names = []
    if export_rva:
        directory = offset(export_rva)
        count, table = struct.unpack_from("<I", data, directory + 24)[0], struct.unpack_from("<I", data, directory + 32)[0]
        table = offset(table)
        for i in range(count):
            name = offset(struct.unpack_from("<I", data, table + 4 * i)[0])
            names.append(data[name:data.index(b"\0", name)].decode("ascii"))
    return machine, names


def check_files(report, output, engine, prefix, arch):
    print("files in %s" % output)
    ok = report.check(os.path.isfile(engine), "the engine: %s" % os.path.basename(engine))
    dlls = {}
    for renderer in RENDERERS:
        name = "%s_%s_%s.dll" % (prefix, renderer, arch)
        dlls[renderer] = os.path.join(output, name)
        ok &= report.check(os.path.isfile(dlls[renderer]), "%s renderer: %s" % (renderer, name))
    # CL_InitRef's Com_sprintf format, RENDERER_PREFIX "_%s_" REND_ARCH_STRING DLL_EXT:
    # the names the engine asks for, read without running it
    asks = "%s_%%s_%s.dll" % (prefix, arch)
    if os.path.isfile(engine):
        with open(engine, "rb") as f:
            ok &= report.check(asks.encode("ascii") in f.read(), "the engine asks for %s" % asks)
    return ok, dlls


def check_dlls(report, engine, dlls, arch):
    print("PE headers")
    ok = True
    for path in [engine] + list(dlls.values()):
        try:
            machine, names = pe_info(path)
        except (OSError, ValueError, struct.error) as e:
            ok &= report.check(False, "%s: %s" % (os.path.basename(path), e))
            continue
        ok &= report.check(machine == MACHINES[arch], "%s: machine %#06x (%s is %#06x)"
                           % (os.path.basename(path), machine, arch, MACHINES[arch]))
        if path != engine:
            ok &= report.check(EXPORT in names, "%s exports %s" % (os.path.basename(path), EXPORT))
    return ok


def make_base(work):
    """<work>/base/ciboot/pak0.pk3 with a stub default.cfg."""
    game = os.path.join(work, "base", GAME)
    os.makedirs(game)
    with zipfile.ZipFile(os.path.join(game, "pak0.pk3"), "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("default.cfg", "// retail-free test data (tests/renderer/run_renderer_dlls.py)\n")
    return os.path.join(work, "base")


def read(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def beside_loader(work, engine, dlls, loader):
    """Copies of the engine and its renderer DLLs in <work>/loader, with the
    Vulkan loader beside them as vulkan-1.dll: (engine, loader) there. The
    engine loads its renderers from its own folder (Sys_DefaultBasePath)."""
    folder = os.path.join(work, "loader")
    os.makedirs(folder)
    for path in [engine] + list(dlls.values()):
        shutil.copy2(path, folder)
    shutil.copy2(loader, os.path.join(folder, LOADER))
    return os.path.join(folder, os.path.basename(engine)), os.path.join(folder, LOADER)


def run_engine(engine, base, home, renderer, timeout, **variables):
    """Starts the engine, with variables in its environment, and stops it
    when it's done: (log, how it ended)."""
    os.makedirs(os.path.join(home, GAME))
    log = os.path.join(home, GAME, "qconsole.log")
    command = engine_command(engine, base, home, renderer) + [
        "+set", "fs_basegame", GAME,
        "+set", "logfile", "2",
        "+set", "r_allowSoftwareGL", "1",
        "+set", "r_fullscreen", "0",
        "+set", "r_mode", "-1", "+set", "r_customwidth", "320", "+set", "r_customheight", "240"]
    with open(os.path.join(home, "stdout.txt"), "w") as out:
        proc = subprocess.Popen(command, cwd=home, stdout=out, stderr=subprocess.STDOUT, env=engine_env(**variables))
        start = changed = time.time()
        size, error_at, ended = -1, None, None
        while ended is None:
            time.sleep(0.5)
            now = time.time()
            text = read(log)
            if len(text) != size:
                size, changed = len(text), now
            if proc.poll() is not None:
                ended = "the engine exited, code %d" % proc.returncode
            elif error_at is None and (any(line.startswith(ERROR) for line in text.splitlines()) or SHUTDOWN in text):
                error_at = now
            elif error_at is not None and now - error_at >= GRACE:
                ended = "stopped by the check after an error or a shutdown (an error waits in a dialog on Windows)"
            elif now - changed >= QUIET:
                ended = "stopped by the check: no new line for %d s" % QUIET
            elif now - start >= timeout:
                ended = "stopped by the check at the %d s timeout" % timeout
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    return read(log), ended


def check_run(report, label, log, ended, wanted):
    """Checks one run's log. wanted is the renderer the run asked for, by
    cl_renderer or by the build's default."""
    print("run: %s" % label)
    lines = log.splitlines()
    report.note(ended)
    if not report.check(bool(log), "the engine wrote its log"):
        return
    started = [r for r in RENDERERS if STARTS[r] in log]
    chose = started[0] if len(started) == 1 else None
    fallback = VULKAN_FALLBACK in log
    report.check(INIT_RENDERER in log, "the client started its renderer")
    report.check(LOAD_FAILED not in log, "no '%s'" % LOAD_FAILED)
    report.check(R_INIT in log, "the renderer DLL loaded and ran R_Init")
    report.check(chose is not None, "it started one renderer: %s" % (", ".join(started) or "none"))
    if wanted == "vulkan" and chose == "vulkan":
        report.note("this machine can start Vulkan, so there was no fallback to check")
    elif wanted == "vulkan":
        report.check(fallback and chose == "opengl", "Vulkan can't start here, so OpenGL: '%s'" % VULKAN_FALLBACK)
    else:
        report.check(chose == "opengl" and not fallback, "OpenGL's DLL started OpenGL directly, with no fallback line")
    if chose and STARTED[chose] in log:
        report.note([l for l in lines if l.startswith(STARTED[chose])][0].strip())
    elif chose:
        report.note("the %s renderer didn't finish starting on this machine (no %s line)" % (chose, STARTED[chose].rstrip(":")))
    errors = [l.strip() for l in lines if l.startswith(ERROR)]
    if errors:
        report.note("start-up ended at: %s" % errors[0])


def check_loader(report, log, loader):
    """The run with a Vulkan loader and no driver, after check_run: the
    loader beside the engine loaded, and CL_VulkanCanStart said why Vulkan
    can't start."""
    lines = [l.strip() for l in log.splitlines()]
    loaded = [l[len(LOADED[0]):-len(LOADED[1])] for l in lines if l.startswith(LOADED[0]) and l.endswith(LOADED[1])]
    report.check(any(os.path.isfile(p) and os.path.samefile(p, loader) for p in loaded),
                 "the loader beside the engine loaded: %s" % (", ".join(loaded) or "no loader loaded"))
    why = [l for l in lines if l.startswith(NO_DRIVER)]
    report.check(bool(why), "Vulkan can't start with this loader and no driver: %s"
                 % (why[0] if why else "neither '%s...' nor '%s'" % NO_DRIVER))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--output", required=True, help="the folder with the engine and its renderer DLLs")
    ap.add_argument("--arch", required=True, choices=sorted(MACHINES), help="ARCH_STRING of the build")
    ap.add_argument("--engine", help="the engine's file name in --output (default: the MSVC Release client's)")
    ap.add_argument("--prefix", default="quake3e", help="RENDERER_PREFIX (default quake3e)")
    ap.add_argument("--default", choices=RENDERERS, help="the build's cl_renderer default, which the run without cl_renderer must choose")
    ap.add_argument("--build-only", action="store_true", help="check the files and PE headers only, without running")
    ap.add_argument("--vulkan-loader", help="a Vulkan loader (vulkan-1.dll) for one more run: cl_renderer vulkan "
                                            "with that loader beside the engine and no Vulkan driver")
    ap.add_argument("--work", help="where the runs keep their logs (default: a new temporary folder)")
    ap.add_argument("--timeout", type=int, default=120, help="seconds a run may take (default 120)")
    args = ap.parse_args()
    if not args.build_only and not args.default:
        ap.error("--default is needed unless --build-only")

    report = Report()
    engine = os.path.join(args.output, args.engine or MSVC_ENGINES[args.arch])
    files_ok, dlls = check_files(report, args.output, engine, args.prefix, args.arch)
    if files_ok:
        check_dlls(report, engine, dlls, args.arch)
    if args.build_only or not files_ok or report.failed:
        print("%s: %d failed" % ("checked the build" if args.build_only else "stopped before the runs", report.failed))
        return 1 if report.failed else 0
    if sys.platform != "win32":
        print("the runs need Windows")
        return 1

    work = os.path.abspath(args.work or tempfile.mkdtemp(prefix="renderer-dlls-"))
    os.makedirs(work, exist_ok=True)
    base = make_base(work)
    engine = os.path.abspath(engine)
    # the build's default, then the other renderer by name: (label, engine,
    # cl_renderer, the renderer asked for, environment, a further check)
    other = [r for r in RENDERERS if r != args.default][0]
    runs = [("no cl_renderer: the build's default, %s" % args.default, engine, None, args.default, {}, None),
            ("cl_renderer %s" % other, engine, other, other, {}, None)]
    # then Vulkan with a loader and no driver: the driver file named is never made
    if args.vulkan_loader:
        copied, loader = beside_loader(work, engine, dlls, args.vulkan_loader)
        no_driver = os.path.join(work, "no-driver.json")
        runs.append(("cl_renderer vulkan, with a Vulkan loader beside the engine and no driver", copied, "vulkan", "vulkan",
                     {"VK_DRIVER_FILES": no_driver, "VK_ICD_FILENAMES": no_driver, "VK_LOADER_DEBUG": "error,warn"},
                     lambda log: check_loader(report, log, loader)))
    for i, (label, binary, asked, wanted, variables, further) in enumerate(runs):
        log, ended = run_engine(binary, base, os.path.join(work, "home%d" % i), asked, args.timeout, **variables)
        check_run(report, label, log, ended, wanted)
        if further:
            further(log)   # an empty log fails these checks too, by name
        start = log.find(INIT_RENDERER)
        if start >= 0:
            print("  log from the renderer's start-up:")
            for line in log[start:].splitlines()[:60]:
                print("    " + line)
    print("%d failed; logs in %s" % (report.failed, work))
    return 1 if report.failed else 0


if __name__ == "__main__":
    sys.exit(main())
