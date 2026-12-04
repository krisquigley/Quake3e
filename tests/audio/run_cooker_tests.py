#!/usr/bin/env python3
"""
Unit tests of the HRTF cooker (tools/audio), with no HRTF file: synthetic
directions only. Needs numpy and scipy (tests/requirements.txt).

    python3 tests/audio/run_cooker_tests.py

Triangulation (hrtf_grid.triangulate, #320): a grid of two azimuths at two
elevations makes flat quads, whose two diagonals are both Delaunay. Each
quad must be split along the diagonal through its lowest-indexed corner,
whatever order the directions come in and whatever their last bits.

Platform-free arithmetic (#320): the directions' sines and cosines are
correctly rounded, and the inverses are the adjugate over the determinant,
so the tables come out with the same bits on every platform.
"""

import os
import sys
import unittest

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "audio"))
import hrtf_grid  # noqa: E402

AZIMUTHS = np.arange(0.0, 360.0, 30.0)
ELEVATIONS = (-50.0, -15.0, 20.0, 55.0)


def grid_directions():
    """Unit vectors of a ring at each of ELEVATIONS, every 30 degrees of
    azimuth, and the two poles: three bands of flat quads between the rings."""
    pos = [(az, el) for el in ELEVATIONS for az in AZIMUTHS] + [(0.0, -90.0), (0.0, 90.0)]
    return hrtf_grid.unit_vectors(np.array(pos))


def quads():
    """Each flat quad's corners: (azimuth, ring) indices into grid_directions(),
    lower ring first, as two pairs of corners at one elevation."""
    n = len(AZIMUTHS)
    return [((r * n + a, r * n + (a + 1) % n), ((r + 1) * n + a, (r + 1) * n + (a + 1) % n))
            for r in range(len(ELEVATIONS) - 1) for a in range(n)]


def edges(tris):
    return {frozenset(e) for t in tris.tolist() for e in ((t[0], t[1]), (t[1], t[2]), (t[2], t[0]))}


def expected_diagonal(corners):
    """The diagonal through the quad's lowest-indexed corner."""
    (a, b), (c, d) = corners
    low = min(a, b, c, d)
    opposite = {a: d, b: c, c: b, d: a}[low]
    return frozenset((low, opposite))


def other_diagonal(corners):
    (a, b), (c, d) = corners
    return {frozenset((a, d)), frozenset((b, c))} - {expected_diagonal(corners)}


def nudged(dirs, rng):
    """Each coordinate moved by one unit in the last place, up or down at random."""
    return np.nextafter(dirs, np.where(rng.random(dirs.shape) < 0.5, -np.inf, np.inf))


class Triangulation(unittest.TestCase):

    def check_diagonals(self, dirs, label=lambda i: i):
        """Every quad split along the expected diagonal; label maps a
        grid_directions() index to its index in dirs."""
        tris, _ = hrtf_grid.triangulate(dirs)
        got = edges(tris)
        for corners in quads():
            mapped = tuple(tuple(label(i) for i in pair) for pair in corners)
            self.assertIn(expected_diagonal(mapped), got, mapped)
            self.assertFalse(other_diagonal(mapped) & got, mapped)
        return tris

    def test_quads_are_ties(self):
        """The test grid has the ties this is about: every quad is one flat
        facet of two triangles."""
        from scipy.spatial import ConvexHull
        dirs = grid_directions()
        hull = ConvexHull(dirs)
        label = hrtf_grid.flat_facets(dirs, hull.simplices, hull.neighbors)
        sizes = np.bincount(label)
        self.assertEqual(np.count_nonzero(sizes == 2), len(quads()))
        self.assertEqual(np.count_nonzero(sizes > 2), 0)

    def test_diagonal_through_lowest_index(self):
        self.check_diagonals(grid_directions())

    def test_any_order(self):
        """Directions in any order: the rule follows the indices they're given."""
        dirs = grid_directions()
        rng = np.random.default_rng(320)
        for _ in range(20):
            perm = rng.permutation(len(dirs))          # new index i holds old perm[i]
            where = np.argsort(perm)
            self.check_diagonals(dirs[perm], lambda i: int(where[i]))

    def test_one_ulp(self):
        """Every coordinate nudged by one ulp: the same triangles, in the same order."""
        dirs = grid_directions()
        want = self.check_diagonals(dirs)
        rng = np.random.default_rng(288)
        for _ in range(50):
            got = self.check_diagonals(nudged(dirs, rng))
            np.testing.assert_array_equal(got, want)

    def test_one_ulp_at_one_elevation(self):
        """Two corners at one elevation, one of them raised or lowered by an
        ulp, so that they no longer tie exactly: the same triangles."""
        dirs = grid_directions()
        want = self.check_diagonals(dirs)
        for corners in quads():
            for i in corners[0] + corners[1]:
                for toward in (-np.inf, np.inf):
                    d = dirs.copy()
                    d[i, 2] = np.nextafter(d[i, 2], toward)
                    np.testing.assert_array_equal(self.check_diagonals(d), want)

    def test_neighbours_and_turn(self):
        """Counter-clockwise from outside, and the triangle across the edge
        opposite each vertex holds that edge the other way round."""
        dirs = grid_directions()
        tris, nbr = hrtf_grid.triangulate(dirs)
        m = np.stack([dirs[tris[:, 0]], dirs[tris[:, 1]], dirs[tris[:, 2]]], axis=-1)
        self.assertTrue((np.linalg.det(m) > 0).all())
        for t in range(len(tris)):
            for j in range(3):
                tail, head = tris[t, (j + 1) % 3], tris[t, (j + 2) % 3]
                o = tris[nbr[t, j]].tolist()
                self.assertIn((head, tail), [(o[k], o[(k + 1) % 3]) for k in range(3)])

    def test_flat_cap(self):
        """Without the poles, each end ring is one flat facet of twelve
        directions: a fan of ten triangles from its lowest-indexed direction."""
        dirs = grid_directions()[:-2]
        tris, _ = hrtf_grid.triangulate(dirs)
        n = len(AZIMUTHS)
        for ring in (0, len(ELEVATIONS) - 1):
            cap = set(range(ring * n, (ring + 1) * n))
            fan = [t for t in tris.tolist() if set(t) <= cap]
            self.assertEqual(len(fan), n - 2)
            self.assertTrue(all(min(cap) in t for t in fan))

    def test_refuses_a_set_that_does_not_surround(self):
        """The upper two rings and the north pole only: the listener is
        outside their hull."""
        n = len(AZIMUTHS)
        dirs = grid_directions()[np.r_[2 * n:4 * n, 4 * n + 1]]
        with self.assertRaisesRegex(ValueError, "do not surround"):
            hrtf_grid.Grid.build(dirs)

    def test_grid_locates(self):
        """Grid.build's walk still finds, for directions all round, a triangle
        whose weights are all at least -INSIDE."""
        dirs = grid_directions()
        g = hrtf_grid.Grid.build(dirs)
        q = np.random.default_rng(1).normal(size=(2000, 3))
        q /= np.linalg.norm(q, axis=1, keepdims=True)
        _, w, _ = g.locate(q)
        self.assertGreaterEqual(w.min(), -hrtf_grid.INSIDE)


