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
// cmodel.c -- model loading

#include "cm_local.h"

#ifdef BSPC

#include "../bspc/l_qfiles.h"

#ifndef BSPC_ENGINE_NAMES_H	// code/bspc links q_math.c, which has it
void SetPlaneSignbits( cplane_t *out ) {
	int	bits, j;

	// for fast box on planeside test
	bits = 0;
	for ( j = 0; j < 3; j++) {
		if ( out->normal[j] < 0 ) {
			bits |= 1<<j;
		}
	}
	out->signbits = bits;
}
#endif
#endif //BSPC

// to allow boxes to be treated as brush models, we allocate
// some extra indexes along with those needed by the map
#define	BOX_BRUSHES		1
#define	BOX_SIDES		6
#define	BOX_LEAFS		2
#define	BOX_PLANES		12

#define	LL(x) x=LittleLong(x)


clipMap_t	cm;
int			c_pointcontents;
int			c_traces, c_brush_traces, c_patch_traces;


static byte *cmod_base;

#ifndef BSPC
cvar_t		*cm_noAreas;
cvar_t		*cm_noCurves;
cvar_t		*cm_playerCurveClip;
#endif

static cmodel_t box_model;
// a temporary capsule's bounds, kept apart from box_model: a box traced
// against a capsule builds a temporary box of its own (#174)
static cmodel_t capsule_model;
static cplane_t *box_planes;
static cbrush_t *box_brush;



static void	CM_InitBoxHull (void);
void	CM_FloodAreaConnections (void);


/*
===============================================================================

					MAP LOADING

===============================================================================
*/

/*
=================
CMod_LoadShaders
=================
*/
static void CMod_LoadShaders( const lump_t *l ) {
	dshader_t	*in, *out;
	int			i, count;

	in = (void *)(cmod_base + l->fileofs);
	if (l->filelen % sizeof(*in)) {
		Com_Error (ERR_DROP, "%s: funny lump size", __func__ );
	}

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error (ERR_DROP, "%s: map with no shaders", __func__ );

	cm.shaders = Hunk_Alloc( count * sizeof( *cm.shaders ), h_current );
	cm.numShaders = count;

	Com_Memcpy( cm.shaders, in, count * sizeof( *cm.shaders ) );

	out = cm.shaders;
	for ( i = 0; i < count; i++, in++, out++ ) {
		out->contentFlags = LittleLong( out->contentFlags );
		out->surfaceFlags = LittleLong( out->surfaceFlags );
	}
}


