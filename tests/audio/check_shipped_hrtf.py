#!/usr/bin/env python3
"""
The shipped HRTF tables (data/hrtf/sadie2-d1-48k.hrtf, #340) against a fresh
cook of the same SOFA file by this repository's cooker:

    python3 tools/audio/hrtf_cook.py D1_48K_24bit_256tap_FIR_SOFA.sofa fresh.hrtf
    python3 tests/audio/check_shipped_hrtf.py fresh.hrtf

So a change to the cooker that changes its tables fails until the shipped
file is cooked again (and the goldens that play it are recorded again).

- The same chunks, with the same types and dimensions.
- The chunks the cooker makes the same on every platform (#320, #332): the
  directions, triangles, neighbours, inverses and cell table, byte for byte.
- The rest within REL_TOLERANCE of each chunk's largest value: the HRIRs and
  the Ambisonics decoders go through the platform's FFT, BLAS and LAPACK, and
  can differ in their last bits between machines (#343).
- NOTE (the text: file name and cook date) isn't compared.

Exit status 0 pass, 1 fail. Needs numpy (tests/requirements.txt).
"""

import argparse
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tools", "audio"))
import hrtf_tables  # noqa: E402

SHIPPED = os.path.join(REPO, "data", "hrtf", "sadie2-d1-48k.hrtf")
EXACT = ("DIRS", "TRIS", "TNBR", "TINV", "CELL")
# of each chunk's largest value: -120 dB, about 10 float32 ulps at the peak.
# darwin-aarch64's cook (Accelerate) differs from the shipped linux cook by
# 4 roundings, at about 1e-13 of the peak, so this leaves room for other
# platforms and still fails a real change in the cooker (#343)
REL_TOLERANCE = 1e-6


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("fresh", help="the .hrtf that tools/audio/hrtf_cook.py cooks from SADIE II D1's SOFA file with its defaults")
    ap.add_argument("--shipped", default=SHIPPED, help="default %(default)s")
    args = ap.parse_args()

    rate_s, shipped = hrtf_tables.read(args.shipped)
    rate_f, fresh = hrtf_tables.read(args.fresh)
    failed = []

    def row(name, ok, detail):
        print(f"{'PASS' if ok else 'FAIL'}  {name}: {detail}")
        if not ok:
            failed.append(name)

    row("rate", rate_s == rate_f, f"{rate_f} Hz, shipped {rate_s} Hz")
    names_s, names_f = [k for k in shipped if k != "NOTE"], [k for k in fresh if k != "NOTE"]
    row("chunks", names_s == names_f, " ".join(names_f) + ("" if names_s == names_f else f"; shipped {' '.join(names_s)}"))
    for cid in names_s:
        if cid not in fresh:
            continue
        a, b = shipped[cid], fresh[cid]
        if a.dtype != b.dtype or a.shape != b.shape:
            row(cid, False, f"{b.dtype} {b.shape}, shipped {a.dtype} {a.shape}")
        elif a.tobytes() == b.tobytes():
            row(cid, True, f"identical, {a.dtype} {a.shape}")
        elif cid in EXACT:
            row(cid, False, f"{int((a != b).sum())} values differ; it is the same on every platform, so must be identical")
        else:
            diff = np.abs(a.astype(np.float64) - b.astype(np.float64)).max()
            peak = np.abs(a.astype(np.float64)).max()
            rel = diff / peak if peak else float("inf")
            row(cid, rel <= REL_TOLERANCE,
                f"{int((a != b).sum())} values differ, by at most {rel:.2e} of the largest (allowed {REL_TOLERANCE:g})")
    if failed:
        print(f"\n{len(failed)} failed: cook data/hrtf/sadie2-d1-48k.hrtf again with the cooker (tools/audio/README.md) "
              "and record the goldens that play it on each build (tests/README.md)")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
