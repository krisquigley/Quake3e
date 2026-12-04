"""
Triangulation of an HRTF set's measured directions, for interpolation
between them (Gamper 2013), and the lookup the engine's renderers use.

- Triangles: the convex hull of the unit direction vectors (a spherical
  Delaunay triangulation), counter-clockwise seen from outside, with the
  triangle across the edge opposite each vertex.
- Ties: a flat facet of the hull, four or more directions on one circle
  (two azimuths at two elevations of a measurement grid), has more than one
  Delaunay triangulation, and Qhull picks one by the last bits of the
  vectors, so the same grid rounded differently, or on another platform,
  gave other triangles (#320). Each flat facet is split instead into a fan
  from its lowest-indexed direction (in a quad, the diagonal through it),
  and the triangles are listed in order of their directions' indices. No
  floating-point comparison decides either, so the tables don't depend on
  rounding; only finding the flat facets does (FLAT).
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
- Platforms: the tables have the same bits on every platform (#320). The
  directions' sines and cosines are correctly rounded (_cos_sin), where a
  platform's own may be a unit off in the last place. Everything after them
  is elementwise products, sums and quotients, each correctly rounded:
  the inverse is the adjugate over the determinant (inverses), not
  np.linalg's, whose bits depend on the LAPACK; the walk's g (apply) and the
  cell table's nearest direction (nearest) are written out, not einsum or a
  k-d tree, whose sums a compiler may fuse or reorder.
"""

from decimal import Decimal, localcontext

import numpy as np

INSIDE = 1e-4       # tolerance of the inside test; float32 tables need more than float64
MAX_WALK = 256      # steps before the walk gives up
AZ_CELLS = 360
EL_CELLS = 180
# Two triangles of the hull are one flat facet when the far vertex of one is
# this close to the other's plane, over the squared length of their shared
# edge. SADIE II D1's flat edges measure at most 1e-13, its others at least 8e-6.
FLAT = 1e-9
# The sines and cosines of unit_vectors are worked out to this many digits
# and then rounded once to float64.
TRIG_DIGITS = 50
PI = Decimal("3.14159265358979323846264338327950288419716939937510582097494459")


