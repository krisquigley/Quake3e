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

.hrtf: the tables the engine's own renderers load (hrtf_tables.py, and the
layout in tools/audio/README.md): the measured directions, minimum-phase
HRIRs with no delay, --taps long (default 128), the per-ear delays, the
triangulation of the directions with its lookup (hrtf_grid.py), Ambisonics
binaural decoders at orders 1, 3 and 5 (MagLS above --transition, default
1.5 kHz; --decoder-taps long, default 128), and the diffuse-field
interaural coherence per ERB band (hrtf_magls.py). The smallest delay is 0;
the change notice goes in the file's NOTE chunk. The report
(hrtf_report.py) gives the interpolation error between measured directions
and the decoders' errors, and the file is read back and checked before the
cooker ends. For sparse and dense sets (hrtf_sparse.py):
- --upsample N: a sparse set resampled to its measured directions plus
  those of an N-point near-uniform grid between them, the new HRIRs blended
  from the measured ones and every ITD from a spherical-harmonic fit;
- --decimate DB,US: a dense set thinned while every direction removed,
  rendered from those kept, stays within DB dB of its spectrum and US us of
  its ITD.

The processing is in hrtf_dsp.py.

usage: hrtf_cook.py <in.sofa> <out.sofa|out.hrtf> [--smooth N] [--taps N]
                   [--transition HZ] [--decoder-taps N] [--report out.json]
                   [--upsample N | --decimate DB,US]
Needs numpy and h5py, and scipy for .hrtf (versions in tools/audio/README.md).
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
import hrtf_magls as magls

SOFA_MARGIN = 2     # samples before the earliest ear's start in a .sofa output
TAPS = 128          # HRIR length in a .hrtf output
# SOFA source positions are read to this many decimals (degrees, metres), so
# that copies of a set that differ only by float rounding cook the same
# tables: SADIE II D1's 2020 and 2024 releases differ by 3e-14 degrees in 72
# azimuths, which moved the last bit of some TINV values (#320)
POSITION_DECIMALS = 9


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
            self.pos = np.round(f["SourcePosition"][:].astype(np.float64), POSITION_DECIMALS)
            licence = f.attrs.get("License", b"")
            self.licence = licence.decode("utf-8", "replace") if isinstance(licence, bytes) else str(licence)
        if self.ir.ndim != 3 or self.ir.shape[1] != 2:
            sys.exit(f"{path}: Data.IR has shape {self.ir.shape}, expected directions x 2 ears x taps")
        self.path = path
        self.itd = dsp.lowfreq_itd(self.ir, self.rate)

    def derived(self, pos, itd, ir=None):
        """A set made from this one: its own directions and ITDs (samples), and
        its HRIRs where they are measured ones (None for a resampled set)."""
        out = object.__new__(Source)
        out.path, out.rate, out.licence = self.path, self.rate, self.licence
        out.pos, out.itd, out.ir = pos, itd, ir
        return out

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
            + "low-frequency ITD kept as per-ear delays, common onset removed"
            + (f", resampled to the measured directions plus those of a {args.upsample}-point grid between them "
               "(HRIRs blended from the measured ones, ITDs from a spherical-harmonic fit)" if args.upsample else "")
            + (", thinned to the directions from which every other renders within %g dB and %g us" % tuple(args.decimate)
               if args.decimate else ""))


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


