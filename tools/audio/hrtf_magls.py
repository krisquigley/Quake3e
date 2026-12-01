"""
Binaural decoders for Ambisonics (#8; loaded by #10 and #11), and the
diffuse-field interaural coherence, from the cooked HRTF set of hrtf_cook.py.

Target: the cooked set itself, the minimum-phase HRIRs with their per-ear
delays (the tables' HRIR and DLAY chunks), all LATENCY samples later, at the
measured directions. The engine's renderers then approximate one set.

- Quadrature: each direction is weighted by the area of its spherical
  Voronoi cell, so that sums over the measured directions approximate
  integrals over the sphere.
- Below the transition frequency (default 1.5 kHz, the top of the band in
  which hrtf_dsp measures the ITD): weighted least squares, phase included,
  so the low band keeps the ITD.
- Above it: magnitude least squares (MagLS; Schoerkhuber, Zaunschirm and
  Hoeldrich 2018). Each bin takes the phase that the previous bin's decoder
  gives at each direction, advanced by the delay of the head centre, and
  fits the target magnitude with it. The head centre is half way between
  the two ears' delays (the same time for every direction, from
  hrtf_dsp.ear_delays). Without the advance the high band's group delay
  falls to 0, and half of it lands before the start of the filter.
- Diffuse-field covariance constraint (Zaunschirm, Schoerkhuber and Hoeldrich
  2018): per bin, a 2 x 2 matrix makes the decoders' interaural covariance in
  a diffuse field equal to the target's, with the least change to the
  decoders (orthogonal Procrustes on the Cholesky factors).
- Filters: designed on DESIGN_SCALE x taps bins, then cut to [0, taps) with
  the last hrtf_dsp.FADE taps faded. The report gives the energy the cut
  removes.

scipy is imported only where it is used, so that hrtf_cook.py runs without
it for a .sofa output.

Ambisonics convention: sh.py (ACN, N3D, the tables' frame). A plane wave
from direction d is the signal times sh.real_sh(order, d); the decoder's
output for ear e is the sum over channels c of channel c convolved with
filter [c][e].
"""

import numpy as np

import hrtf_dsp as dsp
import sh

ORDERS = (1, 3, 5)
TRANSITION = dsp.ITD_MAX_FREQ   # Hz
LATENCY = 8                     # samples; the voice renderer's fractional-delay kernel also takes 8
TAPS = 128
DESIGN_SCALE = 4                # design bins: DESIGN_SCALE x taps
COHERENCE_RANGE = (50.0, 20000.0)
LOAD = 1e-6                     # diagonal loading of a covariance before its Cholesky factor, relative to its trace
CHUNK = 1024                    # directions per FFT when summing over the sphere


def quadrature(dirs):
    """Weight of each unit vector: its Voronoi cell's area, summing to 1."""
    from scipy.spatial import SphericalVoronoi
    w = SphericalVoronoi(dirs).calculate_areas()
    return w / w.sum()


def gram(order, dirs, w):
    """Weighted sum over the directions of Y Y^T: channels x channels, the
    covariance of the Ambisonic signals in a diffuse field of unit power."""
    y = sh.real_sh(order, dirs)
    return (y.T * w) @ y


def covariance(spectra, w):
    """Interaural covariance per bin in a diffuse field: bins x 2 x 2, the
    weighted sum over directions of conj(H_a) H_b; spectra are directions x
    2 ears x bins."""
    return np.einsum("q,qaf,qbf->fab", w, np.conj(spectra), spectra)


def cooked_covariance(bare, delay, w, rate, nfft):
    """covariance() of the HRIRs bare with their per-ear delays, on rfft bins
    of nfft, summed over CHUNK directions at a time."""
    r = 0
    for s in range(0, len(bare), CHUNK):
        spec = dsp.shift(np.fft.rfft(bare[s:s + CHUNK], nfft, axis=-1), delay[s:s + CHUNK], rate)
        r = r + covariance(spec, w[s:s + CHUNK])
    return r


def decoder_covariance(filters, g, nfft):
    """covariance() of decoders (channels x 2 x taps) in a diffuse field
    whose Ambisonic covariance is g (gram())."""
    spec = np.fft.rfft(filters, nfft, axis=-1)
    return np.einsum("caf,cl,lbf->fab", np.conj(spec), g, spec)


