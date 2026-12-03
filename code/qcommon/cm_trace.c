/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
#include "cm_local.h"

// always use bbox vs. bbox collision and never capsule vs. bbox or vice versa
//#define ALWAYS_BBOX_VS_BBOX
// always use capsule vs. capsule collision and never capsule vs. bbox or vice versa
//#define ALWAYS_CAPSULE_VS_CAPSULE

//#define CAPSULE_DEBUG

/*
===============================================================================

BASIC MATH

===============================================================================
*/

/*
================
RotatePoint
================
*/
static void RotatePoint( vec3_t point, /*const*/ vec3_t matrix[3] ) {
	vec3_t tvec;

	VectorCopy(point, tvec);
	point[0] = DotProduct(matrix[0], tvec);
	point[1] = DotProduct(matrix[1], tvec);
	point[2] = DotProduct(matrix[2], tvec);
}


/*
================
TransposeMatrix
================
*/
static void TransposeMatrix( /*const*/ vec3_t matrix[3], vec3_t transpose[3] ) {
	int i, j;
	for (i = 0; i < 3; i++) {
		for (j = 0; j < 3; j++) {
			transpose[i][j] = matrix[j][i];
		}
	}
}


/*
================
CreateRotationMatrix
================
*/
static void CreateRotationMatrix( const vec3_t angles, vec3_t matrix[3] ) {
	AngleVectors(angles, matrix[0], matrix[1], matrix[2]);
	VectorInverse(matrix[1]);
}


/*
===============================================================================

CAPSULES AGAINST BRUSHES (#242)

A capsule is a segment, its centre +- o, rounded by its radius r. It
touches a brush B where its centre comes within r of B + S, the brush
swept along the segment S = [-o, o]: a convex polyhedron whose boundary is
made of

  - each face of B, moved by whichever end of S its normal n favours
    (s = the sign of n . o): the face's plane moved out by |n . o|;
  - each edge e of B swept along S, a parallelogram e + S;
  - each corner v of B swept along S, a segment v + S;
  - the edges of B moved to either end of S, e + o and e - o.

So the centre's first touch, with the epsilon, is its first entry into one
of: a slab over each moved face, a slab over each parallelogram, a cylinder
round each segment (an edge at either end, a corner swept), and a sphere at
each corner at either end. This is CM_RoundedBoxEntry's test for a brush,
and like it, it is exact and computed in double precision.

id's planes, moved out by the radius, are kept first, and make it cheap:
  - a trace that stays in front of one of them (or runs along one within the
    epsilon, as a capsule sliding over a floor of several brushes does)
    can't reach the brush, and is left alone, as id's code has it;
  - the brush with its edges rounded lies inside them, so a trace that
    leaves one before entering another misses it, and the last one it
    enters is the soonest it can touch; when it enters that one over its
    face, that is where it touches, and nothing more is needed;
  - a start the epsilon in front of one is neither inside nor within the
    epsilon.
A brush with no hull (cm_load.c) is still id's square planes, and so are
patches.

===============================================================================
*/

#define HULL_INSIDE_EPSILON	1e-9

static double CM_FirstRoot( double a, double b, double c );

static ID_INLINE double CM_Dot( const double a[3], const double b[3] ) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static ID_INLINE void CM_HullVert( int i, double v[3] ) {
	v[0] = cm.hullVerts[i][0];
	v[1] = cm.hullVerts[i][1];
	v[2] = cm.hullVerts[i][2];
}

// whether y, projected along the face's normal, lies on the face
static qboolean CM_HullFaceContains( const cHullFace_t *f, const double n[3], const double y[3] ) {
	double a[3], b[3], e[3], w[3];
	int i;

	CM_HullVert( cm.hullIndices[f->firstIndex + f->numIndices - 1], a );
	for ( i = 0; i < f->numIndices; i++ ) {
		CM_HullVert( cm.hullIndices[f->firstIndex + i], b );
		e[0] = b[0] - a[0]; e[1] = b[1] - a[1]; e[2] = b[2] - a[2];
		w[0] = y[0] - a[0]; w[1] = y[1] - a[1]; w[2] = y[2] - a[2];
		// (e x w) . n: positive to the left of the side, which is inside
		if ( ( e[1] * w[2] - e[2] * w[1] ) * n[0] + ( e[2] * w[0] - e[0] * w[2] ) * n[1]
			+ ( e[0] * w[1] - e[1] * w[0] ) * n[2] < -HULL_INSIDE_EPSILON * CM_Dot( e, e ) ) {
			return qfalse;
		}
		VectorCopy( b, a );
	}
	return qtrue;
}

// the point of the segment [a, b] nearest x, and its distance
static double CM_SegmentNearest( const double x[3], const double a[3], const double b[3], double out[3] ) {
	double ab[3], t, l;
	int i;
	for ( i = 0; i < 3; i++ ) {
		ab[i] = b[i] - a[i];
	}
	l = CM_Dot( ab, ab );
	t = l > 0 ? ( ( x[0] - a[0] ) * ab[0] + ( x[1] - a[1] ) * ab[1] + ( x[2] - a[2] ) * ab[2] ) / l : 0;
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	for ( i = 0; i < 3; i++ ) {
		out[i] = a[i] + t * ab[i];
		ab[i] = x[i] - out[i];
	}
	return sqrt( CM_Dot( ab, ab ) );
}

// the unit normal m of a parallelogram along e and o: qfalse if they are parallel
static qboolean CM_ParallelogramNormal( const double e[3], const double o[3], double m[3] ) {
	double l;
	m[0] = e[1] * o[2] - e[2] * o[1];
	m[1] = e[2] * o[0] - e[0] * o[2];
	m[2] = e[0] * o[1] - e[1] * o[0];
	l = CM_Dot( m, m );
	if ( l <= 1e-12 * CM_Dot( e, e ) * CM_Dot( o, o ) ) {
		return qfalse;
	}
	l = sqrt( l );
	m[0] /= l;
	m[1] /= l;
	m[2] /= l;
	return qtrue;
}

// the parallelogram a + mu e + lambda o (mu in [0, 1], lambda in [-1, 1])
// with unit normal m: x's height above its plane, and whether x is over it
static qboolean CM_ParallelogramOver( const double x[3], const double a[3], const double e[3], const double o[3],
	const double m[3], double *height, double *mu, double *lambda ) {
	double z[3], ee, eo, oo, ez, oz, det;
	int i;

	for ( i = 0; i < 3; i++ ) {
		z[i] = x[i] - a[i];
	}
	*height = CM_Dot( m, z );
	ee = CM_Dot( e, e );
	oo = CM_Dot( o, o );
	eo = CM_Dot( e, o );
	ez = CM_Dot( e, z );
	oz = CM_Dot( o, z );
	det = ee * oo - eo * eo;
	*mu = ( oo * ez - eo * oz ) / det;
	*lambda = ( ee * oz - eo * ez ) / det;
	return *mu >= -HULL_INSIDE_EPSILON && *mu <= 1 + HULL_INSIDE_EPSILON
		&& *lambda >= -1 - HULL_INSIDE_EPSILON && *lambda <= 1 + HULL_INSIDE_EPSILON;
}