def write_tables(src, args):
    """The .hrtf output; returns its report."""
    import hrtf_grid as grid      # scipy: needed for .hrtf only
    import hrtf_report as report
    import hrtf_sparse as sparse
    import hrtf_tables as tables
    import nearfield

    spec = dsp.smoothed_minphase(src.ir, src.rate, args.smooth)
    bare = dsp.fade(dsp.delayed(spec, 0.0, src.rate, args.taps))
    dirs = grid.unit_vectors(src.pos)
    full = np.fft.irfft(spec, dsp.NFFT, axis=-1) ** 2
    toa = dsp.arrival_times(src.ir)
    measured = (src, dirs, bare)        # what a resampled or thinned set is checked against
    resampled = None
    if args.upsample:
        check = sparse.upsample_check(dirs, bare, src.itd, src.rate, args.upsample)
        dirs, bare, itd, resampled = sparse.upsample(dirs, bare, src.itd, src.rate, args.upsample)
        resampled["held_out"] = check
        src = src.derived(grid.positions(dirs, np.median(src.pos[:, 2])), itd)
    delay = dsp.ear_delays(src.itd, bare, src.rate, 0.0)
    # the decoders and the coherence they keep come from the densest set there
    # is, the measured one or its upsampling: they don't depend on which
    # directions the tables hold, and those from a thinned set measured worse
    w = magls.quadrature(dirs)
    periods = {n: magls.decoders(dirs, w, bare, delay, src.rate, n, args.transition, args.decoder_taps)
               for n in magls.ORDERS}
    edges = magls.coherence_edges(src.rate)
    coherence = magls.band_coherence(magls.cooked_covariance(bare, delay, w, src.rate, dsp.NFFT), src.rate, edges)
    decoder_report = report.decoders(src, dirs, w, bare, delay, periods, args.transition, args.decoder_taps, magls.LATENCY)
    if args.decimate:
        keep, resampled = sparse.decimate(dirs, bare, delay, src.itd, src.rate, *args.decimate)
        dirs, bare, delay = dirs[keep], bare[keep], delay[keep]
        src = src.derived(src.pos[keep], src.itd[keep], src.ir[keep])
    built = grid.Grid.build(dirs)
    # the near-field shelves for the set's own distance (#13)
    measured_at = float(np.median(src.pos[:, 2]))
    nf_dist, nf_ang, nf_shelves = nearfield.table(measured_at)
    chunks = {
        "NOTE": notice(src, args.output, steps_done(args) + f", {args.taps} taps, Ambisonics decoders at orders "
                       + ", ".join(map(str, magls.ORDERS)) + f" (MagLS above {args.transition:g} Hz)"),
        "DIRS": dirs, "HRIR": bare, "DLAY": delay,
        "TRIS": built.tris, "TNBR": built.nbr, "TINV": built.inv, "CELL": built.cells,
        **{f"DEC{n}": magls.causal(p, args.decoder_taps) for n, p in periods.items()},
        "DLAT": [magls.LATENCY],
        "COHR": np.stack([edges[:-1], edges[1:], coherence], axis=1),
        "NFRD": nf_dist, "NFTH": nf_ang, "NFLD": nf_shelves,
    }
    tables.write(args.output, src.rate, chunks)
    rate, back = tables.read(args.output)

    rep = {
        "hrir_taps": args.taps,
        "energy_past_taps_db": float(10 * np.log10((full[..., args.taps:].sum(-1) / full.sum(-1)).max())),
        "onset_removed_samples": float(toa.min()),
        "measured": report.measured(src, bare, delay),
        "itd_outliers": report.itd_outliers(src, built),
        # between a resampled set's own directions it measures its blends against each other: its check is held_out
        "leave_one_out": None if args.upsample else report.leave_one_out(src, dirs, bare, delay),
        "leave_ring_out": None if args.upsample else report.leave_ring_out(src, dirs, bare, delay),
        "decoders": decoder_report,
        "coherence": report.coherence(measured[0], magls.quadrature(measured[1]), edges, coherence),
        "near_field": {"measured_at_m": measured_at, "nearest_m": float(nf_dist[0]),
                       "shelves_from_ratio_db": nearfield.fit_error(nf_dist, nf_ang, nf_shelves, measured_at)},
        "file": report.file_checks(chunks, back, dirs, built),
    }
    rep["file"]["reads_back_identically"] &= rate == round(src.rate)
    if args.upsample:
        m_src, m_dirs, m_bare = measured
        resampled["decoders_at_measured"] = report.decoders_at(m_src, m_dirs, m_bare, periods, args.decoder_taps)
    if resampled:
        rep["sparse"] = resampled
    print("%d-tap minimum-phase HRIRs: at most %.1f dB of the energy is past the cut; %.2f samples of onset removed"
          % (args.taps, rep["energy_past_taps_db"], rep["onset_removed_samples"]))
    report.print_summary(rep)
    print("near field: each ear's shelf for sources from %.2f m to the set's %.2f m, within %.2f dB of the sphere's ratio"
          % (rep["near_field"]["nearest_m"], measured_at, rep["near_field"]["shelves_from_ratio_db"]))
    if not rep["file"]["reads_back_identically"]:
        os.remove(args.output)
        sys.exit(f"{args.output}: did not read back identically; removed")
    return rep


WRITERS = {".sofa": write_sofa, ".hrtf": write_tables}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input")
    ap.add_argument("output", help="output file; its extension (%s) picks the format" % ", ".join(WRITERS))
    ap.add_argument("--smooth", type=int, default=3, help="smooth the magnitude over 1/N octave (0: off)")
    ap.add_argument("--taps", type=int, default=TAPS, help=".hrtf: HRIR length (default %d)" % TAPS)
    ap.add_argument("--transition", type=float, default=magls.TRANSITION,
                    help=".hrtf: decoders' frequency in Hz from which MagLS replaces least squares (default %g)" % magls.TRANSITION)
    ap.add_argument("--decoder-taps", type=int, default=magls.TAPS, help=".hrtf: decoder length (default %d)" % magls.TAPS)
    ap.add_argument("--report", help="write the figures below as JSON")
    sparse_opts = ap.add_mutually_exclusive_group()
    sparse_opts.add_argument("--upsample", type=int, metavar="N",
                             help=".hrtf: add the directions of an N-point near-uniform grid between the measured ones "
                                  "(for sparse sets; hrtf_sparse.py)")
    sparse_opts.add_argument("--decimate", metavar="DB,US", type=lambda v: [float(x) for x in v.split(",")],
                             help=".hrtf: drop directions while every one dropped renders from the rest within DB dB "
                                  "of its spectrum and US us of its ITD (for dense sets; hrtf_sparse.py)")
    args = ap.parse_args()
    writer = WRITERS.get(os.path.splitext(args.output)[1].lower())
    if not writer:
        sys.exit(f"{args.output}: unknown output type; expected {', '.join(WRITERS)}")
    if (args.upsample or args.decimate) and writer is not write_tables:
        sys.exit("--upsample and --decimate make .hrtf tables; a .sofa output keeps the input's directions")
    if args.decimate and len(args.decimate) != 2:
        sys.exit("--decimate takes two limits: DB,US")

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
