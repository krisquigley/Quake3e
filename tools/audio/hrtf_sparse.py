"""
Options of the HRTF cooker for sparse and dense sets (#8 step 7).

upsample(): a sparse set resampled to more directions: the measured ones,
plus near-uniform ones (a spherical Fibonacci grid) further than half its
spacing from any of them. Each new direction's minimum-phase HRIRs are the
barycentric blend of the measured ones round it, as the voice renderer
would blend them, and every direction's interaural time difference (ITD)
comes from a spherical-harmonic (SH) fit of the measured ITDs. Onset-based
time alignment (Arend, Brinkmann and Porschmann 2021, section 2.1) likewise
interpolates the arrival times in SH separately from the aligned HRIRs.
Its aligned spectra are SH-interpolated too, but here the HRIRs are
minimum phase, time-aligned by construction, and SH interpolation of their
spectra measured worse than the barycentric blend (complex spectra,
log-magnitude, magnitude-corrected after Arend et al. 2023, and SH below
the aliasing frequency with the blend above; SADIE II D1 thinned to 26 to
383 directions: tools/audio/README.md, "Sparse sets"). The ITD gains, and
so do the Ambisonics decoders, which are designed from the set's
directions and need more of them than a sparse set has.

decimate(): a dense set thinned while every direction removed, rendered
from the directions kept as the voice renderer would (barycentric HRIRs and
per-ear delays), stays within a spectral distortion and an ITD error of its
own. Independent directions (no two in one triangle) are removed a round at
a time, those over a limit are kept, and when no round removes any more,
every removed direction is checked against the final set; the worst over a
limit comes back until none is. The decoders are designed from the set
before it is thinned (hrtf_cook.py): they don't depend on the directions
the tables hold, and those designed from SADIE II D1 thinned to 426
directions measured 0.2 dB worse at the measured ones.
"""

import numpy as np
from scipy.spatial import ConvexHull, cKDTree

import hrtf_dsp as dsp
import hrtf_grid as grid
import hrtf_magls as magls
import hrtf_report as report
import sh

ITD_ORDER_MAX = 15      # SH order of the ITD fit at most: at 383 directions it gives 3.7 us RMS
ITD_POINTS_PER_TERM = 1.5   # measured directions per SH term at least
ITD_LOADING = 1e-3      # Tikhonov loading of the ITD fit, relative to the mean of its normal matrix's diagonal


def fibonacci(count):
    """count near-uniform unit vectors: a spherical Fibonacci grid."""
    i = np.arange(count) + 0.5
    z = 1 - 2 * i / count
    a = np.pi * (1 + 5 ** 0.5) * i
    r = np.sqrt(1 - z * z)
    return np.stack([r * np.cos(a), r * np.sin(a), z], axis=1)


def itd_order(count):
    """The SH order the ITD of count directions is fitted at."""
    order = int(np.sqrt(count / ITD_POINTS_PER_TERM)) - 1
    return int(np.clip(order, 1, ITD_ORDER_MAX))


def sh_fit(dirs, values, order, at):
    """values at unit vectors dirs, fitted in SH at order by least squares
    weighted by each direction's share of the sphere, with Tikhonov loading;
    evaluated at the unit vectors at."""
    y = sh.real_sh(order, dirs)
    w = magls.quadrature(dirs)
    normal = (y.T * w) @ y
    normal += ITD_LOADING * np.trace(normal) / len(normal) * np.eye(len(normal))
    return sh.real_sh(order, at) @ np.linalg.solve(normal, (y.T * w) @ values)


def upsample(dirs, bare, itd, rate, count):
    """The set (unit vectors, minimum-phase HRIRs directions x 2 x taps, ITD in
    samples at rate) resampled: the measured directions first, then those of a
    count-point Fibonacci grid not within half its spacing of one. Returns
    the new set's directions, HRIRs and ITDs, and what was done."""
    extra = fibonacci(count)
    spacing = np.sqrt(4 * np.pi / count)                 # radians between neighbours, about
    far = cKDTree(dirs).query(extra)[0] > spacing / 2    # chord against angle: equal at these sizes
    extra = extra[far]
    g = grid.Grid.build(dirs)
    tri, w, _ = g.locate(extra)
    blend = np.einsum("kv,kvet->ket", w, bare[g.tris[tri]])
    out = np.concatenate([dirs, extra])
    order = itd_order(len(dirs))
    fitted = sh_fit(dirs, itd, order, out)
    info = {"measured": len(dirs), "added": len(extra), "grid": count, "itd_sh_order": order,
            "itd_fit_at_measured_us": report.by_region((fitted[:len(dirs)] - itd) / rate * 1e6, report.regions(dirs), "error")}
    return out, np.concatenate([bare, blend]), fitted, info


