#!/usr/bin/env python3
"""Near-field shelves (#13): how a source closer than an HRTF set's measurement
distance changes each ear, as one first-order shelf per ear.

The model is a rigid sphere (Duda and Martens 1998): the pressure at angle
theta from the ear's axis, over the free field at the centre, for a point
source at distance r. Its ratio near over far (the distance variation
function of Kan, Jin and van Schaik 2009) is applied to each ear of the
far-field HRIR. Against the TH Koln KU100 near-field set (Arend, Neidhardt and
Porschmann 2016; Zenodo 4297951, CC BY 4.0) it brings the interaural level
difference at 0.25 m within 2.8 dB RMS, from 7.2 dB with the far-field HRIR
alone, and within 1.2 dB at 0.5 m, from 2.8 dB (--check below).

Each ratio is a first-order shelf, H(s) = G_hi (s + w G_lo / G_hi) / (s + w):
its gain at low frequencies, at high frequencies, and the corner w where its
dB gain is half way. That is within 0.8 dB of the ratio from 0.2 m to 1 m at
every angle, and the check gives the same figures with it as with the ratio.
hrtf_cook.py writes the shelves into the tables for the set's own distance
(chunks NFRD, NFTH, NFLD); the engine designs each ear's filter from them
every block (snd_nearfield.c).

    python3 nearfield.py --check <folder of HRIR_CIRC360_NF*.sofa>

compares, for the horizontal circle at 0.25, 0.5, 0.75 and 1 m, the measured
set with the 1.5 m set as is and with the shelves.
"""

import argparse
import sys

import numpy as np
from scipy.special import eval_legendre, spherical_jn, spherical_yn

HEAD_RADIUS = 0.09      # m; the KU100's fits between 0.0875 and 0.095 within 0.3 dB
SPEED = 343.0           # m/s
NEAREST = 0.2           # m: closer sources take the shelves of this distance
DISTANCES = 16          # from NEAREST to the set's distance, evenly in log distance
ANGLE_STEP = 5          # degrees, 0 (the ear's axis) to 180
FIT_FREQS = np.geomspace(30.0, 20000.0, 60)
FLAT_DB = 0.05          # a ratio this flat is a gain: its corner is unused


def sphere(r, theta, freqs, a=HEAD_RADIUS):
    """Duda and Martens (1998): the pressure on a rigid sphere of radius a at
    angle theta (degrees) from the direction of a point source at distance r,
    over the free field at the centre; complex, per frequency."""
    rho = r / a
    x = np.cos(np.radians(theta))
    out = np.zeros(len(freqs), complex)
    for k, f in enumerate(freqs):
        mu = 2 * np.pi * f * a / SPEED
        m = np.arange(int(mu) + 41)
        h = spherical_jn(m, mu * rho) - 1j * spherical_yn(m, mu * rho)
        hd = spherical_jn(m, mu, derivative=True) - 1j * spherical_yn(m, mu, derivative=True)
        out[k] = -(rho / mu) * np.exp(-1j * mu * rho) * np.sum((2 * m + 1) * eval_legendre(m, x) * h / hd)
    return out


def ratio_db(r, far, theta, freqs):
    """the ear's level at r over at far, dB per frequency (magnitudes: the
    sphere's phase doesn't carry over to a real head)"""
    return 20 * np.log10(np.abs(sphere(r, theta, freqs)) / np.abs(sphere(far, theta, freqs)))


def fit(r, far, theta):
    """(gain at low frequencies dB, gain at high frequencies dB, corner Hz)"""
    d = ratio_db(r, far, theta, FIT_FREQS)
    lo, hi = float(d[0]), float(d[-1])
    if abs(hi - lo) < FLAT_DB:
        return lo, hi, 1000.0
    return lo, hi, float(FIT_FREQS[np.argmin(np.abs(d - 0.5 * (lo + hi)))])


def shelf_db(lo, hi, corner, freqs):
    """the shelf's dB gain per frequency (its analog prototype)"""
    glo, ghi = 10 ** (lo / 20), 10 ** (hi / 20)
    s = 2j * np.pi * np.asarray(freqs, float)
    w = 2 * np.pi * corner
    return 20 * np.log10(np.abs(ghi * (s + w * glo / ghi) / (s + w)))


def table(far):
    """(distances m, angles degrees, shelves [distance][angle][3]) for a set
    measured at far; the last distance is far, where every shelf is flat"""
    near = min(NEAREST, 0.5 * far)
    dist = np.geomspace(near, far, DISTANCES)
    ang = np.arange(0, 181, ANGLE_STEP, dtype=float)
    out = np.zeros((len(dist), len(ang), 3))
    for i, r in enumerate(dist[:-1]):
        for j, t in enumerate(ang):
            out[i, j] = fit(r, far, t)
    out[-1, :, 2] = 1000.0
    return dist, ang, out


