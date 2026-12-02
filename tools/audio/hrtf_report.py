"""
Report on an HRTF tables file (hrtf_cook.py): the interpolation error
between measured directions, and checks of the file as the engine reads it.

- Leave-one-out: every 10th measured direction is removed, the rest are
  triangulated, and each removed direction is interpolated from the triangle
  that holds it, as the renderer does: weighted sums of the minimum-phase
  HRIRs and of the per-ear delays. The nearest remaining direction is
  reported beside it (Steam Audio's nearest interpolation).
- Leave-one-ring-out: for sets measured on rings of equal elevation, each
  ring in turn is removed and interpolated from the others. A ring's
  neighbours are further away than a direction's neighbours on its ring
  (SADIE II D1: 0.9 degrees along a ring, 5 to 10 between rings), so this
  bounds the error between rings, at twice their spacing.
- ITD outliers: measured directions whose ITD differs by more than 150 us
  from the median of the directions they share a triangle with.
- ITD error: the low-frequency ITD of the pair as played (HRIRs with their
  delays) against the measured ITD of the removed direction, in us.
- Spectral distortion: RMS over both ears and over ERB bands from 100 Hz to
  18 kHz of the level difference in dB, against the removed direction's
  cooked HRIRs. Smoothing's own change is reported against the measured
  HRIRs.
- Regions: above (elevation over 45 degrees), below (under -45), and
  otherwise front (azimuth within 45 degrees), rear (beyond 135) or side.
- Decoders (hrtf_magls.py): a plane wave from each measured direction,
  encoded at each order and decoded, in the same measures: ITD error against
  the measured ITD, spectral distortion against the direction's cooked HRIRs.
  Also the energy the cut at the filter's start removes, and in a diffuse
  field the interaural coherence and each ear's level per ERB band against
  the cooked set's. The transition frequency's effect is given at 1, 1.5, 2
  and 3 kHz.
- Coherence: the diffuse-field coherence of the cooked set against the
  measured set's, which the smoothing changes.
"""

import numpy as np
from scipy.spatial import cKDTree

import hrtf_dsp as dsp
import hrtf_grid as grid
import hrtf_magls as magls
import sh
from erb import erb_bands

HOLD_EVERY = 10
RING_MIN = 8                # directions at one elevation that make a ring
OUTLIER_US = 150.0
SD_RANGE = (100.0, 18000.0)
REGIONS = ("front", "side", "rear", "above", "below")
CELL_SAMPLES = 3            # walk check: samples per cell side
CONTAIN_SAMPLES = 4000      # walk check: random directions tested against every triangle
TRANSITIONS = (1000.0, 1500.0, 2000.0, 3000.0)  # Hz: decoder errors at each


def regions(dirs):
    """Region name of each unit vector."""
    el = np.degrees(np.arcsin(np.clip(dirs[:, 2], -1, 1)))
    az = np.abs(np.degrees(np.arctan2(dirs[:, 1], dirs[:, 0])))
    return np.where(el > 45, "above", np.where(el < -45, "below",
                    np.where(az <= 45, "front", np.where(az >= 135, "rear", "side"))))


def band_levels(h, rate):
    """Mean power in dB in each ERB band of SD_RANGE, per HRIR (last axis)."""
    p = np.abs(np.fft.rfft(h, dsp.NFFT, axis=-1)) ** 2
    edges = np.searchsorted(np.fft.rfftfreq(dsp.NFFT, 1 / rate), erb_bands(*SD_RANGE))
    return 10 * np.log10(np.add.reduceat(p, edges, axis=-1)[..., :-1] / np.diff(edges) + 1e-30)


def level_distortion(levels, ref):
    """Per direction: RMS over ears and bands of the difference of band_levels() in dB."""
    return np.sqrt(((levels - ref) ** 2).mean(axis=(1, 2)))


def spectral_distortion(h, ref, rate):
    """Per direction: RMS over ears and bands of the level difference in dB."""
    return level_distortion(band_levels(h, rate), band_levels(ref, rate))


