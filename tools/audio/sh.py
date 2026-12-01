"""
Real spherical harmonics in the convention of the HRTF tables file and the
engine's Ambisonics (#10, #11): ACN channel order, N3D normalisation, no
Condon-Shortley phase, in the frame of the tables' DIRS chunk (x forward,
y left, z up; azimuth counter-clockwise from forward, seen from above).

Channel k = n^2 + n + m holds degree n and order m (-n <= m <= n):

    Y_nm(az, el) = N_nm P_n^|m|(sin el) * (cos(m az) for m >= 0, sin(|m| az) for m < 0)
    N_nm = sqrt((2n + 1) (2 - [m == 0]) (n - |m|)! / (n + |m|)!)

P_n^|m| is the associated Legendre function without the (-1)^m factor.
Averaged over the sphere, Y_i Y_j is 1 for i == j and 0 otherwise (N3D),
and a plane wave from direction d is encoded as the signal times Y(d), so
W (k = 0) carries the signal at gain 1. SN3D is N3D divided by sqrt(2n + 1).
"""

import numpy as np


def channels(order):
    """Number of channels of an order: (order + 1)^2."""
    return (order + 1) ** 2


def real_sh(order, dirs):
    """Y at unit vectors dirs (k x 3): k x channels(order), ACN, N3D."""
    from scipy.special import factorial, lpmv
    dirs = np.asarray(dirs, np.float64)
    z = np.clip(dirs[:, 2], -1.0, 1.0)
    az = np.arctan2(dirs[:, 1], dirs[:, 0])
    y = np.empty((len(dirs), channels(order)))
    for n in range(order + 1):
        for m in range(-n, n + 1):
            a = abs(m)
            norm = np.sqrt((2 * n + 1) * (2 - (m == 0)) * factorial(n - a) / factorial(n + a))
            legendre = (-1) ** a * lpmv(a, n, z)        # lpmv carries the Condon-Shortley phase
            y[:, n * n + n + m] = norm * legendre * (np.cos(m * az) if m >= 0 else np.sin(a * az))
    return y