def upsample_check(dirs, bare, itd, rate, count):
    """Every HOLD_EVERY-th measured direction held out (hrtf_report.py), and
    rendered from the rest: as they are (the voice renderer's blend of the
    nearest three), and upsampled."""
    held = np.arange(0, len(dirs), report.HOLD_EVERY)
    kept = np.setdiff1d(np.arange(len(dirs)), held)
    names = report.regions(dirs[held])
    out = {"held": len(held)}
    for name, (d, b, i) in (("triangle", (dirs[kept], bare[kept], itd[kept])),
                            ("upsampled", upsample(dirs[kept], bare[kept], itd[kept], rate, count)[:3])):
        delay = dsp.ear_delays(i, b, rate, 0.0)
        g = grid.Grid.build(d)
        tri, w, _ = g.locate(dirs[held])
        v = g.tris[tri]
        h = np.einsum("kv,kvet->ket", w, b[v])
        err = (report.played_itd(h, np.einsum("kv,kve->ke", w, delay[v]), rate) - itd[held]) / rate * 1e6
        out[name] = {"sd_db": report.by_region(report.spectral_distortion(h, bare[held], rate), names, "level"),
                     "itd_error_us": report.by_region(err, names, "error")}
    return out


def removal_errors(dirs, bare, delay, itd, rate, kept, test):
    """The spectral distortion (dB) and ITD error (us) of each direction test,
    rendered from the directions kept, and the three it is rendered from."""
    g = grid.Grid.build(dirs[kept])
    tri, w, _ = g.locate(dirs[test])
    v = kept[g.tris[tri]]
    h = np.einsum("kv,kvet->ket", w, bare[v])
    d = np.einsum("kv,kve->ke", w, delay[v])
    sd = report.spectral_distortion(h, bare[test], rate)
    itd_err = (report.played_itd(h, d, rate) - itd[test]) / rate * 1e6
    return sd, itd_err, v


def neighbours(tris, count):
    """Each vertex's neighbours in the triangles: (start, ids) as CSR arrays."""
    e = np.concatenate([tris[:, [0, 1]], tris[:, [1, 2]], tris[:, [2, 0]]])
    e = np.unique(np.concatenate([e, e[:, ::-1]]), axis=0)
    return np.searchsorted(e[:, 0], np.arange(count + 1)), e[:, 1]


def decimate(dirs, bare, delay, itd, rate, sd_limit, itd_limit, seed=0):
    """Indices of the directions kept (see the module's notes), and what was
    done; delay: the set's per-ear delays (hrtf_dsp.ear_delays)."""
    rng = np.random.default_rng(seed)
    kept = np.ones(len(dirs), bool)
    fixed = np.zeros(len(dirs), bool)        # failed once: kept for good
    rounds = 0
    while True:
        idx = np.where(kept)[0]
        start, nbr = neighbours(ConvexHull(dirs[idx]).simplices, len(idx))
        blocked = fixed[idx].copy()
        chosen = []
        for t in rng.permutation(len(idx)):
            if blocked[t]:
                continue
            chosen.append(idx[t])
            blocked[t] = True
            blocked[nbr[start[t]:start[t + 1]]] = True
        if not chosen:
            break
        chosen = np.array(chosen)
        kept[chosen] = False
        sd, err, _ = removal_errors(dirs, bare, delay, itd, rate, np.where(kept)[0], chosen)
        bad = chosen[(sd > sd_limit) | (np.abs(err) > itd_limit)]
        kept[bad] = True
        fixed[bad] = True
        rounds += 1
        if len(bad) == len(chosen):
            break
    # every removed direction against the final set; each round brings back the
    # worst over a limit among those rendered from the same directions
    restored = 0
    while True:
        removed = np.where(~kept)[0]
        sd, err, v = removal_errors(dirs, bare, delay, itd, rate, np.where(kept)[0], removed)
        over = np.maximum(sd / sd_limit, np.abs(err) / itd_limit)
        if not len(removed) or over.max() <= 1:
            break
        claimed = np.zeros(len(dirs), bool)
        for k in np.argsort(-over):
            if over[k] <= 1:
                break
            if not claimed[v[k]].any():
                kept[removed[k]] = True
                claimed[v[k]] = True
                restored += 1
    names = report.regions(dirs[removed])
    info = {"measured": len(dirs), "kept": int(kept.sum()), "rounds": rounds, "restored_at_the_end": restored,
            "limits": {"sd_db": sd_limit, "itd_us": itd_limit},
            "removed_sd_db": report.by_region(sd, names, "level"),
            "removed_itd_error_us": report.by_region(err, names, "error")}
    return np.where(kept)[0], info