def played_itd(h, delay, rate):
    """Low-frequency ITD in samples of the minimum-phase pairs h played with their per-ear delays."""
    length = h.shape[-1] + int(np.ceil(delay.max())) + dsp.FADE
    return dsp.lowfreq_itd(dsp.delayed(np.fft.rfft(h, dsp.NFFT, axis=-1), delay, rate, length), rate)


def by_region(values, names, kind):
    """Summary per region and over all: RMS and largest |value| ("error"), or mean and 95th percentile."""
    out = {}
    for r in REGIONS + ("all",):
        v = values if r == "all" else values[names == r]
        if not len(v):
            continue
        if kind == "error":
            out[r] = {"n": len(v), "rms": float(np.sqrt((v ** 2).mean())), "max": float(np.abs(v).max())}
        else:
            out[r] = {"n": len(v), "mean": float(v.mean()), "p95": float(np.percentile(v, 95))}
    return out


def measured(src, bare, delay):
    """Error of the cooked set at its directions: the ITD as played against
    the set's, and smoothing's change where the HRIRs are measured ones."""
    itd = (played_itd(bare, delay, src.rate) - src.itd) / src.rate * 1e6
    names = regions(grid.unit_vectors(src.pos))
    return {"itd_error_us": by_region(itd, names, "error"),
            "smoothing_sd_db": None if src.ir is None else by_region(spectral_distortion(bare, src.ir, src.rate), names, "level")}


def leave_out(src, dirs, bare, delay, groups):
    """Interpolation error at the directions of each group (index arrays),
    each group from all the directions outside it."""
    held, tri_v, tri_w, near = [], [], [], []
    for group in groups:
        kept = np.setdiff1d(np.arange(len(dirs)), group)
        g = grid.Grid.build(dirs[kept])
        tri, w, _ = g.locate(dirs[group])
        held.append(group)
        tri_v.append(kept[g.tris[tri]])
        tri_w.append(w)
        near.append(kept[cKDTree(dirs[kept]).query(dirs[group])[1]])
    held, verts, w, near = (np.concatenate(x) for x in (held, tri_v, tri_w, near))
    names = regions(dirs[held])
    out = {"held": len(held), "groups": len(groups)}
    for method, h, d in (("triangle", np.einsum("kv,kvet->ket", w, bare[verts]), np.einsum("kv,kve->ke", w, delay[verts])),
                         ("nearest", bare[near], delay[near])):
        itd = (played_itd(h, d, src.rate) - src.itd[held]) / src.rate * 1e6
        out[method] = {"itd_error_us": by_region(itd, names, "error"),
                       "sd_db": by_region(spectral_distortion(h, bare[held], src.rate), names, "level")}
    return out


def leave_one_out(src, dirs, bare, delay):
    """Every HOLD_EVERY-th direction, from the others."""
    return leave_out(src, dirs, bare, delay, [np.arange(0, len(dirs), HOLD_EVERY)])


def leave_ring_out(src, dirs, bare, delay):
    """Each ring of equal elevation but the highest and lowest, from the
    others; None when the set has fewer than three rings."""
    el = np.round(src.pos[:, 1], 1)
    levels = [e for e in np.unique(el) if (el == e).sum() >= RING_MIN]
    if len(levels) < 3:
        return None
    return leave_out(src, dirs, bare, delay, [np.where(el == e)[0] for e in levels[1:-1]])


class DecoderCheck:
    """What the decoder measures compare against, computed once: the cooked
    set's band levels and its diffuse-field covariance per ERB band."""

    def __init__(self, src, dirs, w, bare, delay):
        self.src, self.dirs, self.w = src, dirs, w
        self.names = regions(dirs)
        self.levels = band_levels(bare, src.rate)
        self.edges = erb_bands(*SD_RANGE)
        self.want = magls.bands(magls.cooked_covariance(bare, delay, self.w, src.rate, dsp.NFFT), src.rate, self.edges)

    def measure(self, order, period, taps):
        """Errors of one decoders() period, cut to taps."""
        rate = self.src.rate
        y = sh.real_sh(order, self.dirs)
        filters = magls.causal(period, taps)
        h = np.einsum("qc,cet->qet", y, filters)
        itd = (dsp.lowfreq_itd(h, rate) - self.src.itd) / rate * 1e6
        sd = level_distortion(band_levels(h, rate), self.levels)
        whole = (np.einsum("qc,cet->qet", y, period) ** 2).sum(axis=(1, 2))
        before = (np.einsum("qc,cet->qet", y, magls.before_start(period)) ** 2).sum(axis=(1, 2)) / whole
        got = magls.bands(magls.decoder_covariance(filters, magls.gram(order, self.dirs, self.w), dsp.NFFT), rate, self.edges)
        level = 10 * np.log10(np.stack([got[:, e, e].real / self.want[:, e, e].real for e in (0, 1)]))
        return {"itd_error_us": by_region(itd, self.names, "error"),
                "sd_db": by_region(sd, self.names, "level"),
                "cut_before_db": {"mean": float(10 * np.log10(before.mean())), "max": float(10 * np.log10(before.max()))},
                "coherence_error_max": float(np.abs(magls.coherence_of(got) - magls.coherence_of(self.want)).max()),
                "diffuse_level_error_db_max": float(np.abs(level).max())}