def fit_error(dist, ang, shelves, far):
    """the largest difference between the shelves and the ratio, dB, 100 Hz to 16 kHz"""
    f = np.geomspace(100.0, 16000.0, 40)
    worst = 0.0
    for i, r in enumerate(dist[:-1]):
        for j, t in enumerate(ang):
            worst = max(worst, float(np.abs(shelf_db(*shelves[i, j], f) - ratio_db(r, far, t, f)).max()))
    return worst


# ---------------------------------------------------------------------------
# --check: against a measured near-field set

# TH Koln's SOFA files are normalised per distance; these gains restore the
# levels between them (NF_Datasets_Gains_infos.pdf in the Zenodo record)
TH_GAINS = {25: 1.00, 50: 0.33, 75: 0.25, 100: 0.16, 150: 0.095}


def check(folder):
    import h5py

    def load(cm):
        with h5py.File(f"{folder}/HRIR_CIRC360_NF{cm:03d}.sofa", "r") as f:
            az = f["SourcePosition"][:, 0]
            order = np.argsort(az)
            return f["Data.IR"][:][order].astype(np.float64) * TH_GAINS[cm]

    nfft, rate = 4096, 48000.0
    freqs = np.fft.rfftfreq(nfft, 1 / rate)
    centres = 1000.0 * 2.0 ** (np.arange(-7, 13) / 3.0)        # third octaves, 200 Hz to 16 kHz
    bands = [(c / 2 ** (1 / 6), c * 2 ** (1 / 6)) for c in centres]

    def band_db(power):
        return np.stack([10 * np.log10(power[..., (freqs >= lo) & (freqs < hi)].mean(-1) + 1e-20) for lo, hi in bands], -1)

    far = np.fft.rfft(load(150), nfft, axis=-1)
    dirs = np.arange(0, 360, 5)
    print("TH Koln KU100, horizontal circle every 5 degrees, from its 1.5 m set; third octaves 200 Hz to 16 kHz")
    for cm in (25, 50, 75, 100):
        r = cm / 100
        meas = band_db(np.abs(np.fft.rfft(load(cm), nfft, axis=-1)) ** 2)
        for name in ("far field", "shelves"):
            ild, spec = [], []
            for a in dirs:
                ears = []
                for e, axis in ((0, 90.0), (1, -90.0)):
                    gain = np.full(len(freqs), 1.5 / r)
                    if name == "shelves":
                        theta = abs(((a - axis + 180) % 360) - 180)
                        gain = gain * 10 ** (shelf_db(*fit(r, 1.5, theta), np.maximum(freqs, 1.0)) / 20)
                    ears.append(np.abs(far[a, e] * gain) ** 2)
                y = band_db(np.array(ears))
                ild.append((y[0] - y[1]) - (meas[a, 0] - meas[a, 1]))
                spec.append(np.concatenate([y[0] - meas[a, 0], y[1] - meas[a, 1]]))
            ild, spec = np.array(ild), np.array(spec)
            spec -= spec.mean()
            low = np.array([hi <= 1500 for lo, hi in bands])
            print(f"  {r:.2f} m, {name:9s}: interaural level difference {np.sqrt(np.mean(ild ** 2)):.1f} dB RMS "
                  f"({np.sqrt(np.mean(ild[:, low] ** 2)):.1f} below 1.5 kHz), spectrum {np.sqrt(np.mean(spec ** 2)):.1f} dB RMS")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", metavar="FOLDER", help="folder of TH Koln's HRIR_CIRC360_NF*.sofa files")
    ap.add_argument("--table", type=float, metavar="M", help="print the shelves for a set measured at M metres")
    args = ap.parse_args()
    if args.check:
        check(args.check)
    if args.table:
        dist, ang, shelves = table(args.table)
        print(f"shelves within {fit_error(dist, ang, shelves, args.table):.2f} dB of the sphere's ratio")
        for i in (0, len(dist) // 2):
            for j in (0, 18, 36):
                print(f"  {dist[i]:.2f} m, {ang[j]:3.0f} deg: low {shelves[i, j, 0]:+.1f} dB, high {shelves[i, j, 1]:+.1f} dB, corner {shelves[i, j, 2]:.0f} Hz")
    if not args.check and not args.table:
        ap.print_help()
        sys.exit(1)


if __name__ == "__main__":
    main()
