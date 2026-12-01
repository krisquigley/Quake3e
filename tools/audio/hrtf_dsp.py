"""
Signal processing of the HRTF cooker (hrtf_cook.py): minimum phase, magnitude
smoothing, the low-frequency ITD and the per-ear delays that keep it.

- ITD: GCC-PHAT between the two ears below 1.5 kHz, interpolated to 1/8
  sample, per direction. The minimum-phase filters of the two ears also
  differ in low-frequency phase, so the delay between the ears is the input's
  ITD minus the ITD of the minimum-phase pair. Per-ear broadband arrival times
  (cross-correlation with the minimum-phase HRIR, Nam, Kolar and Abel 2008)
  are not used: for SADIE II D1 they give 884 us at 90 degrees against a
  low-frequency ITD of 794 us, and they change between neighbouring
  directions.
- Minimum phase: folded real cepstrum on 4096 points.
- Smoothing: power spectrum averaged over 1/N octave (0 keeps the magnitude
  as measured).
- The last 16 taps are faded with a half-Hann window.
"""

import numpy as np

NFFT = 4096
ITD_MAX_FREQ = 1500.0
ITD_UP = 8          # interpolation of the interaural cross-correlation
ITD_FFT_MIN = 512   # cross-spectrum length at least: 16 bins below ITD_MAX_FREQ at 48 kHz, whatever the HRIR length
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
    n = max(2 * ir.shape[-1], ITD_FFT_MIN)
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


def fade(h):
    """Half-Hann fade over the last FADE taps, in place."""
    h[..., -FADE:] *= np.cos(np.linspace(0, np.pi / 2, FADE)) ** 2
    return h


def shift(spectrum, delay, rate):
    """spectrum (rfft bins of any even length) delayed by delay samples
    (fractional, per spectrum)."""
    freqs = np.fft.rfftfreq(2 * (spectrum.shape[-1] - 1), 1 / rate)
    return spectrum * np.exp(-2j * np.pi * freqs * np.asarray(delay)[..., None] / rate)


def delayed(spectrum, delay, rate, taps):
    """The first taps samples of the impulse response of spectrum (rfft bins
    of NFFT), delayed by delay samples (fractional, per spectrum)."""
    return np.fft.irfft(shift(spectrum, delay, rate), NFFT, axis=-1)[..., :taps]


def smoothed_minphase(ir, rate, fraction):
    """Minimum-phase spectra (rfft bins of NFFT) of the HRIRs ir, with the
    magnitude smoothed over 1/fraction octave."""
    freqs = np.fft.rfftfreq(NFFT, 1 / rate)
    return minphase_spectrum(np.sqrt(smooth_power(np.abs(np.fft.rfft(ir, NFFT, axis=-1)) ** 2, freqs, fraction)))


def cook(ir, rate, delay, fraction, taps=None):
    """Minimum-phase HRIRs with smoothed magnitude, each delayed by
    delay[m, ear] samples; taps long (default: the input's length), faded."""
    return fade(delayed(smoothed_minphase(ir, rate, fraction), delay, rate, taps or ir.shape[-1]))


def ear_delays(itd, bare, rate, margin):
    """Per-ear delays in samples that give the minimum-phase pairs bare the
    low-frequency ITD itd: half of the difference each side of a common
    start, with the earliest ear margin samples in."""
    need = itd - lowfreq_itd(bare, rate)
    start = margin + np.abs(need).max() / 2
    return np.stack([start + need / 2, start - need / 2], axis=1)