def decoders(src, dirs, w, bare, delay, periods, transition, taps, latency):
    """Each order's decoder (periods: order -> hrtf_magls.decoders()), and
    every order at each of TRANSITIONS."""
    check = DecoderCheck(src, dirs, w, bare, delay)
    out = {"taps": taps, "latency_samples": latency, "transition_hz": transition,
           "orders": {n: check.measure(n, p, taps) for n, p in periods.items()}, "transitions": {}}
    for n in periods:
        out["transitions"][n] = {}
        for f in TRANSITIONS:
            m = out["orders"][n] if f == transition else check.measure(
                n, magls.decoders(dirs, w, bare, delay, src.rate, n, f, taps, latency), taps)
            out["transitions"][n][f] = {"sd_mean_db": m["sd_db"]["all"]["mean"], "itd_rms_us": m["itd_error_us"]["all"]["rms"],
                                        "coherence_error_max": m["coherence_error_max"]}
    return out


def decoders_at(src, dirs, bare, periods, taps):
    """Each order's decoder (periods, made from a resampled set) against the
    measured set it was resampled from: src, at its unit vectors dirs,
    with its minimum-phase HRIRs bare."""
    check = DecoderCheck(src, dirs, magls.quadrature(dirs), bare, dsp.ear_delays(src.itd, bare, src.rate, 0.0))
    out = {}
    for n, p in periods.items():
        m = check.measure(n, p, taps)
        out[n] = {"sd_db": m["sd_db"]["all"], "itd_error_us": m["itd_error_us"]["all"]}
    return out


def coherence(src, w, edges, cooked):
    """The cooked set's diffuse-field coherence per band (cooked), against the measured set's."""
    raw = magls.band_coherence(magls.cooked_covariance(src.ir, np.zeros(src.ir.shape[:2]), w, src.rate, dsp.NFFT),
                               src.rate, edges)
    centre = np.sqrt(edges[:-1] * edges[1:])
    at = {f: int(np.argmin(np.abs(centre - f))) for f in (250, 500, 1000, 2000, 4000, 8000)}
    return {"bands": len(cooked), "cooked_minus_measured_max": float(np.abs(cooked - raw).max()),
            "at_hz": {f: {"centre_hz": float(centre[i]), "cooked": float(cooked[i]), "measured": float(raw[i])}
                      for f, i in at.items()}}


def itd_outliers(src, built):
    """Directions whose ITD is more than OUTLIER_US from the median of their neighbours."""
    us = src.itd / src.rate * 1e6
    edges = np.concatenate([built.tris[:, [0, 1]], built.tris[:, [1, 2]], built.tris[:, [2, 0]]])
    edges = np.unique(np.sort(edges, axis=1), axis=0)
    edges = np.concatenate([edges, edges[:, ::-1]])
    edges = edges[np.argsort(edges[:, 0], kind="stable")]
    split = np.searchsorted(edges[:, 0], np.arange(1, len(us)))
    median = np.array([np.median(us[n]) for n in np.split(edges[:, 1], split)])
    off = np.where(np.abs(us - median) > OUTLIER_US)[0]
    off = off[np.argsort(-np.abs(us - median)[off])]
    return {"count": len(off), "limit_us": OUTLIER_US,
            "worst": [{"azimuth": float(src.pos[i, 0]), "elevation": float(src.pos[i, 1]),
                       "itd_us": float(us[i]), "neighbours_median_us": float(median[i])} for i in off[:10]]}


