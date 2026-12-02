#!/usr/bin/env python3
"""Air absorption (#15): ISO 9613-1, and how closely the engine's filter
follows it (code/client/snd_air.c).

The engine runs each positioned sound through two equal one-pole low-passes
whose pole is set from the distance, so that together they lose ISO's loss
at 10 kHz (AIR_REF_HZ). This compares that, at 48 kHz, with ISO's loss over
200 Hz to 11 kHz (the retail sounds are 22 kHz) and to 16 kHz, and with what
a fourth band in occlusion's filter would do (splits at 500 Hz, 2 kHz and
6 kHz, as SP_Occlude makes them, each band's gain fitted by least squares):

    python3 air.py
"""

import numpy as np

RATE = 48000.0
REF_HZ = 10000.0                    # AIR_REF_HZ
DISTANCES = (4, 8, 16, 32, 42)      # m; 42 m is 1,330 units, where the game's distance law reaches silence


def iso9613_db_per_m(f, temp=20.0, rh=50.0, pa=101.325):
    """ISO 9613-1: the attenuation of a pure tone in air, dB per metre, at
    temp degrees C, rh percent relative humidity and pa kPa"""
    t, t0, t01, pr = temp + 273.15, 293.15, 273.16, 101.325
    h = rh * 10 ** (-6.8346 * (t01 / t) ** 1.261 + 4.6151) * pr / pa
    fro = pa / pr * (24 + 4.04e4 * h * (0.02 + h) / (0.391 + h))
    frn = pa / pr * (t / t0) ** -0.5 * (9 + 280 * h * np.exp(-4.170 * ((t / t0) ** (-1 / 3) - 1)))
    f = np.asarray(f, float)
    return 8.686 * f ** 2 * (1.84e-11 * pr / pa * (t / t0) ** 0.5 + (t / t0) ** -2.5 * (
        0.01275 * np.exp(-2239.1 / t) / (fro + f ** 2 / fro) + 0.1068 * np.exp(-3352.0 / t) / (frn + f ** 2 / frn)))


def pole(metres, rate=RATE):
    """AIR_Pole: each one-pole's pole for a sound metres away"""
    g = 10 ** (-iso9613_db_per_m(REF_HZ) * metres / 20)
    a, b = 1 - g, 1 - g * np.cos(2 * np.pi * REF_HZ / rate)
    return (b - np.sqrt(b * b - a * a)) / a if a > 1e-9 else 0.0


def filters_db(metres, f, rate=RATE):
    """the two one-poles' gain in dB"""
    p = pole(metres, rate)
    z = np.exp(-2j * np.pi * np.asarray(f, float) / rate)
    return 40 * np.log10(np.abs((1 - p) / (1 - p * z)))


def bands_db(gains_db, f, edges=(500.0, 2000.0, 6000.0), rate=RATE):
    """occlusion's band split with a fourth band: each split is two one-poles
    at its frequency on what the splits below left"""
    z = np.exp(-2j * np.pi * np.asarray(f, float) / rate)
    out, rest = np.zeros(len(f), complex), np.ones(len(f), complex)
    for k, e in enumerate(edges):
        c = 1 - np.exp(-2 * np.pi * e / rate)
        low = rest * (c / (1 - (1 - c) * z)) ** 2
        out += low * 10 ** (-gains_db[k] / 20)
        rest = rest - low
    return 20 * np.log10(np.abs(out + rest * 10 ** (-gains_db[-1] / 20)))


def main():
    from scipy.optimize import least_squares
    print("ISO 9613-1, 20 C, 50% humidity, dB per km: " + ", ".join(
        "%g Hz %.1f" % (f, iso9613_db_per_m(f) * 1000) for f in (500, 1000, 2000, 4000, 8000, 16000)))
    for top in (11000, 16000):
        f = np.geomspace(200, top, 200)
        print(f"error from 200 Hz to {top / 1000:g} kHz, dB RMS / largest")
        for d in DISTANCES:
            want = -iso9613_db_per_m(f) * d
            e = filters_db(d, f) - want
            fit = least_squares(lambda g: bands_db(g, f) - want, np.zeros(4))
            print(f"  {d:2d} m: two one-poles {np.sqrt(np.mean(e ** 2)):.2f} / {np.abs(e).max():.2f}; "
                  f"four bands {np.sqrt(np.mean(fit.fun ** 2)):.2f} / {np.abs(fit.fun).max():.2f}")


if __name__ == "__main__":
    main()