/*
=================
CMod_LoadSubmodels
=================
*/
static void CMod_LoadSubmodels( const lump_t *l ) {
	dmodel_t	*in;
	cmodel_t	*out;
	int			i, j, count;
	int			*indexes;
	unsigned	firstBrush, numBrushes, firstSurface, numSurfaces;

	in = (void *)(cmod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error( ERR_DROP, "%s: map with no models", __func__ );

	if ( count > MAX_SUBMODELS )
		Com_Error( ERR_DROP, "%s: MAX_SUBMODELS exceeded", __func__ );

	cm.cmodels = Hunk_Alloc( count * sizeof( *cm.cmodels ), h_current );
	cm.numSubModels = count;

	for ( i=0 ; i<count ; i++, in++)
	{
		out = &cm.cmodels[i];

		for (j=0 ; j<3 ; j++)
		{	// spread the mins / maxs by a pixel
			out->mins[j] = LittleFloat (in->mins[j]) - 1;
			out->maxs[j] = LittleFloat (in->maxs[j]) + 1;
		}

		if ( i == 0 ) {
			continue;	// world model doesn't need other info
		}

		firstBrush = LittleLong( in->firstBrush );
		numBrushes = LittleLong( in->numBrushes );
		if ( (uint64_t)firstBrush + numBrushes > cm.numBrushes ) {
			Com_Error( ERR_DROP, "%s: bad brushes", __func__ );
		}

		// make a "leaf" just to hold the model's brushes and surfaces
		out->leaf.numLeafBrushes = numBrushes;
		indexes = Hunk_Alloc( numBrushes * sizeof( *indexes ), h_current );
		out->leaf.firstLeafBrush = indexes - cm.leafbrushes;
		for ( j = 0 ; j < numBrushes ; j++ ) {
			indexes[j] = firstBrush + j;
		}

		firstSurface = LittleLong( in->firstSurface );
		numSurfaces = LittleLong( in->numSurfaces );
		if ( (uint64_t)firstSurface + numSurfaces > cm.numSurfaces ) {
			Com_Error( ERR_DROP, "%s: bad surfaces", __func__ );
		}

		out->leaf.numLeafSurfaces = numSurfaces;
		indexes = Hunk_Alloc( numSurfaces * sizeof( *indexes ), h_current );
		out->leaf.firstLeafSurface = indexes - cm.leafsurfaces;
		for ( j = 0 ; j < numSurfaces ; j++ ) {
			indexes[j] = firstSurface + j;
		}
	}
}


/*
=================
CMod_LoadNodes

=================
*/
static void CMod_LoadNodes( const lump_t *l ) {
	dnode_t	*in;
	cNode_t	*out;
	int		i, j, count;
	unsigned child, num;

	in = (dnode_t *)(cmod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error( ERR_DROP, "%s: map has no nodes", __func__ );

	cm.nodes = Hunk_Alloc( count * sizeof( *cm.nodes ), h_current );
	cm.numNodes = count;

	out = cm.nodes;

	for ( i = 0; i < count; i++, out++, in++ )
	{
		num = LittleLong( in->planeNum );
		if ( num >= cm.numPlanes )
			Com_Error( ERR_DROP, "%s: bad planeNum", __func__ );

		out->plane = cm.planes + num;
		for ( j = 0; j < 2; j++ )
		{
			child = LittleLong( in->children[j] );
			if ( child & 0x80000000 ) {
				if ( ~child >= cm.numLeafs )
					Com_Error( ERR_DROP, "%s: bad leaf", __func__ );
			} else {
				if ( child >= count )
					Com_Error( ERR_DROP, "%s: bad node", __func__ );
			}
			out->children[j] = child;
		}
	}

}

/*
=================
CM_BoundBrush

=================
*/
static void CM_BoundBrush( cbrush_t *b ) {
	b->bounds[0][0] = -b->sides[0].plane->dist;
	b->bounds[1][0] = b->sides[1].plane->dist;

	b->bounds[0][1] = -b->sides[2].plane->dist;
	b->bounds[1][1] = b->sides[3].plane->dist;

	b->bounds[0][2] = -b->sides[4].plane->dist;
	b->bounds[1][2] = b->sides[5].plane->dist;
}


/*
=================
CMod_LoadBrushes

=================
*/
static void CMod_LoadBrushes( const lump_t *l ) {
	dbrush_t	*in;
	cbrush_t	*out;
	int			i, count;
	unsigned	firstSide, numSides;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);

	cm.brushes = Hunk_Alloc( ( BOX_BRUSHES + count ) * sizeof( *cm.brushes ), h_current );
	cm.numBrushes = count;

	out = cm.brushes;

	for ( i = 0; i < count; i++, out++, in++ ) {
		firstSide = LittleLong( in->firstSide );
		numSides = LittleLong( in->numSides );
		if ( (uint64_t)firstSide + numSides > cm.numBrushSides )
			Com_Error( ERR_DROP, "%s: bad brushsides", __func__ );

		out->sides = cm.brushsides + firstSide;
		out->numsides = numSides;

		out->shaderNum = LittleLong( in->shaderNum );
		if ( out->shaderNum < 0 || out->shaderNum >= cm.numShaders ) {
			Com_Error( ERR_DROP, "%s: bad shaderNum: %i", __func__, out->shaderNum );
		}
		out->contents = cm.shaders[out->shaderNum].contentFlags;

		CM_BoundBrush( out );
	}

}


/*
===============================================================================

BRUSH HULLS (#242)

A capsule traced against a brush meets it with rounded edges and corners,
which needs the brush's corners, edges and faces; id's planes alone give
square ones. They are built here once, at load, from the planes, in double
precision (no fused multiply-add: the build disables contraction), so every
machine gets the same hulls, and the corners kept in single precision, as the
map's planes are:

  - the corners are the points where three planes meet and that lie inside
    all of them, welded within HULL_EPSILON;
  - a face is a side with three or more corners on its plane, in order round
    its normal, and some area: a bevel plane, which only touches an edge or
    a corner, has none;
  - the edges are the faces' sides.

A brush whose hull doesn't come out as a closed convex polyhedron (corners
- edges + faces = 2), or is larger than the limits here, gets none, and a
capsule traced against it is id's code.

===============================================================================
*/

#define HULL_EPSILON		0.01
#define HULL_MAX_VERTS		256
#define HULL_MAX_INDICES	1024
#define HULL_MAX_EDGES		512

static double	hull_verts[HULL_MAX_VERTS][3];
static int		hull_numVerts;
static cHullFace_t	hull_faces[HULL_MAX_INDICES / 3];
static int		hull_numFaces;
static int		hull_indices[HULL_MAX_INDICES];
static int		hull_numIndices;
static int		hull_edges[HULL_MAX_EDGES][2];
static int		hull_numEdges;

// a brush's hull into the hull_ arrays, its indices numbered from 0: qfalse
// if it has none
static qboolean CM_BuildHull( const cbrush_t *b ) {
	int i, j, k, s, v;

	hull_numVerts = hull_numFaces = hull_numIndices = hull_numEdges = 0;
	if ( b->numsides < 4 ) {
		return qfalse;
	}

	// the corners
	for ( i = 0; i < b->numsides; i++ ) {
		const cplane_t *p1 = b->sides[i].plane;
		for ( j = i + 1; j < b->numsides; j++ ) {
			const cplane_t *p2 = b->sides[j].plane;
			for ( k = j + 1; k < b->numsides; k++ ) {
				const cplane_t *p3 = b->sides[k].plane;
				double n1[3], n2[3], n3[3], c23[3], c31[3], c12[3], det, x[3];
				qboolean keep = qtrue;

				for ( v = 0; v < 3; v++ ) {
					n1[v] = p1->normal[v];
					n2[v] = p2->normal[v];
					n3[v] = p3->normal[v];
				}
				c23[0] = n2[1] * n3[2] - n2[2] * n3[1];
				c23[1] = n2[2] * n3[0] - n2[0] * n3[2];
				c23[2] = n2[0] * n3[1] - n2[1] * n3[0];
				det = n1[0] * c23[0] + n1[1] * c23[1] + n1[2] * c23[2];
				if ( det > -1e-6 && det < 1e-6 ) {
					continue;	// two of the planes are parallel
				}
				c31[0] = n3[1] * n1[2] - n3[2] * n1[1];
				c31[1] = n3[2] * n1[0] - n3[0] * n1[2];
				c31[2] = n3[0] * n1[1] - n3[1] * n1[0];
				c12[0] = n1[1] * n2[2] - n1[2] * n2[1];
				c12[1] = n1[2] * n2[0] - n1[0] * n2[2];
				c12[2] = n1[0] * n2[1] - n1[1] * n2[0];
				for ( v = 0; v < 3; v++ ) {
					x[v] = ( (double)p1->dist * c23[v] + (double)p2->dist * c31[v] + (double)p3->dist * c12[v] ) / det;
				}
				for ( s = 0; s < b->numsides && keep; s++ ) {
					const cplane_t *p = b->sides[s].plane;
					if ( x[0] * p->normal[0] + x[1] * p->normal[1] + x[2] * p->normal[2] - p->dist > HULL_EPSILON ) {
						keep = qfalse;
					}
				}
				for ( v = 0; v < hull_numVerts && keep; v++ ) {
					const double dx = hull_verts[v][0] - x[0], dy = hull_verts[v][1] - x[1], dz = hull_verts[v][2] - x[2];
					if ( dx * dx + dy * dy + dz * dz < HULL_EPSILON * HULL_EPSILON ) {
						keep = qfalse;
					}
				}
				if ( !keep ) {
					continue;
				}
				if ( hull_numVerts == HULL_MAX_VERTS ) {
					return qfalse;
				}
				hull_verts[hull_numVerts][0] = x[0];
				hull_verts[hull_numVerts][1] = x[1];
				hull_verts[hull_numVerts][2] = x[2];
				hull_numVerts++;
			}
		}
	}
	if ( hull_numVerts < 4 ) {
		return qfalse;
	}

	// the faces: each side's corners, in order round its normal
	for ( s = 0; s < b->numsides; s++ ) {
		const cplane_t *p = b->sides[s].plane;
		double c[3] = { 0, 0, 0 }, u[3], w[3], n[3], len, area;
		double pa[HULL_MAX_VERTS], pb[HULL_MAX_VERTS];
		int *idx = hull_indices + hull_numIndices, count = 0;

		for ( v = 0; v < 3; v++ ) {
			n[v] = p->normal[v];
		}
		for ( v = 0; v < hull_numVerts; v++ ) {
			const double d = hull_verts[v][0] * n[0] + hull_verts[v][1] * n[1] + hull_verts[v][2] * n[2] - p->dist;
			if ( d > -HULL_EPSILON && d < HULL_EPSILON ) {
				if ( hull_numIndices + count == HULL_MAX_INDICES ) {
					return qfalse;
				}
				idx[count++] = v;
			}
		}
		if ( count < 3 ) {
			continue;	// a bevel, touching an edge or a corner
		}
		for ( i = 0; i < count; i++ ) {
			for ( v = 0; v < 3; v++ ) {
				c[v] += hull_verts[idx[i]][v] / count;
			}
		}
		// u from the centre to the corner farthest from it, w = n x u
		len = 0;
		u[0] = u[1] = u[2] = 0;
		for ( i = 0; i < count; i++ ) {
			const double *x = hull_verts[idx[i]];
			const double l = ( x[0] - c[0] ) * ( x[0] - c[0] ) + ( x[1] - c[1] ) * ( x[1] - c[1] ) + ( x[2] - c[2] ) * ( x[2] - c[2] );
			if ( l > len ) {
				len = l;
				for ( v = 0; v < 3; v++ ) {
					u[v] = x[v] - c[v];
				}
			}
		}
		if ( len <= 0 ) {
			continue;
		}
		w[0] = n[1] * u[2] - n[2] * u[1];
		w[1] = n[2] * u[0] - n[0] * u[2];
		w[2] = n[0] * u[1] - n[1] * u[0];
		for ( i = 0; i < count; i++ ) {
			const double *x = hull_verts[idx[i]];
			pa[i] = ( x[0] - c[0] ) * u[0] + ( x[1] - c[1] ) * u[1] + ( x[2] - c[2] ) * u[2];
			pb[i] = ( x[0] - c[0] ) * w[0] + ( x[1] - c[1] ) * w[1] + ( x[2] - c[2] ) * w[2];
		}
		// by angle from u towards w (insertion sort: a face has few corners)
		for ( i = 1; i < count; i++ ) {
			for ( j = i; j > 0; j-- ) {
				const int hi = pb[j - 1] < 0 || ( pb[j - 1] == 0 && pa[j - 1] < 0 );
				const int hj = pb[j] < 0 || ( pb[j] == 0 && pa[j] < 0 );
				double t;
				if ( hi < hj || ( hi == hj && pa[j - 1] * pb[j] - pb[j - 1] * pa[j] >= 0 ) ) {
					break;
				}
				t = pa[j]; pa[j] = pa[j - 1]; pa[j - 1] = t;
				t = pb[j]; pb[j] = pb[j - 1]; pb[j - 1] = t;
				k = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = k;
			}
		}
		area = 0;
		for ( i = 0; i < count; i++ ) {
			j = ( i + 1 ) % count;
			area += pa[i] * pb[j] - pb[i] * pa[j];
		}
		// u and w aren't unit vectors (len is their squared length), so
		// that is twice the area times len
		if ( area < 1e-3 * len ) {
			continue;	// a bevel through an edge, its corners in a line
		}
		if ( hull_numFaces == (int)ARRAY_LEN( hull_faces ) ) {
			return qfalse;
		}
		hull_faces[hull_numFaces].side = s;
		hull_faces[hull_numFaces].firstIndex = hull_numIndices;
		hull_faces[hull_numFaces].numIndices = count;
		hull_numFaces++;
		hull_numIndices += count;

		// the face's sides are the hull's edges, each shared with one other face
		for ( i = 0; i < count; i++ ) {
			int a = idx[i], e = idx[( i + 1 ) % count];
			if ( a > e ) {
				k = a; a = e; e = k;
			}
			for ( k = 0; k < hull_numEdges; k++ ) {
				if ( hull_edges[k][0] == a && hull_edges[k][1] == e ) {
					break;
				}
			}
			if ( k == hull_numEdges ) {
				if ( hull_numEdges == HULL_MAX_EDGES ) {
					return qfalse;
				}
				hull_edges[k][0] = a;
				hull_edges[k][1] = e;
				hull_numEdges++;
			}
		}
	}

	// a closed convex polyhedron
	return hull_numVerts - hull_numEdges + hull_numFaces == 2 ? qtrue : qfalse;
}


/*
=================
CM_BuildBrushHulls

Every brush's hull, for capsules (#242): built twice, once to count and once
to store
=================
*/
static void CM_BuildBrushHulls( void ) {
	int pass, i, v, nv, ne, nf, ni, none;

	nv = ne = nf = ni = none = 0;
	for ( pass = 0; pass < 2; pass++ ) {
		if ( pass ) {
			cm.hullVerts = Hunk_Alloc( ( nv ? nv : 1 ) * sizeof( *cm.hullVerts ), h_current );
			cm.hullEdges = Hunk_Alloc( ( ne ? ne : 1 ) * sizeof( *cm.hullEdges ), h_current );
			cm.hullFaces = Hunk_Alloc( ( nf ? nf : 1 ) * sizeof( *cm.hullFaces ), h_current );
			cm.hullIndices = Hunk_Alloc( ( ni ? ni : 1 ) * sizeof( *cm.hullIndices ), h_current );
			cm.numHullVerts = nv;
			cm.numHullEdges = ne;
			cm.numHullFaces = nf;
			cm.numHullIndices = ni;
			nv = ne = nf = ni = none = 0;
		}
		for ( i = 0; i < cm.numBrushes; i++ ) {
			cbrush_t *b = &cm.brushes[i];
			if ( !CM_BuildHull( b ) ) {
				none++;
				continue;
			}
			if ( pass ) {
				b->firstHullVert = nv;
				b->numHullVerts = hull_numVerts;
				b->firstHullEdge = ne;
				b->numHullEdges = hull_numEdges;
				b->firstHullFace = nf;
				b->numHullFaces = hull_numFaces;
				for ( v = 0; v < hull_numVerts; v++ ) {
					VectorCopy( hull_verts[v], cm.hullVerts[nv + v] );
				}
				for ( v = 0; v < hull_numEdges; v++ ) {
					cm.hullEdges[ne + v][0] = nv + hull_edges[v][0];
					cm.hullEdges[ne + v][1] = nv + hull_edges[v][1];
				}
				for ( v = 0; v < hull_numFaces; v++ ) {
					cm.hullFaces[nf + v] = hull_faces[v];
					cm.hullFaces[nf + v].firstIndex += ni;
				}
				for ( v = 0; v < hull_numIndices; v++ ) {
					cm.hullIndices[ni + v] = nv + hull_indices[v];
				}
			}
			nv += hull_numVerts;
			ne += hull_numEdges;
			nf += hull_numFaces;
			ni += hull_numIndices;
		}
	}
	if ( none ) {
		Com_DPrintf( "%i of %i brushes have no hull: capsules meet them with square edges\n", none, cm.numBrushes );
	}
}


/*
=================
CMod_LoadLeafs
=================
*/
static void CMod_LoadLeafs( const lump_t *l )
{
	int			i;
	cLeaf_t		*out;
	dleaf_t 	*in;
	int			count;
	unsigned	firstLeafBrush, numLeafBrushes, firstLeafSurface, numLeafSurfaces;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error( ERR_DROP, "%s: map with no leafs", __func__ );

	cm.leafs = Hunk_Alloc( ( BOX_LEAFS + count ) * sizeof( *cm.leafs ), h_current );
	cm.numLeafs = count;

	out = cm.leafs;
	for ( i = 0; i < count; i++, in++, out++ )
	{
		out->cluster = LittleLong( in->cluster );
		if ( out->cluster + 1U > INT_MAX - 63U )
			Com_Error( ERR_DROP, "%s: bad cluster", __func__ );

		out->area = LittleLong( in->area );
		if ( out->area + 1U > MAX_MAP_AREAS )
			Com_Error( ERR_DROP, "%s: bad area", __func__ );

		firstLeafBrush = LittleLong( in->firstLeafBrush );
		numLeafBrushes = LittleLong( in->numLeafBrushes );
		if ( (uint64_t)firstLeafBrush + numLeafBrushes > cm.numLeafBrushes )
			Com_Error( ERR_DROP, "%s: bad leafbrushes", __func__ );

		out->firstLeafBrush = firstLeafBrush;
		out->numLeafBrushes = numLeafBrushes;

		firstLeafSurface = LittleLong( in->firstLeafSurface );
		numLeafSurfaces = LittleLong( in->numLeafSurfaces );
		if ( (uint64_t)firstLeafSurface + numLeafSurfaces > cm.numLeafSurfaces )
			Com_Error( ERR_DROP, "%s: bad leafsurfaces", __func__ );

		out->firstLeafSurface = firstLeafSurface;
		out->numLeafSurfaces = numLeafSurfaces;

		if ( out->cluster >= cm.numClusters )
			cm.numClusters = out->cluster + 1;
		if ( out->area >= cm.numAreas )
			cm.numAreas = out->area + 1;
	}

	cm.areas = Hunk_Alloc( cm.numAreas * sizeof( *cm.areas ), h_current );
	cm.areaPortals = Hunk_Alloc( cm.numAreas * cm.numAreas * sizeof( *cm.areaPortals ), h_current );
}


/*
=================
CMod_LoadPlanes
=================
*/
static void CMod_LoadPlanes( const lump_t *l )
{
	int			i, j;
	cplane_t	*out;
	dplane_t 	*in;
	int			count;
	int			bits;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);
	if ( count < 1 )
		Com_Error( ERR_DROP, "%s: map with no planes", __func__ );

	cm.planes = Hunk_Alloc( ( BOX_PLANES + count ) * sizeof( *cm.planes ), h_current );
	cm.numPlanes = count;

	out = cm.planes;

	for ( i = 0; i < count; i++, in++, out++ )
	{
		bits = 0;
		for ( j = 0; j < 3; j++ )
		{
			out->normal[j] = LittleFloat( in->normal[j] );
			if ( out->normal[j] < 0 )
				bits |= 1<<j;
		}

		out->dist = LittleFloat( in->dist );
		out->type = PlaneTypeForNormal( out->normal );
		out->signbits = bits;
	}
}


