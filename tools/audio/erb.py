"""
Bands one equivalent rectangular bandwidth (ERB) wide, after Glasberg and
Moore 1990. Shared by the HRTF cooker's report and the audio tests
(tests/audio/run_audio_tests.py).
"""

import numpy as np


def erb_number(f):
    """ERB number of the frequency f in Hz."""
    return 21.4 * np.log10(1 + 0.00437 * f)


def erb_frequency(e):
    """Frequency in Hz of the ERB number e."""
    return (10 ** (e / 21.4) - 1) / 0.00437


def erb_bands(lo, hi):
    """Band edges in Hz, one ERB apart, from lo up to below hi."""
    return erb_frequency(np.arange(erb_number(lo), erb_number(hi), 1.0))