/*
================
CM_HullDistance

How far x is from the brush swept along [-o, o] (0 inside it), the nearest
point of it (onSwept), the point of the brush that is (onBrush), and the
side whose face it is on, or -1 for an edge or a corner
================
*/
static double CM_HullDistance( const cbrush_t *b, const double x[3], const double o[3],
	double onSwept[3], double onBrush[3], int *side ) {
	const qboolean straight = o[0] != 0 || o[1] != 0 || o[2] != 0;
	double lo = -1, hi = 1, best = 1e30, n[3], y[3], p[3], q[3], e[3], g, k, d, h, mu, lambda;
	int i, j, s;

	*side = -1;

	// inside: some point of x + [-o, o] is behind every plane
	for ( i = 0; i < b->numsides && lo <= hi; i++ ) {
		const cplane_t *plane = b->sides[i].plane;
		for ( j = 0; j < 3; j++ ) {
			n[j] = plane->normal[j];
		}
		g = CM_Dot( n, x ) - plane->dist;
		k = CM_Dot( n, o );
		if ( k > 0 ) {
			if ( g / k > lo ) {
				lo = g / k;
			}
		} else if ( k < 0 ) {
			if ( g / k < hi ) {
				hi = g / k;
			}
		} else if ( g > 0 ) {
			hi = -2;
		}
	}
	if ( lo <= hi ) {
		for ( j = 0; j < 3; j++ ) {
			onSwept[j] = x[j];
			onBrush[j] = x[j] - lo * o[j];
		}
		return 0;
	}

	// the faces, moved by the end of the segment their normals favour
	for ( i = 0; i < b->numHullFaces; i++ ) {
		const cHullFace_t *f = &cm.hullFaces[b->firstHullFace + i];
		const cplane_t *plane = b->sides[f->side].plane;
		for ( j = 0; j < 3; j++ ) {
			n[j] = plane->normal[j];
		}
		s = CM_Dot( n, o ) >= 0 ? 1 : -1;
		for ( j = 0; j < 3; j++ ) {
			y[j] = x[j] - s * o[j];
		}
		h = CM_Dot( n, y ) - plane->dist;
		if ( h >= 0 && h < best && CM_HullFaceContains( f, n, y ) ) {
			best = h;
			for ( j = 0; j < 3; j++ ) {
				onSwept[j] = x[j] - h * n[j];
				onBrush[j] = y[j] - h * n[j];
			}
			*side = f->side;
		}
	}

	// the edges at either end of the segment, and swept along it
	for ( i = 0; i < b->numHullEdges; i++ ) {
		double a[3], c[3], a2[3], c2[3];
		CM_HullVert( cm.hullEdges[b->firstHullEdge + i][0], a );
		CM_HullVert( cm.hullEdges[b->firstHullEdge + i][1], c );
		for ( s = 1; s >= -1; s -= 2 ) {
			for ( j = 0; j < 3; j++ ) {
				a2[j] = a[j] + s * o[j];
				c2[j] = c[j] + s * o[j];
			}
			d = CM_SegmentNearest( x, a2, c2, p );
			if ( d < best ) {
				best = d;
				for ( j = 0; j < 3; j++ ) {
					onSwept[j] = p[j];
					onBrush[j] = p[j] - s * o[j];
				}
				*side = -1;
			}
			if ( !straight ) {
				break;
			}
		}
		if ( straight ) {
			for ( j = 0; j < 3; j++ ) {
				e[j] = c[j] - a[j];
			}
			if ( CM_ParallelogramNormal( e, o, n ) && CM_ParallelogramOver( x, a, e, o, n, &h, &mu, &lambda )
				&& fabs( h ) < best ) {
				best = fabs( h );
				for ( j = 0; j < 3; j++ ) {
					onBrush[j] = a[j] + mu * e[j];
					onSwept[j] = onBrush[j] + lambda * o[j];
				}
				*side = -1;
			}
		}
	}

	// the corners swept along the segment
	for ( i = 0; i < b->numHullVerts; i++ ) {
		double v[3];
		CM_HullVert( b->firstHullVert + i, v );
		for ( j = 0; j < 3; j++ ) {
			p[j] = v[j] - o[j];
			q[j] = v[j] + o[j];
		}
		d = CM_SegmentNearest( x, p, q, y );
		if ( d < best ) {
			best = d;
			VectorCopy( y, onSwept );
			VectorCopy( v, onBrush );
			*side = -1;
		}
	}

	return best;
}

// when p0 + t dir first comes within radius of the segment [a, b] through
// its side (its ends are spheres, tested apart), or -1
static double CM_CylinderEntry( const double p0[3], const double dir[3], const double a[3], const double b[3],
	double radius ) {
	double ab[3], w[3], dp[3], wp[3], l, dd, wd, t, at;
	int i;

	for ( i = 0; i < 3; i++ ) {
		ab[i] = b[i] - a[i];
		w[i] = p0[i] - a[i];
	}
	l = CM_Dot( ab, ab );
	if ( l <= 0 ) {
		return -1;
	}
	dd = CM_Dot( dir, ab ) / l;
	wd = CM_Dot( w, ab ) / l;
	for ( i = 0; i < 3; i++ ) {
		dp[i] = dir[i] - dd * ab[i];
		wp[i] = w[i] - wd * ab[i];
	}
	t = CM_FirstRoot( CM_Dot( dp, dp ), 2 * CM_Dot( wp, dp ), CM_Dot( wp, wp ) - radius * radius );
	if ( t < 0 ) {
		return -1;
	}
	at = wd + t * dd;
	return at >= 0 && at <= 1 ? t : -1;
}

static double CM_SphereEntry( const double p0[3], const double dir[3], const double c[3], double radius ) {
	double w[3];
	w[0] = p0[0] - c[0];
	w[1] = p0[1] - c[1];
	w[2] = p0[2] - c[2];
	return CM_FirstRoot( CM_Dot( dir, dir ), 2 * CM_Dot( w, dir ), CM_Dot( w, w ) - radius * radius );
}

/*
================
CM_HullEntry

When the centre, moving from p0 to p0 + dir, first comes within radius of
the brush swept along [-o, o]: the least t in [0, 1], or -1. p0 must be
farther than radius from it, and the entry, if any, between from and to.
================
*/
static double CM_HullEntry( const cbrush_t *b, const double p0[3], const double dir[3], const double o[3],
	double radius, double from, double to ) {
	const qboolean straight = o[0] != 0 || o[1] != 0 || o[2] != 0;
	double best = 2, t, n[3], y[3], e[3], a[3], c[3], a2[3], c2[3], h0, nd, h, mu, lambda, lo[3], hi[3];
	int i, j, s;

	// the box the centre's path from from to to and its reach cover, past
	// which no edge or corner can be met
	for ( j = 0; j < 3; j++ ) {
		lo[j] = p0[j] + ( dir[j] < 0 ? to : from ) * dir[j] - radius - fabs( o[j] ) - 0.01;
		hi[j] = p0[j] + ( dir[j] < 0 ? from : to ) * dir[j] + radius + fabs( o[j] ) + 0.01;
	}

	// the slabs over the moved faces
	for ( i = 0; i < b->numHullFaces; i++ ) {
		const cHullFace_t *f = &cm.hullFaces[b->firstHullFace + i];
		const cplane_t *plane = b->sides[f->side].plane;
		for ( j = 0; j < 3; j++ ) {
			n[j] = plane->normal[j];
		}
		nd = CM_Dot( n, dir );
		if ( nd >= 0 ) {
			continue;
		}
		s = CM_Dot( n, o ) >= 0 ? 1 : -1;
		h0 = CM_Dot( n, p0 ) - s * CM_Dot( n, o ) - plane->dist;
		t = ( radius - h0 ) / nd;
		if ( t < 0 || t >= best ) {
			continue;
		}
		for ( j = 0; j < 3; j++ ) {
			y[j] = p0[j] + t * dir[j] - s * o[j];
		}
		if ( CM_HullFaceContains( f, n, y ) ) {
			best = t;
		}
	}

	// the edges: cylinders at either end of the segment, and the slabs over
	// the parallelograms they sweep
	for ( i = 0; i < b->numHullEdges; i++ ) {
		CM_HullVert( cm.hullEdges[b->firstHullEdge + i][0], a );
		CM_HullVert( cm.hullEdges[b->firstHullEdge + i][1], c );
		for ( j = 0; j < 3; j++ ) {
			if ( ( a[j] < lo[j] && c[j] < lo[j] ) || ( a[j] > hi[j] && c[j] > hi[j] ) ) {
				break;
			}
		}
		if ( j < 3 ) {
			continue;
		}
		for ( s = 1; s >= -1; s -= 2 ) {
			for ( j = 0; j < 3; j++ ) {
				a2[j] = a[j] + s * o[j];
				c2[j] = c[j] + s * o[j];
			}
			t = CM_CylinderEntry( p0, dir, a2, c2, radius );
			if ( t >= 0 && t < best ) {
				best = t;
			}
			if ( !straight ) {
				break;
			}
		}
		if ( straight ) {
			for ( j = 0; j < 3; j++ ) {
				e[j] = c[j] - a[j];
			}
			if ( !CM_ParallelogramNormal( e, o, n ) ) {
				continue;
			}
			// through one of the slab's two faces
			h0 = CM_Dot( n, p0 ) - CM_Dot( n, a );
			nd = CM_Dot( n, dir );
			if ( h0 > radius && nd < 0 ) {
				t = ( radius - h0 ) / nd;
			} else if ( h0 < -radius && nd > 0 ) {
				t = ( -radius - h0 ) / nd;
			} else {
				continue;
			}
			if ( t >= best ) {
				continue;
			}
			for ( j = 0; j < 3; j++ ) {
				y[j] = p0[j] + t * dir[j];
			}
			if ( CM_ParallelogramOver( y, a, e, o, n, &h, &mu, &lambda ) ) {
				best = t;
			}
		}
	}

	// the corners: swept, a cylinder, and a sphere at each end
	for ( i = 0; i < b->numHullVerts; i++ ) {
		CM_HullVert( b->firstHullVert + i, a );
		if ( a[0] < lo[0] || a[1] < lo[1] || a[2] < lo[2] || a[0] > hi[0] || a[1] > hi[1] || a[2] > hi[2] ) {
			continue;
		}
		for ( j = 0; j < 3; j++ ) {
			a2[j] = a[j] - o[j];
			c2[j] = a[j] + o[j];
		}
		if ( straight ) {
			t = CM_CylinderEntry( p0, dir, a2, c2, radius );
			if ( t >= 0 && t < best ) {
				best = t;
			}
			t = CM_SphereEntry( p0, dir, a2, radius );
			if ( t >= 0 && t < best ) {
				best = t;
			}
		}
		t = CM_SphereEntry( p0, dir, c2, radius );
		if ( t >= 0 && t < best ) {
			best = t;
		}
	}

	return best <= 1 ? best : -1;
}