/*
=================
CMod_LoadLeafBrushes
=================
*/
static void CMod_LoadLeafBrushes( const lump_t *l )
{
	int i;
	int *out;
	int *in;
	int count;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);

	cm.leafbrushes = Hunk_Alloc( (count + BOX_BRUSHES) * sizeof( *cm.leafbrushes ), h_current );
	cm.numLeafBrushes = count;

	out = cm.leafbrushes;

	for ( i = 0; i < count; i++, in++, out++ ) {
		unsigned j = LittleLong( *in );
		if ( j >= cm.numBrushes )
			Com_Error( ERR_DROP, "%s: bad brush", __func__ );
		*out = j;
	}
}


/*
=================
CMod_LoadLeafSurfaces
=================
*/
static void CMod_LoadLeafSurfaces( const lump_t *l )
{
	int i;
	int *out;
	int *in;
	int count;

	in = (void *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) )
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	count = l->filelen / sizeof(*in);

	cm.leafsurfaces = Hunk_Alloc( count * sizeof( *cm.leafsurfaces ), h_current );
	cm.numLeafSurfaces = count;

	out = cm.leafsurfaces;

	for ( i = 0; i < count; i++, in++, out++ ) {
		unsigned j = LittleLong( *in );
		if ( j >= cm.numSurfaces ) {
			if ( j == 0xFFFFFFFF )
				j = 0; // fix for ut43_azurea_b1 map
			else
				Com_Error(ERR_DROP, "%s: bad surface", __func__);
		}
		*out = j;
	}
}