def _cos_sin(degrees):
    """cos and sin of an angle in degrees, correctly rounded to float64. A
    platform's own cos and sin may be a unit off in the last place, each on
    different angles: SADIE II's azimuths have 42 such results on macOS arm64
    alone. So the directions, and every table made from them, would differ
    from platform to platform (#320). Decimal arithmetic is the same
    everywhere. Multiples of 90 degrees give exact zeros and ones."""
    with localcontext() as ctx:
        ctx.prec = TRIG_DIGITS + 5
        turn = Decimal(degrees) % 360            # Decimal(float) is exact
        if turn < 0:
            turn += 360
        quadrant = int(turn // 90)
        x = (turn - 90 * quadrant) * PI / 180    # 0 <= x < pi / 2
        c, s, term, n = Decimal(1), x, x, 1
        cterm = Decimal(1)
        while True:                              # Taylor series of both
            cterm = -cterm * x * x / ((n + 1) * n)
            term = -term * x * x / ((n + 2) * (n + 1))
            if c + cterm == c and s + term == s:
                break
            c, s, n = c + cterm, s + term, n + 2
        c, s = [(c, s), (-s, c), (-c, -s), (s, -c)][quadrant]
        return float(c), float(s)                # float(Decimal) rounds correctly


def _trig(degrees):
    """cos and sin of each angle in degrees (_cos_sin), once per distinct angle."""
    distinct, where = np.unique(degrees, return_inverse=True)
    cs = np.array([_cos_sin(float(a)) for a in distinct]).reshape(-1, 2)
    return cs[where.ravel(), 0], cs[where.ravel(), 1]


def unit_vectors(pos):
    """SOFA spherical positions (azimuth and elevation in degrees, distance)
    to unit vectors in the listener's frame: forward, left, up. The same bits
    on every platform: correctly rounded sines and cosines (_cos_sin), then
    float64 products."""
    cos_az, sin_az = _trig(pos[:, 0])
    cos_el, sin_el = _trig(pos[:, 1])
    return np.stack([cos_el * cos_az, cos_el * sin_az, sin_el], axis=1)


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


def flat_facets(dirs, tris, across):
    """Labels of the hull's flat facets: triangles joined across flat edges
    (FLAT) share one. across[t, j] is the triangle across the edge opposite
    vertex j of triangle t."""
    from scipy.sparse import coo_matrix
    from scipy.sparse.csgraph import connected_components
    a = dirs[tris[:, 0]]
    normal = np.cross(dirs[tris[:, 1]] - a, dirs[tris[:, 2]] - a)
    normal /= np.linalg.norm(normal, axis=1, keepdims=True)
    pairs = []
    for j in range(3):
        e0, e1 = tris[:, (j + 1) % 3], tris[:, (j + 2) % 3]
        far = tris[across[:, j]].sum(axis=1) - e0 - e1
        off = np.abs(((dirs[far] - a) * normal).sum(axis=1))
        flat = off <= FLAT * ((dirs[e0] - dirs[e1]) ** 2).sum(axis=1)
        pairs.append(np.stack([np.flatnonzero(flat), across[flat, j]], axis=1))
    pairs = np.concatenate(pairs)
    joined = coo_matrix((np.ones(len(pairs)), (pairs[:, 0], pairs[:, 1])), shape=(len(tris),) * 2)
    return connected_components(joined, directed=False)[1]


def fan(dirs, verts):
    """A flat facet's vertices (on one circle, in increasing order) split into
    a fan of triangles from the first, the lowest-indexed."""
    p = dirs[verts]
    centre = p.mean(axis=0)
    u = p[0] - centre
    v = np.cross(np.cross(p[1] - p[0], p[2] - p[0]), u)
    order = np.argsort(np.arctan2((p - centre) @ v, (p - centre) @ u))   # round the circle
    ring = np.roll(np.asarray(verts)[order], -int(np.flatnonzero(order == 0)[0]))
    return np.stack([np.full(len(ring) - 2, ring[0]), ring[1:-1], ring[2:]], axis=1)


def across_edges(tris):
    """The triangle across the edge opposite each vertex of each triangle;
    tris are counter-clockwise seen from outside, a closed surface."""
    n = int(tris.max()) + 1
    j = np.arange(3)
    tail, head = tris[:, (j + 1) % 3], tris[:, (j + 2) % 3]     # edge opposite vertex j
    keys = (tail * n + head).ravel()
    order = np.argsort(keys)
    found = np.searchsorted(keys[order], (head * n + tail).ravel())
    found = np.minimum(found, len(keys) - 1)
    if not np.array_equal(keys[order][found], (head * n + tail).ravel()):
        raise ValueError("the triangles are not a closed surface")
    return (order[found] // 3).reshape(tris.shape)


def triangulate(dirs):
    """Triangles of the convex hull of unit vectors dirs, counter-clockwise
    seen from outside, each flat facet split by the fixed rule (see the
    module's notes) and listed in order; and the triangle across the edge
    opposite each vertex."""
    from scipy.spatial import ConvexHull
    hull = ConvexHull(dirs)
    tris = hull.simplices.copy()
    if len(np.unique(tris)) != len(dirs):
        raise ValueError("%d directions are inside the hull (repeated or not unit length)"
                         % (len(dirs) - len(np.unique(tris))))
    label = flat_facets(dirs, tris, hull.neighbors)
    facets = np.flatnonzero(np.bincount(label) > 1)
    for f in facets:
        members = np.flatnonzero(label == f)
        verts = np.unique(tris[members])
        if len(verts) != len(members) + 2:
            raise ValueError("a flat facet of %d triangles has %d vertices" % (len(members), len(verts)))
        tris[members] = fan(dirs, verts)   # in the facet's plane, so its outward normal still holds
    a = dirs[tris[:, 0]]
    turn = (np.cross(dirs[tris[:, 1]] - a, dirs[tris[:, 2]] - a) * hull.equations[:, :3]).sum(axis=1)
    tris[turn < 0] = tris[turn < 0][:, [0, 2, 1]]
    # each triangle from its lowest index, keeping its turn; then in order
    tris = np.take_along_axis(tris, (np.argmin(tris, axis=1)[:, None] + np.arange(3)) % 3, axis=1)
    tris = tris[np.lexsort(tris.T[::-1])]
    return tris, across_edges(tris)


def cross(u, v):
    """Cross products of the rows of u and v, by elementwise products and
    differences only, in np.cross's order."""
    return np.stack([u[:, 1] * v[:, 2] - u[:, 2] * v[:, 1],
                     u[:, 2] * v[:, 0] - u[:, 0] * v[:, 2],
                     u[:, 0] * v[:, 1] - u[:, 1] * v[:, 0]], axis=1)


def inverses(m):
    """The inverse and determinant of each 3 x 3 matrix m[t], whose columns are
    a, b and c: the adjugate, rows b x c, c x a and a x b, over a . (b x c).
    No BLAS or LAPACK, no dot product and no fused multiply-add, so the bits
    are the same on every platform (#320)."""
    a, b, c = m[:, :, 0], m[:, :, 1], m[:, :, 2]
    bc = cross(b, c)
    det = a[:, 0] * bc[:, 0] + a[:, 1] * bc[:, 1] + a[:, 2] * bc[:, 2]
    adj = np.stack([bc, cross(c, a), cross(a, b)], axis=1)
    return adj / det[:, None, None], det


def apply(inv, d):
    """inv[k] times d[k] for each k: g, the unnormalised weights. Elementwise
    products and sums in a fixed order, so no fused multiply-add or vector
    reduction changes the last bits from platform to platform (#320)."""
    return (inv[:, :, 0] * d[:, None, 0] + inv[:, :, 1] * d[:, None, 1]) + inv[:, :, 2] * d[:, None, 2]


def nearest(points, dirs, block=256):
    """For each unit vector of points, the index of the nearest of dirs: the
    largest dot product, the lowest index on a tie. Elementwise arithmetic,
    so the same on every platform (#320)."""
    out = np.empty(len(points), np.int64)
    for i in range(0, len(points), block):
        p = points[i:i + block]
        dot = ((p[:, None, 0] * dirs[None, :, 0] + p[:, None, 1] * dirs[None, :, 1])
               + p[:, None, 2] * dirs[None, :, 2])
        out[i:i + block] = np.argmax(dot, axis=1)
    return out


class Grid:
    """Triangles (tris), neighbours (nbr), inverse matrices (inv) and the
    cell table (cells) of a set of directions."""

    def __init__(self, tris, nbr, inv, cells=None):
        self.tris, self.nbr, self.inv, self.cells = tris, nbr, inv, cells

    @classmethod
    def build(cls, dirs):
        """Triangulates unit vectors dirs; refuses a set that does not surround the listener."""
        tris, nbr = triangulate(dirs)
        m = np.stack([dirs[tris[:, 0]], dirs[tris[:, 1]], dirs[tris[:, 2]]], axis=-1)
        inv, det = inverses(m)
        if det.min() < 1e-12:
            raise ValueError("a triangle of the hull passes through the listener: "
                             "the directions do not surround it")
        grid = cls(tris.astype(np.int32), nbr.astype(np.int32), inv)
        # each cell starts from a triangle at the nearest direction, then walks
        near = nearest(cell_centres(), dirs)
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
            g[todo] = apply(self.inv[tri[todo]], d[todo])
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