def bands(r, rate, edges):
    """Sums of r (bins x ...) over the bands between consecutive edges in Hz."""
    at = np.searchsorted(np.fft.rfftfreq(2 * (len(r) - 1), 1 / rate), edges)
    return np.add.reduceat(r, at, axis=0)[:-1]


def coherence_of(r):
    """Interaural coherence of covariances r (... x 2 x 2): the real part of
    the cross power over the geometric mean of the ears' powers."""
    return r[..., 0, 1].real / np.sqrt(r[..., 0, 0].real * r[..., 1, 1].real)


def band_coherence(r, rate, edges):
    """coherence_of() each band of a covariance r (bins x 2 x 2)."""
    return coherence_of(bands(r, rate, edges))


def coherence_edges(rate):
    """Band edges of the coherence table: one ERB apart over COHERENCE_RANGE, below Nyquist."""
    from erb import erb_bands
    return erb_bands(COHERENCE_RANGE[0], min(COHERENCE_RANGE[1], rate / 2))


def target(bare, delay, rate, nfft, latency):
    """Spectra (rfft bins of nfft) of the HRIRs bare with their per-ear
    delays, latency samples later."""
    return dsp.shift(np.fft.rfft(bare, nfft, axis=-1), delay + latency, rate)


def _upper(r):
    """Upper Cholesky factor X of each 2 x 2 covariance r (X^H X = r), loaded by LOAD."""
    r = r + LOAD * np.trace(r, axis1=1, axis2=2).real[:, None, None] * np.eye(2)
    return np.conj(np.swapaxes(np.linalg.cholesky(r), 1, 2))


def constrain(d, g, want):
    """Decoder spectra d (channels x 2 x bins) times the 2 x 2 matrix per bin
    that makes their diffuse-field covariance want (bins x 2 x 2), with the
    least change in that field."""
    got = np.einsum("caf,cl,lbf->fab", np.conj(d), g, d)
    x, xh = _upper(want), _upper(got)
    u, _, vh = np.linalg.svd(xh @ np.conj(np.swapaxes(x, 1, 2)))
    m = np.linalg.solve(xh, u @ vh @ x)
    return np.einsum("caf,fab->cbf", d, m)


def design(dirs, w, spectra, rate, order, transition, centre):
    """Decoder spectra (channels x 2 ears x bins) for the target spectra
    (directions x 2 x rfft bins), with the high band's group delay at
    centre samples."""
    y = sh.real_sh(order, dirs)
    root = np.sqrt(w)[:, None]
    fit = np.linalg.pinv(root * y) * root.T          # weighted least squares: channels x directions
    bins = spectra.shape[-1]
    freqs = np.fft.rfftfreq(2 * (bins - 1), 1 / rate)
    k = max(int(np.searchsorted(freqs, transition)), 1)
    d = np.empty((y.shape[1], 2, bins), complex)
    d[..., :k] = np.einsum("cq,qef->cef", fit, spectra[..., :k])
    advance = np.exp(-2j * np.pi * freqs[1] * centre / rate)
    mag = np.abs(spectra)
    for i in range(k, bins):
        d[..., i] = fit @ (mag[..., i] * np.exp(1j * np.angle(y @ d[..., i - 1] * advance)))
    return constrain(d, (y.T * w) @ y, covariance(spectra, w))


def decoders(dirs, w, bare, delay, rate, order, transition=TRANSITION, taps=TAPS, latency=LATENCY):
    """The order's decoder as a whole period of DESIGN_SCALE x taps samples:
    channels x 2 x period, sample 0 at the start of the filter and the last
    quarter before it (time wraps; before_start()). causal() cuts it to the
    filter."""
    nfft = DESIGN_SCALE * taps
    centre = delay.mean() + latency                  # hrtf_dsp.ear_delays: the same for every direction
    spec = design(dirs, w, target(bare, delay, rate, nfft, latency), rate, order, transition, centre)
    return np.fft.irfft(spec, nfft, axis=-1)


def causal(period, taps=TAPS):
    """The filter: the first taps samples of a decoders() period, the last faded."""
    return dsp.fade(period[..., :taps].copy())


def before_start(period):
    """The part of a decoders() period that falls before the filter's start: its last quarter."""
    return period[..., -period.shape[-1] // 4:]