/*
=================
CMod_LoadBrushSides
=================
*/
static void CMod_LoadBrushSides( const lump_t *l )
{
	int				i;
	cbrushside_t	*out;
	dbrushside_t	*in;
	int				count;
	unsigned		num;

	in = (dbrushside_t *)(cmod_base + l->fileofs);
	if ( l->filelen % sizeof(*in) ) {
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );
	}
	count = l->filelen / sizeof(*in);

	cm.brushsides = Hunk_Alloc( ( BOX_SIDES + count ) * sizeof( *cm.brushsides ), h_current );
	cm.numBrushSides = count;

	out = cm.brushsides;

	for ( i= 0; i < count; i++, in++, out++ ) {
		num = LittleLong( in->planeNum );
		if ( num >= cm.numPlanes ) {
			Com_Error( ERR_DROP, "%s: bad planeNum", __func__ );
		}
		out->plane = &cm.planes[num];
		out->shaderNum = LittleLong( in->shaderNum );
		if ( out->shaderNum < 0 || out->shaderNum >= cm.numShaders ) {
			Com_Error( ERR_DROP, "%s: bad shaderNum: %i", __func__, out->shaderNum );
		}
		out->surfaceFlags = cm.shaders[out->shaderNum].surfaceFlags;
	}
}


/*
=================
CMod_LoadEntityString
=================
*/
static void CMod_LoadEntityString( const lump_t *l ) {
	cm.entityString = Hunk_Alloc( l->filelen + 1, h_current );
	cm.numEntityChars = l->filelen;
	Com_Memcpy( cm.entityString, cmod_base + l->fileofs, l->filelen );
	cm.entityString[l->filelen] = 0;
}


/*
=================
CMod_LoadVisibility
=================
*/
static void CMod_LoadVisibility( const lump_t *l ) {
	unsigned numClusters, clusterBytes, len;
	byte	*buf;

	len = PAD( cm.numClusters, 64 ) >> 3;
	cm.novis = Hunk_Alloc( len, h_current );
	Com_Memset( cm.novis, 0xff, len );

	len = l->filelen;
	if ( !len ) {
		return;
	}

	if ( len < VIS_HEADER ) {
		Com_Error( ERR_DROP, "%s: lump too short", __func__ );
	}

	buf = cmod_base + l->fileofs;
	numClusters = LittleLong( ((int *)buf)[0] );
	clusterBytes = LittleLong( ((int *)buf)[1] );

	buf += VIS_HEADER;
	len -= VIS_HEADER;

	if ( (uint64_t)numClusters * clusterBytes > len ) {
		Com_Error( ERR_DROP, "%s: lump too short", __func__ );
	}
	if ( numClusters < cm.numClusters ) {
		Com_Error( ERR_DROP, "%s: bad numClusters", __func__ );
	}
	if ( clusterBytes < (numClusters + 7) >> 3 ) {
		Com_Error( ERR_DROP, "%s: bad clusterBytes", __func__ );
	}

	cm.visibility = Hunk_Alloc( len, h_current );
	cm.numClusters = numClusters;
	cm.clusterBytes = clusterBytes;
	Com_Memcpy( cm.visibility, buf, len );
}

