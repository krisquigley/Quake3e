"""
Triangulation of an HRTF set's measured directions, for interpolation
between them (Gamper 2013), and the lookup the engine's renderers use.

- Triangles: the convex hull of the unit direction vectors (a spherical
  Delaunay triangulation), counter-clockwise seen from outside, with the
  triangle across the edge opposite each vertex.
- Weights: for direction d in a triangle with directions a, b, c, the
  solution g of d = g0 a + g1 b + g2 c is g = inv d, with inv the inverse of
  the matrix [a b c] (one per triangle, in the file). d lies in the triangle
  when every g is at least -INSIDE; the weights are g / (g0 + g1 + g2).
- Walk: from a start triangle, while some g is below -INSIDE, step to the
  triangle across the edge opposite the smallest g. On a Delaunay
  triangulation this ends at the triangle that holds d.
- Cells: for each 1 x 1 degree cell of azimuth (counter-clockwise from the
  front, 0 to 360) and elevation (-90 to 90), a triangle that holds the
  cell's centre, as the walk's start. Cell (e, a) covers azimuths [a, a + 1)
  and elevations [e - 90, e - 89); elevation 90 falls in row 179.
"""

import numpy as np

INSIDE = 1e-4       # tolerance of the inside test; float32 tables need more than float64
MAX_WALK = 256      # steps before the walk gives up
AZ_CELLS = 360
EL_CELLS = 180


def unit_vectors(pos):
    """SOFA spherical positions (azimuth and elevation in degrees, distance)
    to unit vectors in the listener's frame: forward, left, up."""
    az, el = np.radians(pos[:, 0]), np.radians(pos[:, 1])
    return np.stack([np.cos(el) * np.cos(az), np.cos(el) * np.sin(az), np.sin(el)], axis=1)


def positions(d, distance):
    """Unit vectors d back to SOFA spherical positions (azimuth and elevation
    in degrees, distance)."""
    return np.stack([np.degrees(np.arctan2(d[:, 1], d[:, 0])) % 360.0,
                     np.degrees(np.arcsin(np.clip(d[:, 2], -1.0, 1.0))),
                     np.full(len(d), float(distance))], axis=1)


def cell_of(d):
    """Row and column in the cell table of each direction d (unit vectors)."""
    az = np.degrees(np.arctan2(d[:, 1], d[:, 0])) % 360.0
    el = np.degrees(np.arcsin(np.clip(d[:, 2], -1.0, 1.0)))
    return (np.clip(np.floor(el + 90.0), 0, EL_CELLS - 1).astype(int),
            np.floor(az).astype(int) % AZ_CELLS)


def cell_centres():
    """Unit vectors of the centres of every cell, row-major (EL_CELLS x AZ_CELLS)."""
    el, az = np.meshgrid(np.arange(EL_CELLS) - 89.5, np.arange(AZ_CELLS) + 0.5, indexing="ij")
    return unit_vectors(np.stack([az.ravel(), el.ravel()], axis=1))


class Grid:
    """Triangles (tris), neighbours (nbr), inverse matrices (inv) and the
    cell table (cells) of a set of directions."""

    def __init__(self, tris, nbr, inv, cells=None):
        self.tris, self.nbr, self.inv, self.cells = tris, nbr, inv, cells

    @classmethod
    def build(cls, dirs):
        """Triangulates unit vectors dirs; refuses a set that does not surround the listener."""
        from scipy.spatial import ConvexHull, cKDTree  # building only: reading a file needs numpy alone
        hull = ConvexHull(dirs)
        tris, nbr = hull.simplices.copy(), hull.neighbors.copy()
        if len(np.unique(tris)) != len(dirs):
            raise ValueError("%d directions are inside the hull (repeated or not unit length)"
                             % (len(dirs) - len(np.unique(tris))))
        m = np.stack([dirs[tris[:, 0]], dirs[tris[:, 1]], dirs[tris[:, 2]]], axis=-1)
        det = np.linalg.det(m)
        flip = det < 0
        tris[flip] = tris[flip][:, [0, 2, 1]]
        nbr[flip] = nbr[flip][:, [0, 2, 1]]
        m[flip] = m[flip][:, :, [0, 2, 1]]
        if np.abs(det).min() < 1e-12:
            raise ValueError("a triangle of the hull passes through the listener: "
                             "the directions do not surround it")
        grid = cls(tris.astype(np.int32), nbr.astype(np.int32), np.linalg.inv(m))
        # each cell starts from a triangle at the nearest direction, then walks
        _, near = cKDTree(dirs).query(cell_centres())
        touching = np.empty(len(dirs), np.int64)
        touching[tris.ravel()] = np.repeat(np.arange(len(tris)), 3)
        grid.cells, _, _ = grid.locate(cell_centres(), touching[near])
        grid.cells = grid.cells.reshape(EL_CELLS, AZ_CELLS).astype(np.int32)
        return grid

    def start(self, d):
        """The cell table's start triangle for each direction d."""
        row, col = cell_of(d)
        return self.cells[row, col]

    def locate(self, d, start=None):
        """Walks to the triangle holding each direction d (unit vectors, k x 3).
        Returns the triangles, their normalised weights (k x 3) and the steps taken."""
        tri = np.array(self.start(d) if start is None else start, np.int64)
        steps = np.zeros(len(d), np.int64)
        todo = np.arange(len(d))
        g = np.empty((len(d), 3))
        for _ in range(MAX_WALK):
            g[todo] = np.einsum("kij,kj->ki", self.inv[tri[todo]], d[todo])
            k = np.argmin(g[todo], axis=1)
            out = g[todo, k] < -INSIDE
            if not out.any():
                return tri, g / g.sum(axis=1, keepdims=True), steps
            todo, k = todo[out], k[out]
            tri[todo] = self.nbr[tri[todo], k]
            steps[todo] += 1
        raise RuntimeError("walk did not end in %d steps" % MAX_WALK)

    def best(self, d):
        """For each direction, the largest smallest-g over every triangle (brute force)."""
        out = np.empty(len(d))
        for i in range(0, len(d), 64):
            g = np.einsum("tij,kj->kti", self.inv, d[i:i + 64])
            out[i:i + 64] = g.min(axis=2).max(axis=1)
        return out