/*
================
CM_TraceCapsuleThroughHull

A capsule against a brush with a hull: exact, with the brush's edges and
corners rounded, and id's planes first (see above). Startsolid and
allsolid as against id's planes; a trace starting within the epsilon stops
only if it moves in (the distance along the trace is convex). The plane is
the side's own on a face, as id's code gives it; on an edge or a corner it
is the normal there, through the brush's nearest point (in the model's
frame, as the sides' planes are), with the flags of the side facing most
the same way.
================
*/
static void CM_TraceCapsuleThroughHull( traceWork_t *tw, const cbrush_t *b ) {
	double p0[3], p1[3], dir[3], o[3], q[3], onSwept[3], onBrush[3], n[3], r, d0, t, tH, tL, len, most;
	int i, j, side, lead;
	qboolean far;

	r = tw->sphere.radius;
	for ( i = 0; i < 3; i++ ) {
		p0[i] = tw->start[i];
		p1[i] = tw->end[i];
		dir[i] = p1[i] - p0[i];
		o[i] = tw->sphere.offset[i];
	}

	// id's planes again, in double: those the start is at least the epsilon
	// in front of (moved out by the radius) mean it isn't inside or within
	// the epsilon, and the last one the centre crosses into, moved out by
	// the epsilon too, is where the exact entry can be soonest
	far = qfalse;
	tH = 0;
	tL = 1;
	lead = -1;
	for ( i = 0; i < b->numsides; i++ ) {
		const cplane_t *plane = b->sides[i].plane;
		double h0, h1, k;
		for ( j = 0; j < 3; j++ ) {
			n[j] = plane->normal[j];
		}
		k = fabs( CM_Dot( n, o ) ) + plane->dist + r;
		h0 = CM_Dot( n, p0 ) - k;
		h1 = CM_Dot( n, p1 ) - k;
		if ( h0 > 0 && ( h1 >= SURFACE_CLIP_EPSILON || h1 >= h0 ) ) {
			return;	// in front of it all the way, as id's code has it
		}
		if ( h0 < SURFACE_CLIP_EPSILON ) {
			if ( h1 > SURFACE_CLIP_EPSILON ) {
				// where it leaves them
				t = ( SURFACE_CLIP_EPSILON - h0 ) / ( h1 - h0 );
				if ( t < tL ) {
					tL = t;
				}
			}
			continue;
		}
		far = qtrue;
		t = ( h0 - SURFACE_CLIP_EPSILON ) / ( h0 - h1 );
		if ( t > tH ) {
			tH = t;
			lead = i;
		}
	}

	if ( !far ) {
		d0 = CM_HullDistance( b, p0, o, onSwept, onBrush, &side );
		if ( d0 <= r ) {
			tw->trace.startsolid = qtrue;
			if ( CM_HullDistance( b, p1, o, onSwept, onBrush, &side ) <= r ) {
				tw->trace.allsolid = qtrue;
				tw->trace.fraction = 0;
				tw->trace.contents = b->contents;
			}
			return;
		}
	} else {
		d0 = r + SURFACE_CLIP_EPSILON;
	}
	if ( dir[0] == 0 && dir[1] == 0 && dir[2] == 0 ) {
		return;
	}
	if ( d0 < r + SURFACE_CLIP_EPSILON ) {
		for ( i = 0; i < 3; i++ ) {
			n[i] = p0[i] - onSwept[i];
		}
		if ( CM_Dot( n, dir ) >= 0 ) {
			return;
		}
		t = 0;
		side = -1;
	} else {
		if ( tH > 1 || tH >= tw->trace.fraction || tH > tL ) {
			return;	// too late, or it leaves one before it enters another
		}
		// entering the last plane over its face: that is the entry
		t = -1;
		side = -1;
		for ( i = 0; i < b->numHullFaces && lead >= 0; i++ ) {
			const cHullFace_t *f = &cm.hullFaces[b->firstHullFace + i];
			if ( f->side == lead ) {
				double s;
				for ( j = 0; j < 3; j++ ) {
					n[j] = b->sides[lead].plane->normal[j];
				}
				s = CM_Dot( n, o ) >= 0 ? 1 : -1;
				for ( j = 0; j < 3; j++ ) {
					q[j] = p0[j] + tH * dir[j] - s * o[j];
				}
				if ( CM_HullFaceContains( f, n, q ) ) {
					t = tH;
					side = lead;
				}
				break;
			}
		}
		if ( t < 0 ) {
			t = CM_HullEntry( b, p0, dir, o, r + SURFACE_CLIP_EPSILON, tH, tL );
			if ( t < 0 ) {
				return;
			}
		}
	}
	if ( t >= tw->trace.fraction ) {
		return;
	}

	if ( side < 0 ) {
		// an edge or a corner, perhaps: what it stops at
		for ( i = 0; i < 3; i++ ) {
			q[i] = p0[i] + t * dir[i];
		}
		len = CM_HullDistance( b, q, o, onSwept, onBrush, &side );
	}
	if ( side >= 0 ) {
		tw->trace.plane = *b->sides[side].plane;
		tw->trace.surfaceFlags = b->sides[side].surfaceFlags;
	} else {
		if ( len > 0 ) {
			for ( i = 0; i < 3; i++ ) {
				n[i] = ( q[i] - onSwept[i] ) / len;
			}
		} else {
			// no radius, and on it: against the trace
			len = sqrt( CM_Dot( dir, dir ) );
			for ( i = 0; i < 3; i++ ) {
				n[i] = -dir[i] / len;
			}
		}
		for ( i = 0; i < 3; i++ ) {
			tw->trace.plane.normal[i] = (float)n[i];
		}
		tw->trace.plane.dist = (float)CM_Dot( n, onBrush );
		tw->trace.plane.type = PlaneTypeForNormal( tw->trace.plane.normal );
		SetPlaneSignbits( &tw->trace.plane );
		most = -2;
		for ( i = 0; i < b->numHullFaces; i++ ) {
			const cbrushside_t *s = &b->sides[cm.hullFaces[b->firstHullFace + i].side];
			const double d = n[0] * s->plane->normal[0] + n[1] * s->plane->normal[1] + n[2] * s->plane->normal[2];
			if ( d > most ) {
				most = d;
				tw->trace.surfaceFlags = s->surfaceFlags;
			}
		}
	}
	tw->trace.fraction = (float)t;
	tw->trace.contents = b->contents;
}

// whether a capsule at tw->start is in a brush with a hull
static qboolean CM_CapsuleInHull( const traceWork_t *tw, const cbrush_t *b ) {
	double x[3], o[3], onSwept[3], onBrush[3];
	int i, side;
	for ( i = 0; i < 3; i++ ) {
		x[i] = tw->start[i];
		o[i] = tw->sphere.offset[i];
	}
	// in front of one of id's planes, moved out by the radius: clear
	for ( i = 0; i < b->numsides; i++ ) {
		const cplane_t *plane = b->sides[i].plane;
		double n[3];
		n[0] = plane->normal[0];
		n[1] = plane->normal[1];
		n[2] = plane->normal[2];
		if ( CM_Dot( n, x ) - fabs( CM_Dot( n, o ) ) - plane->dist - tw->sphere.radius > 0 ) {
			return qfalse;
		}
	}
	return CM_HullDistance( b, x, o, onSwept, onBrush, &side ) <= tw->sphere.radius ? qtrue : qfalse;
}