//==================================================================

/*
=================
CMod_LoadPatches
=================
*/
#define	MAX_PATCH_VERTS		1024
static void CMod_LoadPatches( const lump_t *surfs, const lump_t *verts ) {
	drawVert_t	*dv, *dv_p;
	dsurface_t	*in;
	int			count;
	int			i, j;
	unsigned	firstVert, numVerts, totalVerts;
	cPatch_t	*patch;
	vec3_t		points[MAX_PATCH_VERTS];
	unsigned	width, height;
	unsigned	shaderNum;

	in = (void *)(cmod_base + surfs->fileofs);
	if (surfs->filelen % sizeof(*in))
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );

	cm.numSurfaces = count = surfs->filelen / sizeof(*in);
	cm.surfaces = Hunk_Alloc( cm.numSurfaces * sizeof( cm.surfaces[0] ), h_current );

	dv = (void *)(cmod_base + verts->fileofs);
	if (verts->filelen % sizeof(*dv))
		Com_Error( ERR_DROP, "%s: funny lump size", __func__ );
	totalVerts = verts->filelen / sizeof(*dv);

	// scan through all the surfaces, but only load patches,
	// not planar faces
	for ( i = 0 ; i < count ; i++, in++ ) {
		if ( LittleLong( in->surfaceType ) != MST_PATCH ) {
			continue;		// ignore other surfaces
		}
		// FIXME: check for non-colliding patches

		cm.surfaces[ i ] = patch = Hunk_Alloc( sizeof( *patch ), h_current );

		// load the full drawverts onto the stack
		width = LittleLong( in->patchWidth );
		height = LittleLong( in->patchHeight );
		if ( (uint64_t)width * height > MAX_PATCH_VERTS ) {
			Com_Error( ERR_DROP, "%s: MAX_PATCH_VERTS", __func__ );
		}

		firstVert = LittleLong( in->firstVert );
		numVerts = width * height;
		if ( (uint64_t)firstVert + numVerts > totalVerts ) {
			Com_Error( ERR_DROP, "%s: bad firstVert", __func__ );
		}

		dv_p = dv + firstVert;
		for ( j = 0 ; j < numVerts ; j++, dv_p++ ) {
			points[j][0] = LittleFloat( dv_p->xyz[0] );
			points[j][1] = LittleFloat( dv_p->xyz[1] );
			points[j][2] = LittleFloat( dv_p->xyz[2] );
		}

		shaderNum = LittleLong( in->shaderNum );
		if ( shaderNum >= cm.numShaders ) {
			Com_Error( ERR_DROP, "%s: bad shaderNum", __func__ );
		}
		patch->contents = cm.shaders[shaderNum].contentFlags;
		patch->surfaceFlags = cm.shaders[shaderNum].surfaceFlags;
		patch->shaderNum = shaderNum;

		// create the internal facet structure
		patch->pc = CM_GeneratePatchCollide( width, height, points );
	}
}

//==================================================================


#if 0
static uint32_t CM_LumpChecksum( const lump_t *lump ) {
	return LittleLong( Com_BlockChecksum( cmod_base + lump->fileofs, lump->filelen ) );
}


static uint32_t CM_Checksum( const dheader_t *header ) {
	uint32_t checksums[11];

	checksums[0] = CM_LumpChecksum( &header->lumps[LUMP_SHADERS] );
	checksums[1] = CM_LumpChecksum( &header->lumps[LUMP_LEAFS] );
	checksums[2] = CM_LumpChecksum( &header->lumps[LUMP_LEAFBRUSHES] );
	checksums[3] = CM_LumpChecksum( &header->lumps[LUMP_LEAFSURFACES] );
	checksums[4] = CM_LumpChecksum( &header->lumps[LUMP_PLANES] );
	checksums[5] = CM_LumpChecksum( &header->lumps[LUMP_BRUSHSIDES] );
	checksums[6] = CM_LumpChecksum( &header->lumps[LUMP_BRUSHES] );
	checksums[7] = CM_LumpChecksum( &header->lumps[LUMP_MODELS] );
	checksums[8] = CM_LumpChecksum( &header->lumps[LUMP_NODES] );
	checksums[9] = CM_LumpChecksum( &header->lumps[LUMP_SURFACES] );
	checksums[10] = CM_LumpChecksum( &header->lumps[LUMP_DRAWVERTS] );

	return LittleLong( Com_BlockChecksum( checksums, ARRAY_LEN( checksums ) * 4 ) );
}
#endif

static void CM_ValidateTree_r( byte *visited, int node ) {
	while ( node >= 0 ) {
		if ( visited[node] )
			Com_Error( ERR_DROP, "%s: cycle encountered", __func__ );
		visited[node] = 1;
		CM_ValidateTree_r( visited, cm.nodes[node].children[0] );
		node = cm.nodes[node].children[1];
	}
}

static void CM_ValidateTree( void ) {
	byte *visited = Hunk_AllocateTempMemory( cm.numNodes );
	memset( visited, 0, cm.numNodes );
	CM_ValidateTree_r( visited, 0 );
	Hunk_FreeTempMemory( visited );
}


