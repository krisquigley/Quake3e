#!/usr/bin/env python3
"""
The audio tests that need no retail Quake 3 data, for CI (and for a machine
without it). Runs groups of run_audio_tests.py on a game folder made from
this repository alone:

  - pak0.pk3 in a basegame of its own ("ciboot", so the engine doesn't look
    for id's pak files): a stub default.cfg, this repo's QVMs (make qvm-pk3),
    and a test sound generated here (pink noise with a decay, fixed seed)
    in place of the retail footstep;
  - the engine is started with +set fs_basegame ciboot, and each home
    folder's ciboot is a link to its baseq3, where the harness reads the
    renders.

Groups (--only, several allowed; default all of them):
  imagesource  s_imageSourceTest box: the shoebox rooms against Allen and
               Berkley's images, to float rounding; s_imageSourceTest mover
               (#229) (the A/B half needs q3dm1, the door check q3dm2)
  positional   s_spatialTest: left/right, mirroring, height; with --hrtf-data
               the engine's renderers' ITD and ILD against their tables
  distance     air absorption against ISO 9613-1; one-shot Doppler's pitch
  motion       s_spatialSweepTest: repeatable renders, the tracks reported
  width        s_spatialWidthTest and the wide source's pass (--hrtf-data)
  cost         s_spatialCostTest, reported

Checks against golden hashes are skipped: the hashes in golden.json are of
renders of the retail sound on Kris's and Matt's machines. What runs here
holds on any machine: left/right symmetry, tolerances against the tables
and against ISO 9613-1, Allen and Berkley to float rounding, and the same
render twice giving the same bytes.

    make release qvm-pk3
    tests/audio/run_retail_free.py [--hrtf-data D1.hrtf] [--steamaudio libphonon.so] [--json out.json]

Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import json
import os
import re
import shutil
import sys
import tempfile
import zipfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import run_audio_tests as rat  # noqa: E402

BASEGAME = "ciboot"
SOUND = "sound/ci/burst.wav"
SOUND_RATE = 48000
GROUPS = ("imagesource", "positional", "distance", "motion", "width", "cost")


def burst_wav():
    """0.5 s of pink noise at 48 kHz with a 5 ms attack and a 100 ms decay,
    as 16-bit mono PCM; the same bytes on every machine (PCG64, seed 1)."""
    n = SOUND_RATE // 2
    white = np.random.Generator(np.random.PCG64(1)).standard_normal(n)
    spec = np.fft.rfft(white)
    f = np.fft.rfftfreq(n, 1.0 / SOUND_RATE)
    spec[1:] /= np.sqrt(f[1:] / f[1])
    spec[0] = 0
    x = np.fft.irfft(spec, n)
    t = np.arange(n) / SOUND_RATE
    x *= np.minimum(t / 0.005, 1.0) * np.exp(-t / 0.1)
    pcm = np.round(x / np.abs(x).max() * 0.7 * 32767).astype("<i2").tobytes()
    fmt = (1).to_bytes(2, "little") + (1).to_bytes(2, "little") + SOUND_RATE.to_bytes(4, "little") \
        + (SOUND_RATE * 2).to_bytes(4, "little") + (2).to_bytes(2, "little") + (16).to_bytes(2, "little")
    body = b"WAVE" + b"fmt " + len(fmt).to_bytes(4, "little") + fmt + b"data" + len(pcm).to_bytes(4, "little") + pcm
    return b"RIFF" + len(body).to_bytes(4, "little") + body


def make_base(work, qvm_pk3):
    """<work>/base: ciboot/pak0.pk3, and baseq3 a link to ciboot, where the
    harness reads the test sound for its placement checks."""
    base = os.path.join(work, "base")
    game = os.path.join(base, BASEGAME)
    os.makedirs(game, exist_ok=True)
    with zipfile.ZipFile(qvm_pk3) as src, zipfile.ZipFile(os.path.join(game, "pak0.pk3"), "w", zipfile.ZIP_DEFLATED) as z:
        for name in src.namelist():
            z.writestr(name, src.read(name))
        z.writestr("default.cfg", "// retail-free test data (tests/audio/run_retail_free.py)\n")
        z.writestr(SOUND, burst_wav())
    link = os.path.join(base, "baseq3")
    if not os.path.lexists(link):
        os.symlink(BASEGAME, link)
    return base


def patch_harness(rows):
    run_engine = rat.run_engine

    def run_engine_ciboot(args, home, extra, audio_device=False, timeout=None):
        os.makedirs(os.path.join(home, "baseq3"), exist_ok=True)
        if not os.path.lexists(os.path.join(home, BASEGAME)):
            os.symlink("baseq3", os.path.join(home, BASEGAME))
        return run_engine(args, home, ["+set", "fs_basegame", BASEGAME] + extra, audio_device, timeout)

    add = rat.Results.add

    def add_row(self, name, status, detail=""):
        # SADIE II D1's front direction is about 0.45 dB louder in the right
        # ear, so with it (the engine's renderers, and Steam Audio with the
        # cooked SOFA) "front is centred" (5%) measures the set, not the
        # renderer, and passes or fails with the sound's spectrum (the retail
        # footstep gives 5.0%). The engine's renderers' "front: ITD and ILD
        # as in the tables" holds them to the set's own front within 0.1 dB,
        # so here this one is reported, not checked. spatial-sofa has no such
        # check: there only the mirroring and left/right checks remain.
        if status == "FAIL" and re.fullmatch(r"\[spatial-(voice|hoa5|sofa)\] front is centred", name):
            status, detail = "XFAIL", detail + " (the HRTF set's own asymmetry; see 'front: ITD and ILD as in the tables')"
        rows.append(dict(name=name, status=status, detail=detail))
        add(self, name, status, detail)

    rat.run_engine = run_engine_ciboot
    rat.POSITIONAL_SOUND = SOUND
    rat.Results.add = add_row
    # no golden table: the goldens are of the retail sound, per machine
    rat.load_golden = lambda build: ({}, {})
    # its A/B half plays in q3dm1
    rat.test_imagesource_ab = lambda args, work, results: results.add(
        "image sources A/B", "SKIP", "needs q3dm1 (retail data); run tests/audio/run_audio_tests.py locally")


def main():
    _, engine = rat.host_build()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", default=engine, help=f"client binary (default {engine})")
    ap.add_argument("--qvm-pk3", default=os.path.join(os.path.dirname(engine), "baseq3", "zz-quake3e-game.pk3"),
                    help="this repo's QVMs (make qvm-pk3)")
    ap.add_argument("--only", action="append", choices=GROUPS, help="a group to run (repeatable; default all)")
    ap.add_argument("--hrtf-data", default=os.environ.get("HRTF_DATA"), help="HRTF tables (tools/audio/hrtf_cook.py)")
    ap.add_argument("--steamaudio", default=os.environ.get("STEAMAUDIO_LIB"), help="libphonon.so, libphonon.dylib or phonon.dll")
    ap.add_argument("--hrtf-file", default=os.environ.get("HRTF_FILE"), help="SOFA file for Steam Audio (needs --steamaudio)")
    ap.add_argument("--workdir", help="where to put the game folder, homes and renders (default: temporary)")
    ap.add_argument("--json", help="write every result row here")
    ap.add_argument("--timeout", type=int, default=600)
    args = ap.parse_args()

    for what, path in (("engine", args.engine), ("QVM pk3", args.qvm_pk3)):
        if not os.path.exists(path):
            print(f"{what} not found: {path} (make release qvm-pk3)")
            sys.exit(2)
    work = args.workdir or tempfile.mkdtemp(prefix="q3e-audio-ci-")
    os.makedirs(work, exist_ok=True)
    base = make_base(work, args.qvm_pk3)
    rows = []
    patch_harness(rows)

    status = 0
    for group in args.only or GROUPS:
        argv = ["run_audio_tests.py", "--engine", args.engine, "--basepath", base, "--only", group,
                "--workdir", os.path.join(work, group), "--timeout", str(args.timeout)]
        for opt, value in (("--hrtf-data", args.hrtf_data), ("--steamaudio", args.steamaudio), ("--hrtf-file", args.hrtf_file)):
            if value:
                argv += [opt, value]
        print(f"\n=== {group}", flush=True)
        sys.argv = argv
        try:
            rat.main()
        except SystemExit as e:
            if isinstance(e.code, int):
                status = max(status, e.code)
            elif e.code is not None:
                # the harness stops with a message when its setup is missing
                print(f"{group}: {e.code}", file=sys.stderr)
                sys.exit(2)
    if args.json:
        with open(args.json, "w") as f:
            json.dump(rows, f, indent=1)
    failed = [r for r in rows if r["status"] == "FAIL"]
    print(f"\nretail-free audio: {len(rows) - len(failed)} ok, {len(failed)} failed")
    for r in failed:
        print(f"  FAIL {r['name']}: {r['detail'][:300]}")
    if not args.workdir:
        shutil.rmtree(work, ignore_errors=True)
    sys.exit(1 if failed else status)


if __name__ == "__main__":
    main()