def file_checks(written, back, dirs, built):
    """The file reads back identically, and the walk over its float32 tables
    finds a triangle holding every direction, from the cell table's start.
    built is the float64 Grid the file was written from."""
    same = sorted(written) == sorted(back) and all(
        written[c] == back[c] if isinstance(written[c], str)
        else np.array_equal(np.asarray(written[c], back[c].dtype), back[c]) for c in written)
    g = grid.Grid(back["TRIS"], back["TNBR"], back["TINV"].astype(np.float64), back["CELL"])
    sub = 0.5 / CELL_SAMPLES
    el, az = np.meshgrid(np.arange(grid.EL_CELLS * CELL_SAMPLES) / CELL_SAMPLES - 90 + sub,
                         np.arange(grid.AZ_CELLS * CELL_SAMPLES) / CELL_SAMPLES + sub, indexing="ij")
    dense = grid.unit_vectors(np.stack([az.ravel(), el.ravel()], axis=1))
    _, _, steps = g.locate(dense)
    rnd = np.random.default_rng(0).standard_normal((CONTAIN_SAMPLES, 3))
    rnd /= np.linalg.norm(rnd, axis=1, keepdims=True)
    tests = np.concatenate([rnd, dirs])
    tri, w, _ = g.locate(tests)
    w64 = np.einsum("kij,kj->ki", built.inv[tri], tests)
    w64 /= w64.sum(axis=1, keepdims=True)
    return {
        "reads_back_identically": bool(same),
        "triangles": int(len(back["TRIS"])),
        "smallest_weight_found": float(w.min()),
        "smallest_weight_best_triangle": float(g.best(rnd).min()),
        "float32_weight_error_max": float(np.abs(w - w64).max()),
        "walk_steps_from_cell_max": int(steps.max()),
        "walk_steps_from_cell_mean": float(steps.mean()),
    }


def print_table(title, lo):
    print("%s: %d directions in %d group%s, each from the rest:" % (title, lo["held"], lo["groups"], "s" * (lo["groups"] > 1)))
    print("  %-6s %5s  %-22s %-22s" % ("", "", "ITD error RMS / max", "SD mean / 95% (dB)"))
    print("  %-6s %5s  %-10s %-11s %-10s %-11s" % ("region", "n", "triangle", "nearest", "triangle", "nearest"))
    t, n = lo["triangle"], lo["nearest"]
    for r in REGIONS + ("all",):
        if r not in t["itd_error_us"]:
            continue
        print("  %-6s %5d  %4.1f / %-4.0f %4.1f / %-5.0f %4.2f / %-4.2f %4.2f / %-4.2f"
              % (r, t["itd_error_us"][r]["n"],
                 t["itd_error_us"][r]["rms"], t["itd_error_us"][r]["max"],
                 n["itd_error_us"][r]["rms"], n["itd_error_us"][r]["max"],
                 t["sd_db"][r]["mean"], t["sd_db"][r]["p95"], n["sd_db"][r]["mean"], n["sd_db"][r]["p95"]))


def print_sparse(s):
    """hrtf_sparse.py's part of the report."""
    if "added" in s:
        print("upsampled: %d measured directions and %d of a %d-point grid; ITD fitted at SH order %d (RMS %.1f us from the measured)"
              % (s["measured"], s["added"], s["grid"], s["itd_sh_order"], s["itd_fit_at_measured_us"]["all"]["rms"]))
        h = s["held_out"]
        print("  every %dth measured direction held out (%d), from the rest: SD mean / 95%% dB, ITD error RMS / max us"
              % (HOLD_EVERY, h["held"]))
        for name, v in (("triangle from the rest", h["triangle"]), ("upsampled from the rest", h["upsampled"])):
            print("  %-24s %.2f / %.2f, %.1f / %.0f" % (name, v["sd_db"]["all"]["mean"], v["sd_db"]["all"]["p95"],
                                                      v["itd_error_us"]["all"]["rms"], v["itd_error_us"]["all"]["max"]))
    else:
        print("decimated: %d of %d directions kept (%d rounds, %d brought back at the end); every removed one, from those kept: "
              "SD mean %.2f, 95%% %.2f dB (limit %g); ITD error RMS %.1f, max %.1f us (limit %g)"
              % (s["kept"], s["measured"], s["rounds"], s["restored_at_the_end"], s["removed_sd_db"]["all"]["mean"],
                 s["removed_sd_db"]["all"]["p95"], s["limits"]["sd_db"], s["removed_itd_error_us"]["all"]["rms"],
                 s["removed_itd_error_us"]["all"]["max"], s["limits"]["itd_us"]))
    if "decoders_at_measured" in s:
        print("  decoders at the measured directions: " + "; ".join(
            "order %d: SD mean %.2f dB, ITD RMS %.1f us" % (n, v["sd_db"]["mean"], v["itd_error_us"]["rms"])
            for n, v in s["decoders_at_measured"].items()))