/*
==================
CM_LoadMap

Loads in the map and all submodels
==================
*/
void *CM_LoadMap( const char *name, qboolean clientload, int *checksum ) {
	void			*buf;
	int				i;
	dheader_t		header;
	int				length;

	if ( !name || !name[0] ) {
		Com_Error( ERR_DROP, "%s: NULL name", __func__ );
	}

#ifndef BSPC
	cm_noAreas = Cvar_Get( "cm_noAreas", "0", CVAR_CHEAT );
	Cvar_SetDescription( cm_noAreas, "Do not use areaportals, all areas are connected." );
	cm_noCurves = Cvar_Get( "cm_noCurves", "0", CVAR_CHEAT );
	Cvar_SetDescription( cm_noCurves, "Do not collide against curves." );
	cm_playerCurveClip = Cvar_Get( "cm_playerCurveClip", "1", CVAR_ARCHIVE_ND | CVAR_CHEAT );
	Cvar_SetDescription( cm_playerCurveClip, "Collide player against curves." );
#endif

	Com_DPrintf( "%s( '%s', %i )\n", __func__, name, clientload );

	if ( !strcmp( cm.name, name ) && clientload ) {
		*checksum = cm.checksum;
		return NULL;
	}

	// free old stuff
	CM_ClearMap();

#if 0
	if ( !name[0] ) {
		cm.numLeafs = 1;
		cm.numClusters = 1;
		cm.numAreas = 1;
		cm.cmodels = Hunk_Alloc( sizeof( *cm.cmodels ), h_current );
		*checksum = 0;
		return;
	}
#endif

	//
	// load the file
	//
#ifndef BSPC
	length = FS_ReadFile( name, &buf );
#else
	length = LoadQuakeFile( (quakefile_t *) name, &buf );
#endif

	if ( !buf ) {
		Com_Error( ERR_DROP, "%s: couldn't load %s", __func__, name );
	}
	if ( length < sizeof( dheader_t ) ) {
		Com_Error( ERR_DROP, "%s: %s has truncated header", __func__, name );
	}

	*checksum = cm.checksum = LittleLong( Com_BlockChecksum( buf, length ) );

	header = *(dheader_t *)buf;
	for ( i = 0; i < sizeof( dheader_t ) / sizeof( int32_t ); i++ ) {
		( (int32_t *)&header )[i] = LittleLong( ( (int32_t *)&header )[i] );
	}

	if ( header.version != BSP_VERSION ) {
		Com_Error( ERR_DROP, "%s: %s has wrong version number (%i should be %i)", __func__, name, header.version, BSP_VERSION );
	}

	for ( i = 0; i < HEADER_LUMPS; i++ ) {
		uint32_t ofs = header.lumps[i].fileofs;
		uint32_t len = header.lumps[i].filelen;
		if ( (uint64_t)ofs + len > length ) {
			Com_Error( ERR_DROP, "%s: %s has wrong lump[%i] size/offset", __func__, name, i );
		}
	}

	cmod_base = (byte *)buf;

	// pre-calculate some stuff
	cm.numBrushes = header.lumps[LUMP_BRUSHES].filelen / sizeof(dbrush_t);
	cm.numSurfaces = header.lumps[LUMP_SURFACES].filelen / sizeof(dsurface_t);

	// load into heap
	CMod_LoadShaders( &header.lumps[LUMP_SHADERS] );
	CMod_LoadLeafBrushes (&header.lumps[LUMP_LEAFBRUSHES]);
	CMod_LoadLeafSurfaces (&header.lumps[LUMP_LEAFSURFACES]);
	CMod_LoadPlanes (&header.lumps[LUMP_PLANES]);
	CMod_LoadBrushSides (&header.lumps[LUMP_BRUSHSIDES]);
	CMod_LoadBrushes (&header.lumps[LUMP_BRUSHES]);
	CM_BuildBrushHulls();
	CMod_LoadSubmodels (&header.lumps[LUMP_MODELS]);
	CMod_LoadLeafs (&header.lumps[LUMP_LEAFS]);
	CMod_LoadNodes (&header.lumps[LUMP_NODES]);
	CMod_LoadEntityString (&header.lumps[LUMP_ENTITIES]);
	CMod_LoadVisibility( &header.lumps[LUMP_VISIBILITY] );
	CMod_LoadPatches( &header.lumps[LUMP_SURFACES], &header.lumps[LUMP_DRAWVERTS] );

	// we are NOT freeing the file, because it is cached for the ref
	// FS_FreeFile( buf );

	// check for cycles so we don't overflow stack
	CM_ValidateTree();

	CM_InitBoxHull();

	CM_FloodAreaConnections();

	// allow this to be cached if it is loaded by the server
	if ( !clientload ) {
		Q_strncpyz( cm.name, name, sizeof( cm.name ) );
	}

	return buf;
}


/*
==================
CM_ClearMap
==================
*/
void CM_ClearMap( void ) {
	Com_Memset( &cm, 0, sizeof( cm ) );
	CM_ClearLevelPatches();
}


/*
==================
CM_Checksum

The loaded map's file checksum (CM_LoadMap's), 0 with none: tells another
build of a map under the same name apart (the sound's levels, #159, and the
pathing bakes, #237). Not cm.name: a client of another server, or playing a
demo, loads the map with clientload set, which leaves the name empty; cm is
cleared with no map, so its checksum is 0 then.
==================
*/
int CM_Checksum( void ) {
	return (int)cm.checksum;
}


/*
==================
CM_ClipHandleToModel
==================
*/
cmodel_t *CM_ClipHandleToModel( clipHandle_t handle ) {
	if ( handle < 0 ) {
		Com_Error( ERR_DROP, "CM_ClipHandleToModel: bad handle %i", handle );
	}
	if ( handle < cm.numSubModels ) {
		return &cm.cmodels[handle];
	}
	if ( handle == BOX_MODEL_HANDLE ) {
		return &box_model;
	}
	if ( handle == CAPSULE_MODEL_HANDLE ) {
		return &capsule_model;
	}
	if ( handle < MAX_SUBMODELS ) {
		Com_Error( ERR_DROP, "CM_ClipHandleToModel: bad handle %i < %i < %i", 
			cm.numSubModels, handle, MAX_SUBMODELS );
	}
	Com_Error( ERR_DROP, "CM_ClipHandleToModel: bad handle %i", handle + MAX_SUBMODELS );

	return NULL;
}


/*
==================
CM_InlineModel
==================
*/
clipHandle_t CM_InlineModel( int index ) {
	if ( index < 0 || index >= cm.numSubModels ) {
		Com_Error (ERR_DROP, "CM_InlineModel: bad number");
	}
	return index;
}


int CM_NumClusters( void ) {
	return cm.numClusters;
}


int CM_NumInlineModels( void ) {
	return cm.numSubModels;
}


char *CM_EntityString( void ) {
	return cm.entityString;
}


int CM_LeafCluster( int leafnum ) {
	if ( leafnum < 0 || leafnum >= cm.numLeafs ) {
		Com_Error( ERR_DROP, "CM_LeafCluster: bad number" );
	}
	return cm.leafs[leafnum].cluster;
}


int CM_LeafArea( int leafnum ) {
	if ( leafnum < 0 || leafnum >= cm.numLeafs ) {
		Com_Error( ERR_DROP, "CM_LeafArea: bad number" );
	}
	return cm.leafs[leafnum].area;
}

//=======================================================================