class PlatformFree(unittest.TestCase):
    def test_cos_sin_correctly_rounded(self):
        """Angles with exact or known correctly rounded values. Through radians
        some come out a unit off: cos 60 degrees is 0.5000000000000001 by
        np.cos(np.radians(60)), since 60 degrees in radians isn't a float64."""
        half_root = float.fromhex("0x1.6a09e667f3bcdp-1")    # sqrt(1/2), correctly rounded
        for deg, want in ((0, (1.0, 0.0)), (90, (0.0, 1.0)), (180, (-1.0, 0.0)), (270, (0.0, -1.0)),
                          (-90, (0.0, -1.0)), (360, (1.0, 0.0)), (60, (0.5, float.fromhex("0x1.bb67ae8584caap-1"))),
                          (30, (float.fromhex("0x1.bb67ae8584caap-1"), 0.5)), (45, (half_root, half_root)),
                          (-45, (half_root, -half_root)), (135, (-half_root, half_root))):
            self.assertEqual(hrtf_grid._cos_sin(float(deg)), want, deg)

    def test_unit_vectors_symmetric(self):
        """Mirrored azimuths give mirrored vectors exactly, and every vector
        is the products of _cos_sin's values."""
        az = np.random.default_rng(2).uniform(0, 180, 200)
        el = np.random.default_rng(3).uniform(-90, 90, 200)
        left = hrtf_grid.unit_vectors(np.stack([az, el], axis=1))
        right = hrtf_grid.unit_vectors(np.stack([-az, el], axis=1))
        np.testing.assert_array_equal(left * [1, -1, 1], right)

    def test_inverses(self):
        """The adjugate inverse agrees with np.linalg.inv to rounding, and
        its determinant with np.linalg.det."""
        m = np.random.default_rng(4).normal(size=(500, 3, 3))
        inv, det = hrtf_grid.inverses(m)
        np.testing.assert_allclose(inv, np.linalg.inv(m), rtol=1e-9, atol=1e-12)
        np.testing.assert_allclose(det, np.linalg.det(m), rtol=1e-9)

    def test_apply_and_nearest(self):
        """apply is inv times d; nearest picks the largest dot product, the
        lower index on an exact tie."""
        rng = np.random.default_rng(5)
        inv, d = rng.normal(size=(100, 3, 3)), rng.normal(size=(100, 3))
        np.testing.assert_allclose(hrtf_grid.apply(inv, d), np.einsum("kij,kj->ki", inv, d), rtol=1e-12)
        dirs = np.array([[1.0, 0, 0], [0, 1.0, 0], [0, 0, 1.0]])
        tie = np.array([[np.sqrt(0.5), np.sqrt(0.5), 0.0], [0.0, 0.6, 0.8]])
        self.assertEqual(list(hrtf_grid.nearest(tie, dirs)), [0, 2])


if __name__ == "__main__":
    unittest.main(verbosity=2)