/*
===============================================================================

POSITION TESTING

===============================================================================
*/

/*
================
CM_TestBoxInBrush
================
*/
static void CM_TestBoxInBrush( traceWork_t *tw, const cbrush_t *brush ) {
	int			i;
	cplane_t	*plane;
#ifdef USE_FIXED_PRECISION
	double		dist;
	double		d1;
	double		t;
#else
	float		dist;
	float		d1;
	float		t;
#endif
	cbrushside_t	*side;
	vec3_t		startp;

	if (!brush->numsides) {
		return;
	}

	// special test for axial
	if ( tw->bounds[0][0] > brush->bounds[1][0]
		|| tw->bounds[0][1] > brush->bounds[1][1]
		|| tw->bounds[0][2] > brush->bounds[1][2]
		|| tw->bounds[1][0] < brush->bounds[0][0]
		|| tw->bounds[1][1] < brush->bounds[0][1]
		|| tw->bounds[1][2] < brush->bounds[0][2]
		) {
		return;
	}

	if ( tw->sphere.use && brush->numHullFaces ) {
		// exact, with rounded edges and corners (#242)
		if ( !CM_CapsuleInHull( tw, brush ) ) {
			return;
		}
	} else if ( tw->sphere.use ) {
		// the first six planes are the axial planes, so we only
		// need to test the remainder
		for ( i = 6 ; i < brush->numsides ; i++ ) {
			side = brush->sides + i;
			plane = side->plane;

			// adjust the plane distance appropriately for radius
			dist = plane->dist + tw->sphere.radius;
			// find the closest point on the capsule to the plane
#ifdef USE_FIXED_PRECISION
			t = DotProductDP( plane->normal, tw->sphere.offset );
			if ( t > 0 ) {
				VectorSubtractDP( tw->start, tw->sphere.offset, startp );
			} else {
				VectorAddDP( tw->start, tw->sphere.offset, startp );
			}
			d1 = DotProductDP( startp, plane->normal ) - dist;
#else
			t = DotProduct( plane->normal, tw->sphere.offset );
			if ( t > 0 ) {
				VectorSubtract( tw->start, tw->sphere.offset, startp );
			} else {
				VectorAdd( tw->start, tw->sphere.offset, startp );
			}
			d1 = DotProduct( startp, plane->normal ) - dist;
#endif
			// if completely in front of face, no intersection
			if ( d1 > 0 ) {
				return;
			}
		}
	} else {
		// the first six planes are the axial planes, so we only
		// need to test the remainder
		for ( i = 6 ; i < brush->numsides ; i++ ) {
			side = brush->sides + i;
			plane = side->plane;

			// adjust the plane distance appropriately for mins/maxs
#ifdef USE_FIXED_PRECISION
			dist = plane->dist - DotProduct( tw->offsets[ plane->signbits ], plane->normal );
			d1 = DotProductDP( tw->start, plane->normal ) - dist;
#else
			dist = plane->dist - DotProduct( tw->offsets[ plane->signbits ], plane->normal );
			d1 = DotProduct( tw->start, plane->normal ) - dist;
#endif
			// if completely in front of face, no intersection
			if ( d1 > 0 ) {
				return;
			}
		}
	}

	// inside this brush
	tw->trace.startsolid = tw->trace.allsolid = qtrue;
	tw->trace.fraction = 0;
	tw->trace.contents = brush->contents;
}