/*
===================
CM_InitBoxHull

Set up the planes and nodes so that the six floats of a bounding box
can just be stored out and get a proper clipping hull structure.
===================
*/
static void CM_InitBoxHull( void )
{
	int			i;
	int			side;
	cplane_t	*p;
	cbrushside_t	*s;

	box_planes = &cm.planes[cm.numPlanes];

	box_brush = &cm.brushes[cm.numBrushes];
	box_brush->numsides = 6;
	box_brush->sides = cm.brushsides + cm.numBrushSides;
	box_brush->contents = CONTENTS_BODY;

	box_model.leaf.numLeafBrushes = 1;
//	box_model.leaf.firstLeafBrush = cm.numBrushes;
	box_model.leaf.firstLeafBrush = cm.numLeafBrushes;
	cm.leafbrushes[cm.numLeafBrushes] = cm.numBrushes;

	for ( i = 0; i < 6; i++ )
	{
		side = i & 1;

		// brush sides
		s = &cm.brushsides[cm.numBrushSides + i];
		s->plane = cm.planes + ( cm.numPlanes + i * 2 + side );
		s->surfaceFlags = 0;

		// planes
		p = &box_planes[i * 2];
		p->type = i >> 1;
		p->signbits = 0;
		VectorClear( p->normal );
		p->normal[i >> 1] = 1;

		p = &box_planes[i * 2 + 1];
		p->type = 3 + ( i >> 1 );
		p->signbits = 0;
		VectorClear( p->normal );
		p->normal[i >> 1] = -1;

		SetPlaneSignbits( p );
	}
}


/*
===================
CM_TempBoxModel

To keep everything totally uniform, bounding boxes are turned into small
BSP trees instead of being compared directly.
Capsules are handled differently though: CM_Trace and CM_PointContents
take them from their bounds alone. A temporary capsule lasts until the next
temporary capsule; a temporary box until the next temporary box, which a
box traced against a capsule also makes.
===================
*/
clipHandle_t CM_TempBoxModel( const vec3_t mins, const vec3_t maxs, int capsule ) {

	if ( capsule ) {
		VectorCopy( mins, capsule_model.mins );
		VectorCopy( maxs, capsule_model.maxs );
		return CAPSULE_MODEL_HANDLE;
	}

	VectorCopy( mins, box_model.mins );
	VectorCopy( maxs, box_model.maxs );

	box_planes[0].dist = maxs[0];
	box_planes[1].dist = -maxs[0];
	box_planes[2].dist = mins[0];
	box_planes[3].dist = -mins[0];
	box_planes[4].dist = maxs[1];
	box_planes[5].dist = -maxs[1];
	box_planes[6].dist = mins[1];
	box_planes[7].dist = -mins[1];
	box_planes[8].dist = maxs[2];
	box_planes[9].dist = -maxs[2];
	box_planes[10].dist = mins[2];
	box_planes[11].dist = -mins[2];

	VectorCopy( mins, box_brush->bounds[0] );
	VectorCopy( maxs, box_brush->bounds[1] );

	return BOX_MODEL_HANDLE;
}


/*
===================
CM_ModelBounds
===================
*/
void CM_ModelBounds( clipHandle_t model, vec3_t mins, vec3_t maxs ) {
	cmodel_t *cmod;

	cmod = CM_ClipHandleToModel( model );
	VectorCopy( cmod->mins, mins );
	VectorCopy( cmod->maxs, maxs );
}


/*
===================
CM_ModelBrushes

The brushes of an inline model whose contents match contentsMask, for
building physics collision. Model 0, the world, is every brush that no
submodel uses. Returns how many brushes there are; at most maxBrushes are
written to brushes (which may be NULL to count).
===================
*/
int CM_NumBrushes( void ) {
	return cm.numBrushes;
}

int CM_ModelBrushes( clipHandle_t model, int contentsMask, int *brushes, int maxBrushes ) {
	int i, j, count = 0;
	byte *owned;

	if ( model < 0 || model >= cm.numSubModels || !cm.brushes ) {
		return 0;
	}

	if ( model > 0 ) {
		const cLeaf_t *leaf = &cm.cmodels[model].leaf;
		for ( i = 0; i < leaf->numLeafBrushes; i++ ) {
			int b = cm.leafbrushes[ leaf->firstLeafBrush + i ];
			if ( cm.brushes[b].contents & contentsMask ) {
				if ( brushes && count < maxBrushes ) {
					brushes[count] = b;
				}
				count++;
			}
		}
		return count;
	}

	// the world: every brush not owned by a submodel
	owned = Z_Malloc( cm.numBrushes );
	for ( i = 1; i < cm.numSubModels; i++ ) {
		const cLeaf_t *leaf = &cm.cmodels[i].leaf;
		for ( j = 0; j < leaf->numLeafBrushes; j++ ) {
			owned[ cm.leafbrushes[ leaf->firstLeafBrush + j ] ] = 1;
		}
	}
	for ( i = 0; i < cm.numBrushes; i++ ) {
		if ( !owned[i] && ( cm.brushes[i].contents & contentsMask ) ) {
			if ( brushes && count < maxBrushes ) {
				brushes[count] = i;
			}
			count++;
		}
	}
	Z_Free( owned );
	return count;
}


/*
===================
CM_BrushVertices

The corners of a convex brush: every point where three of its planes meet
and that lies inside all of them. Computed in double precision with no
fused multiply-add (the build disables contraction), so every machine gets
the same vertices. Returns the number written; 0 for a degenerate brush,
and -1 if the brush has more than maxVerts corners.
===================
*/
#define BRUSH_VERT_EPSILON	0.01

int CM_BrushVertices( int brushNum, vec3_t *verts, int maxVerts ) {
	const cbrush_t *brush;
	int i, j, k, s, v, count = 0;

	if ( brushNum < 0 || brushNum >= cm.numBrushes ) {
		return 0;
	}
	brush = &cm.brushes[brushNum];

	for ( i = 0; i < brush->numsides; i++ ) {
		const cplane_t *p1 = brush->sides[i].plane;
		for ( j = i + 1; j < brush->numsides; j++ ) {
			const cplane_t *p2 = brush->sides[j].plane;
			for ( k = j + 1; k < brush->numsides; k++ ) {
				const cplane_t *p3 = brush->sides[k].plane;
				double n1[3], n2[3], n3[3], c23[3], c31[3], c12[3], det, x[3];
				qboolean inside = qtrue, dup = qfalse;

				for ( v = 0; v < 3; v++ ) {
					n1[v] = p1->normal[v];
					n2[v] = p2->normal[v];
					n3[v] = p3->normal[v];
				}
				c23[0] = n2[1] * n3[2] - n2[2] * n3[1];
				c23[1] = n2[2] * n3[0] - n2[0] * n3[2];
				c23[2] = n2[0] * n3[1] - n2[1] * n3[0];
				det = n1[0] * c23[0] + n1[1] * c23[1] + n1[2] * c23[2];
				if ( det > -1e-6 && det < 1e-6 ) {
					continue;	// two of the planes are parallel
				}
				c31[0] = n3[1] * n1[2] - n3[2] * n1[1];
				c31[1] = n3[2] * n1[0] - n3[0] * n1[2];
				c31[2] = n3[0] * n1[1] - n3[1] * n1[0];
				c12[0] = n1[1] * n2[2] - n1[2] * n2[1];
				c12[1] = n1[2] * n2[0] - n1[0] * n2[2];
				c12[2] = n1[0] * n2[1] - n1[1] * n2[0];
				for ( v = 0; v < 3; v++ ) {
					x[v] = ( (double)p1->dist * c23[v] + (double)p2->dist * c31[v] + (double)p3->dist * c12[v] ) / det;
				}

				for ( s = 0; s < brush->numsides && inside; s++ ) {
					const cplane_t *p = brush->sides[s].plane;
					double d = x[0] * p->normal[0] + x[1] * p->normal[1] + x[2] * p->normal[2] - p->dist;
					if ( d > BRUSH_VERT_EPSILON ) {
						inside = qfalse;
					}
				}
				if ( !inside ) {
					continue;
				}

				for ( v = 0; v < count && v < maxVerts; v++ ) {
					double dx = verts[v][0] - x[0], dy = verts[v][1] - x[1], dz = verts[v][2] - x[2];
					if ( dx * dx + dy * dy + dz * dz < BRUSH_VERT_EPSILON * BRUSH_VERT_EPSILON ) {
						dup = qtrue;
						break;
					}
				}
				if ( dup ) {
					continue;
				}
				if ( count >= maxVerts ) {
					return -1;	// a smaller hull would be wrong: refuse
				}
				verts[count][0] = (float)x[0];
				verts[count][1] = (float)x[1];
				verts[count][2] = (float)x[2];
				count++;
			}
		}
	}
	return count;
}


