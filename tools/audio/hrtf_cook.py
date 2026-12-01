#!/usr/bin/env python3
"""
HRTF cooker, first stage (#8): SimpleFreeFieldHRIR SOFA in, SOFA out.

Writes a copy of the input whose HRIRs are minimum phase, with the magnitude
smoothed, and delayed per ear so that the two ears differ by the input's
low-frequency interaural time difference (ITD). Steam Audio loads the output
as it loads the input (s_hrtfFile). With s_hrtfInterpolation nearest, the
engine then renders the input's ITD with smoothed spectra.

- ITD: GCC-PHAT between the two ears below 1.5 kHz, interpolated to 1/8
  sample, per direction. The minimum-phase filters of the two ears also
  differ in low-frequency phase, so the inserted delay is the input's ITD
  minus the ITD of the minimum-phase pair. Per-ear broadband arrival times
  (cross-correlation with the minimum-phase HRIR, Nam, Kolar and Abel 2008)
  are not used: for SADIE II D1 they give 884 us at 90 degrees against a
  low-frequency ITD of 794 us, and they change between neighbouring
  directions.
- Minimum phase: folded real cepstrum on 4096 points.
- Smoothing: power spectrum averaged over 1/N octave (--smooth N, default 3;
  0 keeps the magnitude as measured).
- Onset: each ear starts 2 samples plus half the largest |ITD| in, so the
  input's common delay before the first arrival is removed. That delay is
  latency on every sound (SADIE II D1: 1.70 ms).
- Length and sample type stay those of the input; the last 16 taps are faded
  with a half-Hann window.

The output is a byte copy of the input with only the values of Data.IR
replaced. Steam Audio 4.8.1's SOFA reader refuses the file if any attribute
is rewritten in place (h5py) or if the file is written anew (netCDF4 1.7.4),
so the processing is recorded in <out.sofa>.txt beside it: SADIE II is under
the Apache License 2.0, whose section 4(b) asks modified files to carry a
notice that they were changed.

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

NFFT = 4096
ITD_MAX_FREQ = 1500.0
ITD_UP = 8          # interpolation of the interaural cross-correlation
MARGIN = 2          # samples before the earliest ear's start
FADE = 16           # half-Hann fade over the last taps


def minphase_spectrum(mag):
    """Minimum-phase spectrum on rfft bins of NFFT with the given magnitude."""
    cep = np.fft.irfft(np.log(np.maximum(mag, 1e-8)), NFFT, axis=-1)
    fold = np.zeros_like(cep)
    fold[..., 0] = cep[..., 0]
    fold[..., 1:NFFT // 2] = 2 * cep[..., 1:NFFT // 2]
    fold[..., NFFT // 2] = cep[..., NFFT // 2]
    return np.exp(np.fft.rfft(fold, NFFT, axis=-1))


def arrival_times(ir):
    """Per-ear broadband arrival time in samples: the lag that best aligns
    each HRIR with its minimum-phase version. Reported, not used."""
    spec = np.fft.rfft(ir, NFFT, axis=-1)
    xc = np.fft.irfft(spec * np.conj(minphase_spectrum(np.abs(spec))), NFFT, axis=-1)[..., :ir.shape[-1]]
    k = np.clip(np.argmax(xc, axis=-1), 1, ir.shape[-1] - 2)
    y0, y1, y2 = (np.take_along_axis(xc, (k + o)[..., None], -1)[..., 0] for o in (-1, 0, 1))
    den = y0 - 2 * y1 + y2
    return k + np.clip(np.where(np.abs(den) > 1e-20, 0.5 * (y0 - y2) / np.where(den == 0, 1, den), 0.0), -0.5, 0.5)


def lowfreq_itd(ir, rate):
    """ITD per direction in samples, left arrival minus right (positive: the
    right ear leads), from GCC-PHAT below ITD_MAX_FREQ."""
    n = 2 * ir.shape[-1]
    cross = np.fft.rfft(ir[:, 0], n, axis=-1) * np.conj(np.fft.rfft(ir[:, 1], n, axis=-1))
    cross /= np.abs(cross) + 1e-20
    cross[:, np.fft.rfftfreq(n, 1 / rate) > ITD_MAX_FREQ] = 0
    cc = np.fft.irfft(cross, n * ITD_UP, axis=-1)
    lag = n * ITD_UP // 4
    cc = np.concatenate([cc[:, -lag:], cc[:, :lag + 1]], axis=1)
    return (np.argmax(cc, axis=1) - lag) / ITD_UP


def smooth_power(p, freqs, fraction):
    """Power spectrum averaged over 1/fraction octave around each bin."""
    if not fraction:
        return p
    half = 2 ** (0.5 / fraction)
    lo = np.searchsorted(freqs, freqs / half)
    hi = np.maximum(np.searchsorted(freqs, freqs * half, side="right"), lo + 1)
    c = np.concatenate([np.zeros(p.shape[:-1] + (1,)), np.cumsum(p, axis=-1)], axis=-1)
    return (c[..., hi] - c[..., lo]) / (hi - lo)


def cook(ir, rate, delay, fraction):
    """Minimum-phase HRIRs with smoothed magnitude, each delayed by delay[m, ear] samples."""
    n = ir.shape[-1]
    freqs = np.fft.rfftfreq(NFFT, 1 / rate)
    mag = np.sqrt(smooth_power(np.abs(np.fft.rfft(ir, NFFT, axis=-1)) ** 2, freqs, fraction))
    shifted = minphase_spectrum(mag) * np.exp(-2j * np.pi * freqs * delay[..., None] / rate)
    out = np.fft.irfft(shifted, NFFT, axis=-1)[..., :n]
    out[..., -FADE:] *= np.cos(np.linspace(0, np.pi / 2, FADE)) ** 2
    return out


def write_sofa(src, dst, ir):
    """Copies src to dst and replaces the values of Data.IR in place."""
    shutil.copyfile(src, dst)
    with h5py.File(dst, "r+") as f:
        f["Data.IR"][...] = ir.astype(f["Data.IR"].dtype)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input")
    ap.add_argument("output")
    ap.add_argument("--smooth", type=int, default=3, help="smooth the magnitude over 1/N octave (0: off)")
    ap.add_argument("--report", help="write the figures below as JSON")
    args = ap.parse_args()

    with h5py.File(args.input, "r") as f:
        convention = f.attrs.get("SOFAConventions", b"")
        convention = convention.decode() if isinstance(convention, bytes) else str(convention)
        if convention != "SimpleFreeFieldHRIR":
            sys.exit(f"{args.input}: convention {convention!r}, expected SimpleFreeFieldHRIR")
        ir = f["Data.IR"][:].astype(np.float64)
        rate = float(np.ravel(f["Data.SamplingRate"][:])[0])
        pos = f["SourcePosition"][:].astype(np.float64)
        licence = f.attrs.get("License", b"")
        licence = licence.decode("utf-8", "replace") if isinstance(licence, bytes) else str(licence)
    if ir.ndim != 3 or ir.shape[1] != 2:
        sys.exit(f"{args.input}: Data.IR has shape {ir.shape}, expected directions x 2 ears x taps")

    itd = lowfreq_itd(ir, rate)
    bare = cook(ir, rate, np.zeros(ir.shape[:2]), args.smooth)
    need = itd - lowfreq_itd(bare, rate)
    start = MARGIN + np.abs(need).max() / 2
    delay = np.stack([start + need / 2, start - need / 2], axis=1)
    out = cook(ir, rate, delay, args.smooth)
    error = (lowfreq_itd(out, rate) - itd) / rate * 1e6
    toa = arrival_times(ir)
    side = int(np.argmin(np.hypot(((pos[:, 0] - 90 + 180) % 360) - 180, pos[:, 1])))

    report = {
        "input": os.path.abspath(args.input),
        "directions": int(ir.shape[0]),
        "rate": rate,
        "taps": int(ir.shape[2]),
        "smoothing_octave_fraction": args.smooth,
        "itd_at_90_deg_us": float(itd[side] / rate * 1e6),
        "itd_max_us": float(np.abs(itd).max() / rate * 1e6),
        "itd_error_max_us": float(np.abs(error).max()),
        "itd_error_rms_us": float(np.sqrt((error ** 2).mean())),
        "first_arrival_before_samples": float(toa.min()),
        "first_arrival_after_samples": float(delay.min()),
        "onset_removed_ms": float((toa.min() - delay.min()) / rate * 1e3),
    }
    print("%d directions at %g Hz, %d taps; 1/%d-octave smoothing" % (ir.shape[0], rate, ir.shape[2], args.smooth)
          if args.smooth else "%d directions at %g Hz, %d taps; no smoothing" % (ir.shape[0], rate, ir.shape[2]))
    print("low-frequency ITD: %+.0f us at 90 deg, largest %.0f us; error after cooking: max %.1f us, RMS %.1f us"
          % (report["itd_at_90_deg_us"], report["itd_max_us"], report["itd_error_max_us"], report["itd_error_rms_us"]))
    print("first arrival: sample %.2f -> %.2f (%.2f ms of onset removed)"
          % (report["first_arrival_before_samples"], report["first_arrival_after_samples"], report["onset_removed_ms"]))

    step = ("minimum phase, "
            + (f"magnitude smoothed over 1/{args.smooth} octave, " if args.smooth else "")
            + "low-frequency ITD kept as per-ear delays, common onset removed")
    tmp = args.output + ".tmp"
    write_sofa(args.input, tmp, out)
    os.replace(tmp, args.output)
    with open(args.output + ".txt", "w") as f:
        f.write(f"{os.path.basename(args.output)} is modified from {os.path.basename(args.input)} by "
                f"tools/audio/hrtf_cook.py (Quake3e) on {time.strftime('%Y-%m-%d')}: {step}.\n"
                f"The original's licence, from its License attribute, still applies:\n{licence}\n")
    print("wrote", args.output)

    if args.report:
        with open(args.report, "w") as f:
            json.dump(report, f, indent=1)


if __name__ == "__main__":
    main()