/*
================
CM_TestInLeaf
================
*/
static void CM_TestInLeaf( traceWork_t *tw, const cLeaf_t *leaf ) {
	int			k;
	int			brushnum;
	cbrush_t	*b;
	cPatch_t	*patch;

	// test box position against all brushes in the leaf
	for (k=0 ; k<leaf->numLeafBrushes ; k++) {
		brushnum = cm.leafbrushes[leaf->firstLeafBrush+k];
		b = &cm.brushes[brushnum];
		if (b->checkcount == cm.checkcount) {
			continue;	// already checked this brush in another leaf
		}
		b->checkcount = cm.checkcount;

		if ( !(b->contents & tw->contents)) {
			continue;
		}

		CM_TestBoxInBrush( tw, b );
		if ( tw->trace.allsolid ) {
			return;
		}
	}

	// test against all patches
#ifdef BSPC
	if (1) {
#else
	if ( !cm_noCurves->integer ) {
#endif //BSPC
		for ( k = 0 ; k < leaf->numLeafSurfaces ; k++ ) {
			patch = cm.surfaces[ cm.leafsurfaces[ leaf->firstLeafSurface + k ] ];
			if ( !patch ) {
				continue;
			}
			if ( patch->checkcount == cm.checkcount ) {
				continue;	// already checked this brush in another leaf
			}
			patch->checkcount = cm.checkcount;

			if ( !(patch->contents & tw->contents)) {
				continue;
			}

			if ( CM_PositionTestInPatchCollide( tw, patch->pc ) ) {
				tw->trace.startsolid = tw->trace.allsolid = qtrue;
				tw->trace.fraction = 0;
				tw->trace.contents = patch->contents;
				return;
			}
		}
	}
}


/*
==================
CM_PositionTest
==================
*/
#define	MAX_POSITION_LEAFS	1024
static void CM_PositionTest( traceWork_t *tw ) {
	int		leafs[MAX_POSITION_LEAFS];
	int		i;
	leafList_t	ll;

	// identify the leafs we are touching
	VectorAdd( tw->start, tw->size[0], ll.bounds[0] );
	VectorAdd( tw->start, tw->size[1], ll.bounds[1] );

	for (i=0 ; i<3 ; i++) {
		ll.bounds[0][i] -= 1;
		ll.bounds[1][i] += 1;
	}

	ll.count = 0;
	ll.maxcount = MAX_POSITION_LEAFS;
	ll.list = leafs;
	ll.storeLeafs = CM_StoreLeafs;
	ll.lastLeaf = 0;
	ll.overflowed = qfalse;

	cm.checkcount++;

	CM_BoxLeafnums_r( &ll, 0 );


	cm.checkcount++;

	// test the contents of the leafs
	for (i=0 ; i < ll.count ; i++) {
		CM_TestInLeaf( tw, &cm.leafs[leafs[i]] );
		if ( tw->trace.allsolid ) {
			break;
		}
	}
}

/*
===============================================================================

TRACING

===============================================================================
*/


/*
================
CM_TraceThroughPatch
================
*/
static void CM_TraceThroughPatch( traceWork_t *tw, const cPatch_t *patch ) {
	float		oldFrac;

	c_patch_traces++;

	oldFrac = tw->trace.fraction;

	CM_TraceThroughPatchCollide( tw, patch->pc );

	if ( tw->trace.fraction < oldFrac ) {
		tw->trace.surfaceFlags = patch->surfaceFlags;
		tw->trace.contents = patch->contents;
	}
}


/*
================
CM_TraceThroughBrush
================
*/
static void CM_TraceThroughBrush( traceWork_t *tw, const cbrush_t *brush ) {
	int			i;
	cplane_t	*plane, *clipplane;
#ifdef USE_FIXED_PRECISION
	double		dist;
	double		d1, d2;
	double		t;
#else
	float		dist;
	float		d1, d2;
	float		t;
#endif
	float		enterFrac, leaveFrac;
	qboolean	getout, startout;
	float		f;
	cbrushside_t	*side, *leadside;
	vec3_t		startp;
	vec3_t		endp;

	enterFrac = -1.0;
	leaveFrac = 1.0;
	clipplane = NULL;

	if ( !brush->numsides ) {
		return;
	}

	c_brush_traces++;

	// a capsule: exact, with the brush's edges and corners rounded (#242)
	if ( tw->sphere.use && brush->numHullFaces ) {
		CM_TraceCapsuleThroughHull( tw, brush );
		return;
	}

	getout = qfalse;
	startout = qfalse;

	leadside = NULL;

	if ( tw->sphere.use ) {
		//
		// compare the trace against all planes of the brush
		// find the latest time the trace crosses a plane towards the interior
		// and the earliest time the trace crosses a plane towards the exterior
		//
		for (i = 0; i < brush->numsides; i++) {
			side = brush->sides + i;
			plane = side->plane;

			// adjust the plane distance appropriately for radius
			dist = plane->dist + tw->sphere.radius;

			// find the closest point on the capsule to the plane
#ifdef USE_FIXED_PRECISION
			t = DotProductDP( plane->normal, tw->sphere.offset );
			if ( t > 0 )
			{
				VectorSubtractDP( tw->start, tw->sphere.offset, startp );
				VectorSubtractDP( tw->end, tw->sphere.offset, endp );
			}
			else
			{
				VectorAddDP( tw->start, tw->sphere.offset, startp );
				VectorAddDP( tw->end, tw->sphere.offset, endp );
			}

			d1 = DotProductDP( startp, plane->normal ) - dist;
			d2 = DotProductDP( endp, plane->normal ) - dist;
#else
			t = DotProduct( plane->normal, tw->sphere.offset );
			if ( t > 0 )
			{
				VectorSubtract( tw->start, tw->sphere.offset, startp );
				VectorSubtract( tw->end, tw->sphere.offset, endp );
			}
			else
			{
				VectorAdd( tw->start, tw->sphere.offset, startp );
				VectorAdd( tw->end, tw->sphere.offset, endp );
			}

			d1 = DotProduct( startp, plane->normal ) - dist;
			d2 = DotProduct( endp, plane->normal ) - dist;
#endif
			if (d2 > 0) {
				getout = qtrue;	// endpoint is not in solid
			}
			if (d1 > 0) {
				startout = qtrue;
			}

			// if completely in front of face, no intersection with the entire brush
			if (d1 > 0 && ( d2 >= SURFACE_CLIP_EPSILON || d2 >= d1 )  ) {
				return;
			}

			// if it doesn't cross the plane, the plane isn't relevant
			if (d1 <= 0 && d2 <= 0 ) {
				continue;
			}

			// crosses face
			if (d1 > d2) {	// enter
				f = (d1-SURFACE_CLIP_EPSILON) / (d1-d2);
				if ( f < 0 ) {
					f = 0;
				}
				if (f > enterFrac) {
					enterFrac = f;
					clipplane = plane;
					leadside = side;
				}
			} else {	// leave
				f = (d1+SURFACE_CLIP_EPSILON) / (d1-d2);
				if ( f > 1 ) {
					f = 1;
				}
				if (f < leaveFrac) {
					leaveFrac = f;
				}
			}
		}
	} else {
		//
		// compare the trace against all planes of the brush
		// find the latest time the trace crosses a plane towards the interior
		// and the earliest time the trace crosses a plane towards the exterior
		//
		for (i = 0; i < brush->numsides; i++) {
			side = brush->sides + i;
			plane = side->plane;

			// adjust the plane distance appropriately for mins/maxs
#ifdef USE_FIXED_PRECISION
			dist = plane->dist - DotProductDP( tw->offsets[ plane->signbits ], plane->normal );

			d1 = DotProductDP( tw->start, plane->normal ) - dist;
			d2 = DotProductDP( tw->end, plane->normal ) - dist;
#else
			dist = plane->dist - DotProduct( tw->offsets[ plane->signbits ], plane->normal );

			d1 = DotProduct( tw->start, plane->normal ) - dist;
			d2 = DotProduct( tw->end, plane->normal ) - dist;
#endif
			if (d2 > 0) {
				getout = qtrue;	// endpoint is not in solid
			}
			if (d1 > 0) {
				startout = qtrue;
			}

			// if completely in front of face, no intersection with the entire brush
			if (d1 > 0 && ( d2 >= SURFACE_CLIP_EPSILON || d2 >= d1 )  ) {
				return;
			}

			// if it doesn't cross the plane, the plane isn't relevant
			if (d1 <= 0 && d2 <= 0 ) {
				continue;
			}

			// crosses face
			if (d1 > d2) {	// enter
				f = (d1-SURFACE_CLIP_EPSILON) / (d1-d2);
				if ( f < 0 ) {
					f = 0;
				}
				if (f > enterFrac) {
					enterFrac = f;
					clipplane = plane;
					leadside = side;
				}
			} else {	// leave
				f = (d1+SURFACE_CLIP_EPSILON) / (d1-d2);
				if ( f > 1 ) {
					f = 1;
				}
				if (f < leaveFrac) {
					leaveFrac = f;
				}
			}
		}
	}

	//
	// all planes have been checked, and the trace was not
	// completely outside the brush
	//
	if (!startout) {	// original point was inside brush
		tw->trace.startsolid = qtrue;
		if (!getout) {
			tw->trace.allsolid = qtrue;
			tw->trace.fraction = 0;
			tw->trace.contents = brush->contents;
		}
		return;
	}

	if (enterFrac < leaveFrac) {
		if (enterFrac > -1 && enterFrac < tw->trace.fraction) {
			if (enterFrac < 0) {
				enterFrac = 0;
			}
			tw->trace.fraction = enterFrac;
			if ( clipplane != NULL ) {
				tw->trace.plane = *clipplane;
			}
			if ( leadside != NULL ) {
				tw->trace.surfaceFlags = leadside->surfaceFlags;
			}
			tw->trace.contents = brush->contents;
		}
	}
}


/*
================
CM_TraceThroughLeaf
================
*/
static void CM_TraceThroughLeaf( traceWork_t *tw, const cLeaf_t *leaf ) {
	int			k;
	int			brushnum;
	cbrush_t	*b;
	cPatch_t	*patch;

	// trace line against all brushes in the leaf
	for ( k = 0 ; k < leaf->numLeafBrushes ; k++ ) {
		brushnum = cm.leafbrushes[leaf->firstLeafBrush+k];

		b = &cm.brushes[brushnum];
		if ( b->checkcount == cm.checkcount ) {
			continue;	// already checked this brush in another leaf
		}
		b->checkcount = cm.checkcount;

		if ( !(b->contents & tw->contents) ) {
			continue;
		}

		if ( !CM_BoundsIntersect( tw->bounds[0], tw->bounds[1],
					b->bounds[0], b->bounds[1] ) ) {
			continue;
		}

		CM_TraceThroughBrush( tw, b );
		if ( !tw->trace.fraction ) {
			return;
		}
	}

	// trace line against all patches in the leaf
#ifdef BSPC
	if (1) {
#else
	if ( !cm_noCurves->integer ) {
#endif
		for ( k = 0 ; k < leaf->numLeafSurfaces ; k++ ) {
			patch = cm.surfaces[ cm.leafsurfaces[ leaf->firstLeafSurface + k ] ];
			if ( !patch ) {
				continue;
			}
			if ( patch->checkcount == cm.checkcount ) {
				continue;	// already checked this patch in another leaf
			}
			patch->checkcount = cm.checkcount;

			if ( !(patch->contents & tw->contents) ) {
				continue;
			}

			CM_TraceThroughPatch( tw, patch );
			if ( !tw->trace.fraction ) {
				return;
			}
		}
	}
}

/*
===============================================================================

TEMPORARY CAPSULES, AND CAPSULES AGAINST TEMPORARY BOXES

A temporary capsule (CM_TempBoxModel( mins, maxs, qtrue )) is vertical, on
the centre of its bounds, its radius the smallest of the x, y and z half
sizes, so it never reaches outside its bounds (#241). A moving capsule is
made the same way (CM_CapsuleRadius).
A box or a capsule traced against it meets it where the moving shape's
centre reaches a box with rounded edges and corners: the capsule's straight
part stretched by the box's half sizes (or by the moving capsule's straight
part), rounded by the capsule's radius (or by both radii). A capsule traced
against a temporary box meets the same shape, with the roles swapped
(#239). That shape is convex, and the trace finds where the centre first
reaches it exactly, in double precision, stopping SURFACE_CLIP_EPSILON short
as against a brush. A trace that starts inside is startsolid as against a
brush: allsolid with fraction 0 when it ends inside too, otherwise free to
move out. The capsule is CONTENTS_BODY, as the temporary box is (#174).
The plane is the shape's normal where the centre stops, through the moving
centre in world space, as id's capsule code had it; a box or point traced
against a temporary box still gets the box's face plane, in its own frame.

A capsule against the world's brushes and inline models is exact too, with
the brushes' edges and corners rounded (#242, CAPSULES AGAINST BRUSHES).

===============================================================================
*/

// the distance from p to the box [-half, half], and the direction from the
// box's nearest point to p
static double CM_DistanceToBox( const double p[3], const double half[3], double dir[3] ) {
	double d = 0, g;
	int i;
	for ( i = 0; i < 3; i++ ) {
		g = p[i] > half[i] ? p[i] - half[i] : p[i] < -half[i] ? p[i] + half[i] : 0;
		dir[i] = g;
		d += g * g;
	}
	return sqrt( d );
}

// the smaller root of a t^2 + b t + c = 0 if it is >= 0, otherwise -1
static double CM_FirstRoot( double a, double b, double c ) {
	double disc, t;
	if ( a <= 0 ) {
		return -1;
	}
	disc = b * b - 4 * a * c;
	if ( disc < 0 ) {
		return -1;
	}
	if ( c <= 0 ) {
		// already on or in it, as rounding may leave a point the caller
		// found outside: entering if moving in
		return b < 0 ? 0 : -1;
	}
	t = ( -b - sqrt( disc ) ) / ( 2 * a );
	return t >= 0 ? t : -1;
}

/*
================
CM_RoundedBoxEntry

When a point moving from p0 to p0 + dir first comes within radius of the
box [-half, half]: the least t in [0, 1], or -1. p0 must be farther away
than radius. The rounded box is the union of the box grown by radius along
one axis at a time, a cylinder on each edge and a sphere on each corner;
the point starts outside all of them, so it enters the union where it
first enters one of them.
================
*/
static double CM_RoundedBoxEntry( const double p0[3], const double dir[3], const double half[3], double radius ) {
	double best = 2, t, lo, hi, t1, t2, ext, u, v, w[3];
	int i, a, j, k, sj, sk, corner;

	// the box grown along axis i
	for ( i = 0; i < 3; i++ ) {
		lo = 0;
		hi = 1;
		for ( a = 0; a < 3 && lo <= hi; a++ ) {
			ext = half[a] + ( a == i ? radius : 0 );
			if ( dir[a] == 0 ) {
				if ( p0[a] > ext || p0[a] < -ext ) {
					hi = -1;
				}
				continue;
			}
			t1 = ( -ext - p0[a] ) / dir[a];
			t2 = ( ext - p0[a] ) / dir[a];
			if ( t1 > t2 ) {
				t = t1; t1 = t2; t2 = t;
			}
			if ( t1 > lo ) {
				lo = t1;
			}
			if ( t2 < hi ) {
				hi = t2;
			}
		}
		if ( lo <= hi && lo < best ) {
			best = lo;
		}
	}

	// the cylinders on the edges along axis i, through their sides (a point
	// entering one through its end enters a corner's sphere no later)
	for ( i = 0; i < 3; i++ ) {
		j = ( i + 1 ) % 3;
		k = ( i + 2 ) % 3;
		for ( sj = -1; sj <= 1; sj += 2 ) {
			for ( sk = -1; sk <= 1; sk += 2 ) {
				u = p0[j] - sj * half[j];
				v = p0[k] - sk * half[k];
				t = CM_FirstRoot( dir[j] * dir[j] + dir[k] * dir[k], 2 * ( u * dir[j] + v * dir[k] ),
					u * u + v * v - radius * radius );
				if ( t >= 0 && t < best && fabs( p0[i] + t * dir[i] ) <= half[i] ) {
					best = t;
				}
			}
		}
	}

	// the spheres on the corners
	for ( corner = 0; corner < 8; corner++ ) {
		for ( a = 0; a < 3; a++ ) {
			w[a] = p0[a] - ( ( corner >> a ) & 1 ? half[a] : -half[a] );
		}
		t = CM_FirstRoot( dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2],
			2 * ( w[0] * dir[0] + w[1] * dir[1] + w[2] * dir[2] ),
			w[0] * w[0] + w[1] * w[1] + w[2] * w[2] - radius * radius );
		if ( t >= 0 && t < best ) {
			best = t;
		}
	}

	return best <= 1 ? best : -1;
}

/*
================
CM_TraceThroughRoundedBox

The moving centre against the box [centre - half, centre + half] (in the
model's frame) rounded by radius, a temporary capsule or box: CONTENTS_BODY
================
*/
static void CM_TraceThroughRoundedBox( traceWork_t *tw, const double centre[3], const double half[3], double radius ) {
	double p0[3], p1[3], dir[3], q[3], n[3], d0, t, len;
	int i;

	// temporary capsules and boxes are CONTENTS_BODY
	if ( !( tw->contents & CONTENTS_BODY ) ) {
		return;
	}

	for ( i = 0; i < 3; i++ ) {
		p0[i] = tw->start[i] - centre[i];
		p1[i] = tw->end[i] - centre[i];
		dir[i] = p1[i] - p0[i];
	}

	d0 = CM_DistanceToBox( p0, half, n );
	if ( d0 <= radius ) {
		tw->trace.startsolid = qtrue;
		if ( CM_DistanceToBox( p1, half, q ) <= radius ) {
			tw->trace.allsolid = qtrue;
			tw->trace.fraction = 0;
			tw->trace.contents = CONTENTS_BODY;
		}
		return;
	}
	if ( dir[0] == 0 && dir[1] == 0 && dir[2] == 0 ) {
		return;
	}
	if ( d0 < radius + SURFACE_CLIP_EPSILON ) {
		// within the epsilon of its surface: stopped if moving in. The
		// distance along the trace is convex, so a trace that doesn't move
		// in at its start never does.
		if ( n[0] * dir[0] + n[1] * dir[1] + n[2] * dir[2] >= 0 ) {
			return;
		}
		t = 0;
	} else {
		t = CM_RoundedBoxEntry( p0, dir, half, radius + SURFACE_CLIP_EPSILON );
		if ( t < 0 ) {
			return;
		}
	}
	if ( t >= tw->trace.fraction ) {
		return;
	}

	// the plane through the moving centre where it stops, facing it
	for ( i = 0; i < 3; i++ ) {
		q[i] = p0[i] + t * dir[i];
	}
	len = CM_DistanceToBox( q, half, n );
	if ( len > 0 ) {
		for ( i = 0; i < 3; i++ ) {
			n[i] /= len;
		}
	} else {
		// no radius: the face it stopped on
		int axis = 0;
		double most = -1e30;
		for ( i = 0; i < 3; i++ ) {
			if ( fabs( q[i] ) - half[i] > most ) {
				most = fabs( q[i] ) - half[i];
				axis = i;
			}
		}
		n[0] = n[1] = n[2] = 0;
		n[axis] = q[axis] < 0 ? -1 : 1;
	}

	tw->trace.fraction = (float)t;
	for ( i = 0; i < 3; i++ ) {
		tw->trace.plane.normal[i] = (float)n[i];
	}
	tw->trace.plane.dist = (float)( n[0] * ( q[0] + centre[0] + tw->modelOrigin[0] )
		+ n[1] * ( q[1] + centre[1] + tw->modelOrigin[1] )
		+ n[2] * ( q[2] + centre[2] + tw->modelOrigin[2] ) );
	tw->trace.plane.type = PlaneTypeForNormal( tw->trace.plane.normal );
	SetPlaneSignbits( &tw->trace.plane );
	tw->trace.surfaceFlags = 0;
	tw->trace.contents = CONTENTS_BODY;
}


/*
================
CM_TraceThroughCapsule

A box (or a point) or a capsule, moving or not, against a temporary capsule
================
*/
static void CM_TraceThroughCapsule( traceWork_t *tw, clipHandle_t model ) {
	vec3_t mins, maxs;
	double centre[3], half[3], radius, straight, hz;
	int i;

	CM_ModelBounds( model, mins, maxs );
	for ( i = 0; i < 3; i++ ) {
		centre[i] = ( (double)mins[i] + maxs[i] ) * 0.5;
	}
	hz = ( (double)maxs[2] - mins[2] ) * 0.5;
	radius = CM_CapsuleRadius( ( (double)maxs[0] - mins[0] ) * 0.5, ( (double)maxs[1] - mins[1] ) * 0.5, hz );
	straight = hz - radius;	// half the length of its straight part

	if ( tw->sphere.use ) {
		// two capsules: their straight parts end to end, their radii added.
		// The moving capsule is vertical too, as the model doesn't rotate.
		half[0] = half[1] = 0;
		half[2] = fabs( tw->sphere.offset[2] ) + straight;
		radius += tw->sphere.radius;
	} else {
		for ( i = 0; i < 3; i++ ) {
			half[i] = tw->size[1][i];
		}
		half[2] += straight;
	}

	CM_TraceThroughRoundedBox( tw, centre, half, radius );
}


/*
================
CM_TraceCapsuleThroughBox

A capsule, moving or not, against a temporary box (#239). Neither rotates,
so the capsule's centre meets the box stretched along z by the capsule's
straight part, rounded by its radius: the shape a box traced against the
same capsule meets. id's sphere-against-brush code, which the world's
brushes still use, grows each face by the radius and leaves the edges and
corners square, so it stopped up to radius * (sqrt(3) - 1) early.
================
*/
static void CM_TraceCapsuleThroughBox( traceWork_t *tw, clipHandle_t model ) {
	vec3_t mins, maxs;
	double centre[3], half[3];
	int i;

	CM_ModelBounds( model, mins, maxs );
	for ( i = 0; i < 3; i++ ) {
		centre[i] = ( (double)mins[i] + maxs[i] ) * 0.5;
		half[i] = ( (double)maxs[i] - mins[i] ) * 0.5;
	}
	half[2] += fabs( tw->sphere.offset[2] );

	CM_TraceThroughRoundedBox( tw, centre, half, tw->sphere.radius );
}

//=========================================================================================

/*
==================
CM_TraceThroughTree

Traverse all the contacted leafs from the start to the end position.
If the trace is a point, they will be exactly in order, but for larger
trace volumes it is possible to hit something in a later leaf with
a smaller intercept fraction.
==================
*/
static void CM_TraceThroughTree( traceWork_t *tw, int num, float p1f, float p2f, const vec3_t p1, const vec3_t p2 ) {
	cNode_t		*node;
	cplane_t	*plane;
#ifdef USE_FIXED_PRECISION
	double		t1, t2, offset;
#else
	float		t1, t2, offset;
#endif
	float		frac, frac2;
	float		idist;
	vec3_t		mid;
	int			side;
	float		midf;

	if (tw->trace.fraction <= p1f) {
		return;		// already hit something nearer
	}

	// if < 0, we are in a leaf node
	if (num < 0) {
		CM_TraceThroughLeaf( tw, &cm.leafs[-1-num] );
		return;
	}

	//
	// find the point distances to the separating plane
	// and the offset for the size of the box
	//
	node = cm.nodes + num;
	plane = node->plane;

	// adjust the plane distance appropriately for mins/maxs
	if ( plane->type < 3 ) {
		t1 = p1[plane->type] - plane->dist;
		t2 = p2[plane->type] - plane->dist;
		offset = tw->extents[plane->type];
	} else {
#ifdef USE_FIXED_PRECISION
		t1 = DotProductDP( plane->normal, p1 ) - plane->dist;
		t2 = DotProductDP( plane->normal, p2 ) - plane->dist;
#else
		t1 = DotProduct( plane->normal, p1 ) - plane->dist;
		t2 = DotProduct( plane->normal, p2 ) - plane->dist;
#endif
		if ( tw->isPoint ) {
			offset = 0;
		} else {
			// this is silly
			offset = 2048;
		}
	}

	// see which sides we need to consider
	if ( t1 >= offset + 1 && t2 >= offset + 1 ) {
		CM_TraceThroughTree( tw, node->children[0], p1f, p2f, p1, p2 );
		return;
	}
	if ( t1 < -offset - 1 && t2 < -offset - 1 ) {
		CM_TraceThroughTree( tw, node->children[1], p1f, p2f, p1, p2 );
		return;
	}

	// put the crosspoint SURFACE_CLIP_EPSILON pixels on the near side
	if ( t1 < t2 ) {
		idist = 1.0/(t1-t2);
		side = 1;
		frac2 = (t1 + offset + SURFACE_CLIP_EPSILON)*idist;
		frac = (t1 - offset + SURFACE_CLIP_EPSILON)*idist;
	} else if (t1 > t2) {
		idist = 1.0/(t1-t2);
		side = 0;
		frac2 = (t1 - offset - SURFACE_CLIP_EPSILON)*idist;
		frac = (t1 + offset + SURFACE_CLIP_EPSILON)*idist;
	} else {
		side = 0;
		frac = 1;
		frac2 = 0;
	}

	// move up to the node
	if ( frac < 0 ) {
		frac = 0;
	} else if ( frac > 1 ) {
		frac = 1;
	}

	midf = p1f + (p2f - p1f)*frac;

	mid[0] = p1[0] + frac*(p2[0] - p1[0]);
	mid[1] = p1[1] + frac*(p2[1] - p1[1]);
	mid[2] = p1[2] + frac*(p2[2] - p1[2]);

	CM_TraceThroughTree( tw, node->children[side], p1f, midf, p1, mid );

	// go past the node
	if ( frac2 < 0 ) {
		frac2 = 0;
	} else if ( frac2 > 1 ) {
		frac2 = 1;
	}

	midf = p1f + (p2f - p1f)*frac2;

	mid[0] = p1[0] + frac2*(p2[0] - p1[0]);
	mid[1] = p1[1] + frac2*(p2[1] - p1[1]);
	mid[2] = p1[2] + frac2*(p2[2] - p1[2]);

	CM_TraceThroughTree( tw, node->children[side^1], midf, p2f, mid, p2 );
}


//======================================================================


/*
==================
CM_Trace
==================
*/
static void CM_Trace( trace_t *results, const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs,
						clipHandle_t model, const vec3_t origin, int brushmask, qboolean capsule, const sphere_t *sphere ) {
	int			i;
	traceWork_t	tw;
	vec3_t		offset;
	cmodel_t	*cmod;

	cmod = CM_ClipHandleToModel( model );

	cm.checkcount++;		// for multi-check avoidance

	c_traces++;				// for statistics, may be zeroed

	// fill in a default trace
	Com_Memset( &tw, 0, sizeof(tw) );
	tw.trace.fraction = 1;	// assume it goes the entire distance until shown otherwise
	VectorCopy(origin, tw.modelOrigin);

	if (!cm.numNodes) {
		*results = tw.trace;

		return;	// map not loaded, shouldn't happen
	}

	// allow NULL to be passed in for 0,0,0
	if ( !mins ) {
		mins = vec3_origin;
	}
	if ( !maxs ) {
		maxs = vec3_origin;
	}

	// set basic parms
	tw.contents = brushmask;

	// adjust so that mins and maxs are always symmetric, which
	// avoids some complications with plane expanding of rotated
	// bmodels
	for ( i = 0 ; i < 3 ; i++ ) {
		offset[i] = ( mins[i] + maxs[i] ) * 0.5;
		tw.size[0][i] = mins[i] - offset[i];
		tw.size[1][i] = maxs[i] - offset[i];
		tw.start[i] = start[i] + offset[i];
		tw.end[i] = end[i] + offset[i];
	}

	// if a sphere is already specified
	if ( sphere ) {
		tw.sphere = *sphere;
	}
	else {
		tw.sphere.use = capsule;
		tw.sphere.radius = CM_CapsuleRadius( tw.size[1][0], tw.size[1][1], tw.size[1][2] );
		tw.sphere.halfheight = tw.size[1][2];
		VectorSet( tw.sphere.offset, 0, 0, tw.size[1][2] - tw.sphere.radius );
	}

	tw.maxOffset = tw.size[1][0] + tw.size[1][1] + tw.size[1][2];

	// tw.offsets[signbits] = vector to appropriate corner from origin
	tw.offsets[0][0] = tw.size[0][0];
	tw.offsets[0][1] = tw.size[0][1];
	tw.offsets[0][2] = tw.size[0][2];

	tw.offsets[1][0] = tw.size[1][0];
	tw.offsets[1][1] = tw.size[0][1];
	tw.offsets[1][2] = tw.size[0][2];

	tw.offsets[2][0] = tw.size[0][0];
	tw.offsets[2][1] = tw.size[1][1];
	tw.offsets[2][2] = tw.size[0][2];

	tw.offsets[3][0] = tw.size[1][0];
	tw.offsets[3][1] = tw.size[1][1];
	tw.offsets[3][2] = tw.size[0][2];

	tw.offsets[4][0] = tw.size[0][0];
	tw.offsets[4][1] = tw.size[0][1];
	tw.offsets[4][2] = tw.size[1][2];

	tw.offsets[5][0] = tw.size[1][0];
	tw.offsets[5][1] = tw.size[0][1];
	tw.offsets[5][2] = tw.size[1][2];

	tw.offsets[6][0] = tw.size[0][0];
	tw.offsets[6][1] = tw.size[1][1];
	tw.offsets[6][2] = tw.size[1][2];

	tw.offsets[7][0] = tw.size[1][0];
	tw.offsets[7][1] = tw.size[1][1];
	tw.offsets[7][2] = tw.size[1][2];

	//
	// calculate bounds
	//
	if ( tw.sphere.use ) {
		for ( i = 0 ; i < 3 ; i++ ) {
			if ( tw.start[i] < tw.end[i] ) {
				tw.bounds[0][i] = tw.start[i] - fabs(tw.sphere.offset[i]) - tw.sphere.radius;
				tw.bounds[1][i] = tw.end[i] + fabs(tw.sphere.offset[i]) + tw.sphere.radius;
			} else {
				tw.bounds[0][i] = tw.end[i] - fabs(tw.sphere.offset[i]) - tw.sphere.radius;
				tw.bounds[1][i] = tw.start[i] + fabs(tw.sphere.offset[i]) + tw.sphere.radius;
			}
		}
	}
	else {
		for ( i = 0 ; i < 3 ; i++ ) {
			if ( tw.start[i] < tw.end[i] ) {
				tw.bounds[0][i] = tw.start[i] + tw.size[0][i];
				tw.bounds[1][i] = tw.end[i] + tw.size[1][i];
			} else {
				tw.bounds[0][i] = tw.end[i] + tw.size[0][i];
				tw.bounds[1][i] = tw.start[i] + tw.size[1][i];
			}
		}
	}

	//
	// check for position test special case
	//
	if (start[0] == end[0] && start[1] == end[1] && start[2] == end[2]) {
		if ( model ) {
			if ( model == CAPSULE_MODEL_HANDLE ) {
				CM_TraceThroughCapsule( &tw, model );
			}
			else if ( model == BOX_MODEL_HANDLE && tw.sphere.use ) {
				CM_TraceCapsuleThroughBox( &tw, model );
			}
			else {
				CM_TestInLeaf( &tw, &cmod->leaf );
			}
		} else {
			CM_PositionTest( &tw );
		}
	} else {
		//
		// check for point special case
		//
		if ( tw.size[0][0] == 0 && tw.size[0][1] == 0 && tw.size[0][2] == 0 ) {
			tw.isPoint = qtrue;
			VectorClear( tw.extents );
		} else {
			tw.isPoint = qfalse;
			tw.extents[0] = tw.size[1][0];
			tw.extents[1] = tw.size[1][1];
			tw.extents[2] = tw.size[1][2];
		}

		//
		// general sweeping through world
		//
		if ( model ) {
			if ( model == CAPSULE_MODEL_HANDLE ) {
				CM_TraceThroughCapsule( &tw, model );
			}
			else if ( model == BOX_MODEL_HANDLE && tw.sphere.use ) {
				CM_TraceCapsuleThroughBox( &tw, model );
			}
			else {
				CM_TraceThroughLeaf( &tw, &cmod->leaf );
			}
		} else {
			CM_TraceThroughTree( &tw, 0, 0, 1, tw.start, tw.end );
		}
	}

	// generate endpos from the original, unmodified start/end
	if ( tw.trace.fraction == 1 ) {
		VectorCopy (end, tw.trace.endpos);
	} else {
		for ( i=0 ; i<3 ; i++ ) {
#ifdef USE_FIXED_PRECISION
			// fix ledge at {463, -1067, -39} on q3dm12
			tw.trace.endpos[i] = start[i] + tw.trace.fraction * (double)(end[i] - start[i]);
#else
			tw.trace.endpos[i] = start[i] + tw.trace.fraction * (end[i] - start[i]);
#endif
		}
	}

        // If allsolid is set (was entirely inside something solid), the plane is not valid.
        // If fraction == 1.0, we never hit anything, and thus the plane is not valid.
        // Otherwise, the normal on the plane should have unit length
        assert(tw.trace.allsolid ||
               tw.trace.fraction == 1.0 ||
               VectorLengthSquared(tw.trace.plane.normal) > 0.9999);
	*results = tw.trace;
}


/*
==================
CM_BoxTrace
==================
*/
void CM_BoxTrace( trace_t *results, const vec3_t start, const vec3_t end,
						const vec3_t mins, const vec3_t maxs,
						clipHandle_t model, int brushmask, qboolean capsule ) {
	CM_Trace( results, start, end, mins, maxs, model, vec3_origin, brushmask, capsule, NULL );
}


/*
==================
CM_TransformedBoxTrace

Handles offsetting and rotation of the end points for moving and
rotating entities
==================
*/
void CM_TransformedBoxTrace( trace_t *results, const vec3_t start, const vec3_t end,
						const vec3_t mins, const vec3_t maxs,
						clipHandle_t model, int brushmask,
						const vec3_t origin, const vec3_t angles, qboolean capsule ) {
	trace_t		trace;
	vec3_t		start_l, end_l;
	qboolean	rotated;
	vec3_t		offset;
	vec3_t		symetricSize[2];
	vec3_t		matrix[3], transpose[3];
	int			i;
	float		halfheight;
	float		t;
	sphere_t	sphere;

	if ( !mins ) {
		mins = vec3_origin;
	}
	if ( !maxs ) {
		maxs = vec3_origin;
	}

	// adjust so that mins and maxs are always symmetric, which
	// avoids some complications with plane expanding of rotated
	// bmodels
	for ( i = 0 ; i < 3 ; i++ ) {
		offset[i] = ( mins[i] + maxs[i] ) * 0.5;
		symetricSize[0][i] = mins[i] - offset[i];
		symetricSize[1][i] = maxs[i] - offset[i];
		start_l[i] = start[i] + offset[i];
		end_l[i] = end[i] + offset[i];
	}

	// subtract origin offset
	VectorSubtract( start_l, origin, start_l );
	VectorSubtract( end_l, origin, end_l );

	// rotate start and end into the models frame of reference (temporary
	// boxes and capsules don't rotate)
	if ( model != BOX_MODEL_HANDLE && model != CAPSULE_MODEL_HANDLE &&
		(angles[0] || angles[1] || angles[2]) ) {
		rotated = qtrue;
	} else {
		rotated = qfalse;
	}

	halfheight = symetricSize[ 1 ][ 2 ];

	sphere.use = capsule;
	sphere.radius = CM_CapsuleRadius( symetricSize[1][0], symetricSize[1][1], halfheight );
	sphere.halfheight = halfheight;
	t = halfheight - sphere.radius;

	if (rotated) {
		// rotation on trace line (start-end) instead of rotating the bmodel
		// NOTE: This is still incorrect for bounding boxes because the actual bounding
		//		 box that is swept through the model is not rotated. We cannot rotate
		//		 the bounding box or the bmodel because that would make all the brush
		//		 bevels invalid.
		//		 However this is correct for capsules since a capsule itself is rotated too.
		CreateRotationMatrix(angles, matrix);
		RotatePoint(start_l, matrix);
		RotatePoint(end_l, matrix);
		// rotated sphere offset for capsule: (0 0 t) turned as the trace
		// is. id negated its y, which put the capsule's axis on the wrong
		// side whenever the model had roll (#242).
		sphere.offset[0] = matrix[0][ 2 ] * t;
		sphere.offset[1] = matrix[1][ 2 ] * t;
		sphere.offset[2] = matrix[2][ 2 ] * t;
	}
	else {
		VectorSet( sphere.offset, 0, 0, t );
	}

	// sweep the box through the model
	CM_Trace( &trace, start_l, end_l, symetricSize[0], symetricSize[1], model, origin, brushmask, capsule, &sphere );

	// if the bmodel was rotated and there was a collision
	if ( rotated && trace.fraction != 1.0 ) {
		// rotation of bmodel collision plane
		TransposeMatrix(matrix, transpose);
		RotatePoint(trace.plane.normal, transpose);
	}

	// re-calculate the end position of the trace because the trace.endpos
	// calculated by CM_Trace could be rotated and have an offset
	trace.endpos[0] = start[0] + trace.fraction * (end[0] - start[0]);
	trace.endpos[1] = start[1] + trace.fraction * (end[1] - start[1]);
	trace.endpos[2] = start[2] + trace.fraction * (end[2] - start[2]);

	*results = trace;
}
