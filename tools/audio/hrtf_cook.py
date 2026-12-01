#!/usr/bin/env python3
"""
HRTF cooker (#8): SimpleFreeFieldHRIR SOFA in; the output's extension picks
what it writes.

.sofa: a copy of the input for Steam Audio (s_hrtfFile), whose HRIRs are
minimum phase, with the magnitude smoothed, and delayed per ear so that the
two ears differ by the input's low-frequency interaural time difference
(ITD). With s_hrtfInterpolation nearest, the engine then renders the input's
ITD with smoothed spectra.
- Onset: each ear starts 2 samples plus half the largest |ITD| in, so the
  input's common delay before the first arrival is removed. That delay is
  latency on every sound (SADIE II D1: 1.70 ms).
- Length and sample type stay those of the input.
- The output is a byte copy of the input with only the values of Data.IR
  replaced. Steam Audio 4.8.1's SOFA reader refuses the file if any
  attribute is rewritten in place (h5py) or if the file is written anew
  (netCDF4 1.7.4), so the processing is recorded in <out.sofa>.txt beside
  it: SADIE II is under the Apache License 2.0, whose section 4(b) asks
  modified files to carry a notice that they were changed.

The processing is in hrtf_dsp.py.

usage: hrtf_cook.py <in.sofa> <out.sofa> [--smooth N] [--report out.json]
Needs numpy and h5py (versions in tools/audio/README.md).
"""

import argparse
import json
import os
import shutil
import sys
import time

import h5py
import numpy as np

import hrtf_dsp as dsp

SOFA_MARGIN = 2     # samples before the earliest ear's start in a .sofa output


class Source:
    """The measured set: HRIRs (directions x 2 ears x taps), rate, the SOFA
    source positions (azimuth, elevation, distance) and the licence text."""

    def __init__(self, path):
        with h5py.File(path, "r") as f:
            convention = f.attrs.get("SOFAConventions", b"")
            convention = convention.decode() if isinstance(convention, bytes) else str(convention)
            if convention != "SimpleFreeFieldHRIR":
                sys.exit(f"{path}: convention {convention!r}, expected SimpleFreeFieldHRIR")
            self.ir = f["Data.IR"][:].astype(np.float64)
            self.rate = float(np.ravel(f["Data.SamplingRate"][:])[0])
            self.pos = f["SourcePosition"][:].astype(np.float64)
            licence = f.attrs.get("License", b"")
            self.licence = licence.decode("utf-8", "replace") if isinstance(licence, bytes) else str(licence)
        if self.ir.ndim != 3 or self.ir.shape[1] != 2:
            sys.exit(f"{path}: Data.IR has shape {self.ir.shape}, expected directions x 2 ears x taps")
        self.path = path
        self.itd = dsp.lowfreq_itd(self.ir, self.rate)

    def side(self):
        """Index of the measured direction nearest 90 degrees to the left."""
        return int(np.argmin(np.hypot(((self.pos[:, 0] - 90 + 180) % 360) - 180, self.pos[:, 1])))


def notice(src, out, steps):
    """The change notice for a file cooked from src (Apache License 2.0, 4(b))."""
    return (f"{os.path.basename(out)} is modified from {os.path.basename(src.path)} by "
            f"tools/audio/hrtf_cook.py (Quake3e) on {time.strftime('%Y-%m-%d')}: {steps}.\n"
            f"The original's licence, from its License attribute, still applies:\n{src.licence}\n")


def steps_done(args):
    return ("minimum phase, "
            + (f"magnitude smoothed over 1/{args.smooth} octave, " if args.smooth else "")
            + "low-frequency ITD kept as per-ear delays, common onset removed")


def write_sofa(src, args):
    """The .sofa output; returns its report."""
    bare = dsp.cook(src.ir, src.rate, np.zeros(src.ir.shape[:2]), args.smooth)
    delay = dsp.ear_delays(src.itd, bare, src.rate, SOFA_MARGIN)
    out = dsp.cook(src.ir, src.rate, delay, args.smooth)
    error = (dsp.lowfreq_itd(out, src.rate) - src.itd) / src.rate * 1e6
    toa = dsp.arrival_times(src.ir)
    report = {
        "itd_error_max_us": float(np.abs(error).max()),
        "itd_error_rms_us": float(np.sqrt((error ** 2).mean())),
        "first_arrival_before_samples": float(toa.min()),
        "first_arrival_after_samples": float(delay.min()),
        "onset_removed_ms": float((toa.min() - delay.min()) / src.rate * 1e3),
    }
    print("ITD error after cooking: max %.1f us, RMS %.1f us" % (report["itd_error_max_us"], report["itd_error_rms_us"]))
    print("first arrival: sample %.2f -> %.2f (%.2f ms of onset removed)"
          % (report["first_arrival_before_samples"], report["first_arrival_after_samples"], report["onset_removed_ms"]))

    tmp = args.output + ".tmp"
    shutil.copyfile(src.path, tmp)
    with h5py.File(tmp, "r+") as f:
        f["Data.IR"][...] = out.astype(f["Data.IR"].dtype)
    os.replace(tmp, args.output)
    with open(args.output + ".txt", "w") as f:
        f.write(notice(src, args.output, steps_done(args)))
    return report


WRITERS = {".sofa": write_sofa}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input")
    ap.add_argument("output", help="output file; its extension (%s) picks the format" % ", ".join(WRITERS))
    ap.add_argument("--smooth", type=int, default=3, help="smooth the magnitude over 1/N octave (0: off)")
    ap.add_argument("--report", help="write the figures below as JSON")
    args = ap.parse_args()
    writer = WRITERS.get(os.path.splitext(args.output)[1].lower())
    if not writer:
        sys.exit(f"{args.output}: unknown output type; expected {', '.join(WRITERS)}")

    src = Source(args.input)
    report = {
        "input": os.path.abspath(args.input),
        "directions": int(src.ir.shape[0]),
        "rate": src.rate,
        "taps": int(src.ir.shape[2]),
        "smoothing_octave_fraction": args.smooth,
        "itd_at_90_deg_us": float(src.itd[src.side()] / src.rate * 1e6),
        "itd_max_us": float(np.abs(src.itd).max() / src.rate * 1e6),
    }
    print("%d directions at %g Hz, %d taps; " % (src.ir.shape[0], src.rate, src.ir.shape[2])
          + ("1/%d-octave smoothing" % args.smooth if args.smooth else "no smoothing"))
    print("low-frequency ITD: %+.0f us at 90 deg, largest %.0f us" % (report["itd_at_90_deg_us"], report["itd_max_us"]))
    report.update(writer(src, args))
    print("wrote", args.output)

    if args.report:
        with open(args.report, "w") as f:
            json.dump(report, f, indent=1)


if __name__ == "__main__":
    main()