/*
===================
CM_ModelPatches

The curved surfaces (patches) of an inline model whose contents match
contentsMask, written to patches (which may be NULL, to count) as surface
numbers. The world (model 0) gets the patches its leaves reference and no
submodel owns, which are the ones traces against it find (cm_noCurves
aside). Returns how many there are.
===================
*/
int CM_ModelPatches( clipHandle_t model, int contentsMask, int *patches, int maxPatches ) {
	int i, j, count = 0;
	byte *inWorld;

	if ( model < 0 || model >= cm.numSubModels || !cm.surfaces ) {
		return 0;
	}

	if ( model > 0 ) {
		const cLeaf_t *leaf = &cm.cmodels[model].leaf;
		for ( i = 0; i < leaf->numLeafSurfaces; i++ ) {
			const int n = cm.leafsurfaces[ leaf->firstLeafSurface + i ];
			if ( cm.surfaces[n] && ( cm.surfaces[n]->contents & contentsMask ) ) {
				if ( patches && count < maxPatches ) {
					patches[count] = n;
				}
				count++;
			}
		}
		return count;
	}

	// the world: every patch a leaf references (traces find no other),
	// less the submodels' own. q3map writes each submodel's leaves into the
	// leafs lump too, out of reach of the world's tree, so a patch listed
	// there belongs to the submodel (a door or platform) and not the world.
	inWorld = Z_Malloc( cm.numSurfaces ? cm.numSurfaces : 1 );
	for ( i = 0; i < cm.numLeafs; i++ ) {
		const cLeaf_t *leaf = &cm.leafs[i];
		for ( j = 0; j < leaf->numLeafSurfaces; j++ ) {
			inWorld[ cm.leafsurfaces[ leaf->firstLeafSurface + j ] ] = 1;
		}
	}
	for ( i = 1; i < cm.numSubModels; i++ ) {
		const cLeaf_t *leaf = &cm.cmodels[i].leaf;
		for ( j = 0; j < leaf->numLeafSurfaces; j++ ) {
			inWorld[ cm.leafsurfaces[ leaf->firstLeafSurface + j ] ] = 0;
		}
	}
	for ( i = 0; i < cm.numSurfaces; i++ ) {
		if ( inWorld[i] && cm.surfaces[i] && ( cm.surfaces[i]->contents & contentsMask ) ) {
			if ( patches && count < maxPatches ) {
				patches[count] = i;
			}
			count++;
		}
	}
	Z_Free( inWorld );
	return count;
}


static const struct patchCollide_s *CM_PatchCollide( int patch ) {
	if ( patch < 0 || patch >= cm.numSurfaces || !cm.surfaces || !cm.surfaces[patch] ) {
		return NULL;
	}
	return cm.surfaces[patch]->pc;
}


/*
===================
CM_PatchFacets

How many flat facets the collision map made a patch of (0 if it isn't one).
===================
*/
int CM_PatchFacets( int patch ) {
	return CM_PatchCollideFacets( CM_PatchCollide( patch ) );
}


/*
===================
CM_PatchFacetVertices

The corners of one facet of a patch as a slab thickness units deep behind
its face (CM_PatchFacetSlab). -1 if there are more than maxVerts corners,
0 for no such facet or a degenerate one.
===================
*/
int CM_PatchFacetVertices( int patch, int facet, float thickness, vec3_t *verts, int maxVerts ) {
	return CM_PatchFacetSlab( CM_PatchCollide( patch ), facet, thickness, verts, maxVerts );
}


/*
==================
CM_PatchFacetPolygon

The polygon a capsule meets on one facet of a patch (#247), its corners in
order round the facet's normal: 0 if it has none (capsules meet that facet
with id's square planes), -1 if there are more than maxVerts.
==================
*/
int CM_PatchFacetPolygon( int patch, int facet, vec3_t *verts, int maxVerts ) {
	return CM_PatchCollideFacetPolygon( CM_PatchCollide( patch ), facet, verts, maxVerts );
}


static qboolean CM_ShaderSurface( int shaderNum, char *shader, int shaderSize, int *surfaceFlags, int *contents ) {
	const dshader_t *sh;
	if ( shaderNum < 0 || shaderNum >= cm.numShaders ) {
		return qfalse;
	}
	sh = &cm.shaders[shaderNum];
	if ( shader && shaderSize > 0 ) {
		Q_strncpyz( shader, sh->shader, shaderSize );
	}
	if ( surfaceFlags ) {
		*surfaceFlags = sh->surfaceFlags;
	}
	if ( contents ) {
		*contents = sh->contentFlags;
	}
	return qtrue;
}


/*
===================
CM_BrushSurface

The shader that gave a brush its contents (BSP keeps one per brush), with
that shader's surface flags and contents: what a physics material is chosen
by. qfalse for no such brush.
===================
*/
qboolean CM_BrushSurface( int brushNum, char *shader, int shaderSize, int *surfaceFlags, int *contents ) {
	if ( brushNum < 0 || brushNum >= cm.numBrushes ) {
		return qfalse;
	}
	return CM_ShaderSurface( cm.brushes[brushNum].shaderNum, shader, shaderSize, surfaceFlags, contents );
}


/*
===================
CM_PatchSurface

A patch's shader, surface flags and contents. qfalse if it isn't a patch.
===================
*/
qboolean CM_PatchSurface( int patch, char *shader, int shaderSize, int *surfaceFlags, int *contents ) {
	if ( patch < 0 || patch >= cm.numSurfaces || !cm.surfaces || !cm.surfaces[patch] ) {
		return qfalse;
	}
	return CM_ShaderSurface( cm.surfaces[patch]->shaderNum, shader, shaderSize, surfaceFlags, contents );
}