def print_summary(rep):
    """The report's main figures on stdout."""
    m = rep["measured"]
    print("at the set's directions: ITD error RMS %.1f us, max %.1f us%s"
          % (m["itd_error_us"]["all"]["rms"], m["itd_error_us"]["all"]["max"],
             "; smoothing changes the spectrum by %.2f dB (mean SD)" % m["smoothing_sd_db"]["all"]["mean"] if m["smoothing_sd_db"] else ""))
    o = rep["itd_outliers"]
    print("ITD outliers (over %.0f us from their neighbours' median): %d%s" % (o["limit_us"], o["count"], "".join(
        "\n  az %.1f el %.1f: %+.0f us, neighbours %+.0f us" % (w["azimuth"], w["elevation"], w["itd_us"], w["neighbours_median_us"])
        for w in o["worst"][:5])))
    if rep["leave_one_out"]:
        print_table("leave-one-out", rep["leave_one_out"])
    if rep["leave_ring_out"]:
        print_table("leave-one-ring-out", rep["leave_ring_out"])
    d = rep["decoders"]
    print("MagLS decoders, %d taps, transition %.0f Hz, %d samples late; plane waves from the measured directions:"
          % (d["taps"], d["transition_hz"], d["latency_samples"]))
    print("  %-5s %-17s %-17s %-11s %-12s %-14s" % ("order", "ITD error RMS/max", "SD mean / 95% dB", "coherence", "diffuse level", "cut before"))
    for n, m in d["orders"].items():
        print("  %-5d %5.1f / %-9.0f %4.2f / %-10.2f %-11.3f %-12s %5.1f / %.1f dB"
              % (n, m["itd_error_us"]["all"]["rms"], m["itd_error_us"]["all"]["max"], m["sd_db"]["all"]["mean"],
                 m["sd_db"]["all"]["p95"], m["coherence_error_max"], "%.2f dB" % m["diffuse_level_error_db_max"],
                 m["cut_before_db"]["mean"], m["cut_before_db"]["max"]))
    print("  transition frequency: SD mean dB / ITD RMS us / coherence error")
    for n, t in d["transitions"].items():
        print("  %-5d %s" % (n, "  ".join("%4.0f Hz %.2f / %.1f / %.3f" % (f, v["sd_mean_db"], v["itd_rms_us"], v["coherence_error_max"])
                                         for f, v in t.items())))
    if "sparse" in rep:
        print_sparse(rep["sparse"])
    c = rep["coherence"]
    print("diffuse-field coherence, %d ERB bands (cooked; measured): %s; largest change from smoothing %.3f"
          % (c["bands"], ", ".join("%g Hz %.2f; %.2f" % (f, v["cooked"], v["measured"]) for f, v in c["at_hz"].items()),
             c["cooked_minus_measured_max"]))
    c = rep["file"]
    print("file: %s; %d triangles; walk from the cell table: at most %d steps (mean %.2f); "
          "smallest weight %.1e; float32 weights within %.1e"
          % ("reads back identically" if c["reads_back_identically"] else "DOES NOT READ BACK",
             c["triangles"], c["walk_steps_from_cell_max"], c["walk_steps_from_cell_mean"],
             c["smallest_weight_found"], c["float32_weight_error_max"]))
