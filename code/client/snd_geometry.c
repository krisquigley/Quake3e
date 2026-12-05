/*
===========================================================================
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
/*
 * snd_geometry.c -- level geometry for sound reflections
 *
 * Reads the world's visible surfaces from a BSP file as triangles with an
 * acoustic material each. Uses the draw surfaces rather than the collision
 * brushes: the compiler has already removed hidden faces, and curves are
 * included. Only the world model is used (no doors or platforms); sky,
 * nodraw and non-solid surfaces (water, fog, decals) are skipped. Each
 * shader's material is the level's own for it, if the level has one
 * (snd_sp_surfaces.c, #257), else guessed from its flags and name.
 *
 * For the image sources (#16) it also merges the triangles into planar faces
 * and reads the BSP's tree, leaves and visibility, so a face can be tested
 * against the potentially visible set of a point without the collision code.
 * The materials' acoustic values live here, for the rooms, the tracer and
 * the image sources alike.
 */

#include "snd_local.h"
#include "snd_sp_surfaces.h"

#define SPG_PATCH_STEPS		4		// subdivisions per bezier span
// faces: a triangle joins a face it meets when its normal is within 1 degree
// of the face's first triangle's and its corners within half a unit of that
// triangle's plane
#define SPG_FACE_COS		0.99984770f	// cos( 1 degree )
#define SPG_FACE_DIST		0.5f
#define SPG_WELD			8.0f		// vertices are matched on a grid of 1/8 unit

float SP_MaterialReflection( int material, int band ) {
	const spAcoustics_t *m = &spg_acoustics[material];
	return sqrtf( ( 1.0f - m->absorption[band] ) * ( 1.0f - m->scattering ) );
}

typedef struct {
	vec3_t	*verts;
	int		numVerts, maxVerts;
	int		(*tris)[3];
	int		*materials;
	int		*surfaces;
	byte	*patch;
	int		numTris, maxTris;
	int		surface;		// the draw surface being read
	byte	inPatch;
} spgBuild_t;


static void SPG_Grow( spgBuild_t *b, int verts, int tris ) {
	if ( b->numVerts + verts > b->maxVerts ) {
		b->maxVerts = ( b->numVerts + verts ) * 2;
		b->verts = realloc( b->verts, b->maxVerts * sizeof( *b->verts ) );
	}
	if ( b->numTris + tris > b->maxTris ) {
		b->maxTris = ( b->numTris + tris ) * 2;
		b->tris = realloc( b->tris, b->maxTris * sizeof( *b->tris ) );
		b->materials = realloc( b->materials, b->maxTris * sizeof( *b->materials ) );
		b->surfaces = realloc( b->surfaces, b->maxTris * sizeof( *b->surfaces ) );
		b->patch = realloc( b->patch, b->maxTris * sizeof( *b->patch ) );
	}
}


/*
Adds a triangle wound so that (b - a) x (c - a) points along normal.
*/
static void SPG_AddTri( spgBuild_t *b, int i0, int i1, int i2, const vec3_t normal, int material ) {
	vec3_t e1, e2, n;
	VectorSubtract( b->verts[i1], b->verts[i0], e1 );
	VectorSubtract( b->verts[i2], b->verts[i0], e2 );
	CrossProduct( e1, e2, n );
	if ( VectorLengthSquared( n ) < 1e-6f )
		return;		// degenerate
	b->tris[b->numTris][0] = i0;
	if ( DotProduct( n, normal ) >= 0.0f ) {
		b->tris[b->numTris][1] = i1;
		b->tris[b->numTris][2] = i2;
	} else {
		b->tris[b->numTris][1] = i2;
		b->tris[b->numTris][2] = i1;
	}
	b->materials[b->numTris] = material;
	b->surfaces[b->numTris] = b->surface;
	b->patch[b->numTris] = b->inPatch;
	b->numTris++;
}


// the name, absorption, scattering and transmission of each material
// (spMaterial_t); Steam Audio's presets, kept when it was removed (#340)
const spAcoustics_t spg_acoustics[SP_NUM_MATERIALS] = {
	{ "stone",	{ 0.05f, 0.07f, 0.08f }, 0.05f, { 0.015f, 0.002f, 0.001f } },	// concrete
	{ "metal",	{ 0.20f, 0.07f, 0.06f }, 0.05f, { 0.200f, 0.025f, 0.010f } },
	{ "wood",	{ 0.11f, 0.07f, 0.06f }, 0.05f, { 0.070f, 0.014f, 0.005f } },
	{ "glass",	{ 0.06f, 0.03f, 0.02f }, 0.05f, { 0.060f, 0.044f, 0.011f } },
	{ "tile",	{ 0.01f, 0.02f, 0.02f }, 0.05f, { 0.060f, 0.044f, 0.011f } },	// ceramic
	{ "soft",	{ 0.60f, 0.70f, 0.80f }, 0.05f, { 0.031f, 0.012f, 0.008f } },	// gravel
	{ "fabric",	{ 0.24f, 0.69f, 0.73f }, 0.05f, { 0.020f, 0.005f, 0.003f } },	// carpet
};


/*
Picks an acoustic material from the shader name and surface flags. Quake
III has no acoustic data, so this is a guess from naming conventions.
*/
spMaterial_t SPG_Material( const char *shader, int surfaceFlags ) {
	char name[MAX_QPATH];
	Q_strncpyz( name, shader, sizeof( name ) );
	Q_strlwr( name );

	if ( surfaceFlags & SURF_METALSTEPS )
		return SP_MAT_METAL;
	if ( strstr( name, "glass" ) || strstr( name, "window" ) )
		return SP_MAT_GLASS;
	if ( strstr( name, "wood" ) || strstr( name, "plank" ) || strstr( name, "crate" ) )
		return SP_MAT_WOOD;
	if ( strstr( name, "metal" ) || strstr( name, "steel" ) || strstr( name, "iron" ) || strstr( name, "grate" )
		|| strstr( name, "pipe" ) || strstr( name, "tech" ) || strstr( name, "girder" ) || strstr( name, "rust" ) )
		return SP_MAT_METAL;
	if ( strstr( name, "grass" ) || strstr( name, "dirt" ) || strstr( name, "sand" ) || strstr( name, "gravel" )
		|| strstr( name, "organics" ) || strstr( name, "skin" ) || strstr( name, "flesh" ) )
		return SP_MAT_SOFT;
	if ( strstr( name, "carpet" ) || strstr( name, "cloth" ) || strstr( name, "curtain" ) || strstr( name, "banner" ) )
		return SP_MAT_FABRIC;
	if ( strstr( name, "marble" ) || strstr( name, "tile" ) )
		return SP_MAT_TILE;
	return SP_MAT_STONE;
}


static void SPG_BezierPoint( const drawVert_t *ctrl[9], float s, float t, vec3_t xyz, vec3_t normal ) {
	const float bs[3] = { ( 1 - s ) * ( 1 - s ), 2 * s * ( 1 - s ), s * s };
	const float bt[3] = { ( 1 - t ) * ( 1 - t ), 2 * t * ( 1 - t ), t * t };
	int i, j, k;
	VectorClear( xyz );
	VectorClear( normal );
	for ( j = 0; j < 3; j++ ) {
		for ( i = 0; i < 3; i++ ) {
			const float w = bs[i] * bt[j];
			for ( k = 0; k < 3; k++ ) {
				xyz[k] += w * LittleFloat( ctrl[j * 3 + i]->xyz[k] );
				normal[k] += w * LittleFloat( ctrl[j * 3 + i]->normal[k] );
			}
		}
	}
}


/*
Tessellates a curved surface: a grid of biquadratic bezier spans.
*/
static void SPG_AddPatch( spgBuild_t *b, const drawVert_t *dv, int width, int height, int material ) {
	const int n = SPG_PATCH_STEPS;
	int px, py, i, j;

	if ( width < 3 || height < 3 || !( width & 1 ) || !( height & 1 ) )
		return;

	for ( py = 0; py + 2 < height; py += 2 ) {
		for ( px = 0; px + 2 < width; px += 2 ) {
			const drawVert_t *ctrl[9];
			vec3_t normals[( SPG_PATCH_STEPS + 1 ) * ( SPG_PATCH_STEPS + 1 )];
			int base;

			for ( j = 0; j < 3; j++ )
				for ( i = 0; i < 3; i++ )
					ctrl[j * 3 + i] = &dv[( py + j ) * width + px + i];

			SPG_Grow( b, ( n + 1 ) * ( n + 1 ), n * n * 2 );
			base = b->numVerts;
			for ( j = 0; j <= n; j++ ) {
				for ( i = 0; i <= n; i++ ) {
					SPG_BezierPoint( ctrl, (float)i / n, (float)j / n, b->verts[b->numVerts], normals[j * ( n + 1 ) + i] );
					b->numVerts++;
				}
			}
			for ( j = 0; j < n; j++ ) {
				for ( i = 0; i < n; i++ ) {
					const int v00 = base + j * ( n + 1 ) + i, v10 = v00 + 1;
					const int v01 = v00 + n + 1, v11 = v01 + 1;
					vec3_t nrm;
					VectorAdd( normals[v00 - base], normals[v11 - base], nrm );
					SPG_AddTri( b, v00, v10, v11, nrm, material );
					SPG_AddTri( b, v00, v11, v01, nrm, material );
				}
			}
		}
	}
}


// =======================================================================
// Faces (#16)
// =======================================================================

/*
An edge on its line of the weld grid. The line is its direction d (whole
numbers with no common factor, the first that isn't 0 above 0) and its
moment m = q x d, which every point q of the line shares; along it, the
edge runs from t0 to t1 (q . d). Edges match when they overlap on one line,
so a long edge meets the two short ones a T-junction split its other side
into. The split's vertex must lie on the line in the weld grid: it does on
an edge along an axis or of a small whole-number slope (as most brush
edges), not in general on a slanted one, whose grid points may be its ends
alone; such a T-junction stays split, as before.
*/
typedef struct {
	int64_t	d[3], m[3];
	int64_t	t0, t1;			// t0 < t1
	int		key;			// a triangle, or a face
	int		dir;			// 1: its triangle has it from t0 to t1; -1: the other way
	int		v0, v1;			// its vertices at t0 and t1
} spgEdge_t;

// a triangle a face may grow from
typedef struct {
	float	area;
	int		tri;
} spgSeed_t;

// a change in an outline's coverage along its line, at t
typedef struct {
	int64_t	t;
	int		delta;
	int		vert;
} spgEvent_t;

static int SPG_LineCompare( const spgEdge_t *a, const spgEdge_t *b ) {
	int i;
	for ( i = 0; i < 3; i++ )
		if ( a->d[i] != b->d[i] )
			return a->d[i] < b->d[i] ? -1 : 1;
	for ( i = 0; i < 3; i++ )
		if ( a->m[i] != b->m[i] )
			return a->m[i] < b->m[i] ? -1 : 1;
	return 0;
}

// by line, then along it
static int SPG_EdgeCompareLine( const void *x, const void *y ) {
	const spgEdge_t *a = x, *b = y;
	const int c = SPG_LineCompare( a, b );
	if ( c )
		return c;
	if ( a->t0 != b->t0 )
		return a->t0 < b->t0 ? -1 : 1;
	if ( a->t1 != b->t1 )
		return a->t1 < b->t1 ? -1 : 1;
	if ( a->key != b->key )
		return a->key < b->key ? -1 : 1;
	return a->v0 < b->v0 ? -1 : a->v0 > b->v0;
}

// by key, then line, then along it
static int SPG_EdgeCompareKey( const void *x, const void *y ) {
	const spgEdge_t *a = x, *b = y;
	if ( a->key != b->key )
		return a->key < b->key ? -1 : 1;
	return SPG_EdgeCompareLine( x, y );
}

static int SPG_EventCompare( const void *x, const void *y ) {
	const spgEvent_t *a = x, *b = y;
	if ( a->t != b->t )
		return a->t < b->t ? -1 : 1;
	if ( a->vert != b->vert )
		return a->vert < b->vert ? -1 : 1;
	return a->delta - b->delta;
}

// largest first; equal areas by index
static int SPG_SeedCompare( const void *x, const void *y ) {
	const spgSeed_t *a = x, *b = y;
	if ( a->area != b->area )
		return a->area > b->area ? -1 : 1;
	return a->tri - b->tri;
}

typedef struct {
	int		a, b;
} spgPair_t;

static int SPG_PairCompare( const void *x, const void *y ) {
	const spgPair_t *a = x, *b = y;
	if ( a->a != b->a )
		return a->a < b->a ? -1 : 1;
	return a->b < b->b ? -1 : a->b > b->b;
}

static int SPG_IntCompare( const void *x, const void *y ) {
	const int *a = x, *b = y;
	if ( a[0] != b[0] )
		return a[0] < b[0] ? -1 : 1;
	return a[1] < b[1] ? -1 : a[1] > b[1];
}

static int64_t SPG_Gcd( int64_t a, int64_t b ) {
	if ( a < 0 ) a = -a;
	if ( b < 0 ) b = -b;
	while ( b ) {
		const int64_t r = a % b;
		a = b;
		b = r;
	}
	return a;
}

// the edge from welded q0 to q1 on its line; qfalse if they are one point
static qboolean SPG_MakeEdge( spgEdge_t *e, const int *q0, const int *q1 ) {
	int64_t g;
	int i, sign = 0;
	for ( i = 0; i < 3; i++ )
		e->d[i] = (int64_t)q1[i] - q0[i];
	g = SPG_Gcd( SPG_Gcd( e->d[0], e->d[1] ), e->d[2] );
	if ( !g )
		return qfalse;
	for ( i = 0; i < 3 && !sign; i++ )
		sign = e->d[i] > 0 ? 1 : e->d[i] < 0 ? -1 : 0;
	for ( i = 0; i < 3; i++ )
		e->d[i] = e->d[i] / g * sign;
	e->m[0] = q0[1] * e->d[2] - q0[2] * e->d[1];
	e->m[1] = q0[2] * e->d[0] - q0[0] * e->d[2];
	e->m[2] = q0[0] * e->d[1] - q0[1] * e->d[0];
	e->t0 = q0[0] * e->d[0] + q0[1] * e->d[1] + q0[2] * e->d[2];
	e->t1 = q1[0] * e->d[0] + q1[1] * e->d[1] + q1[2] * e->d[2];
	e->dir = sign;
	return qtrue;
}

static void SPG_FreeFaces( spGeometry_t *geom ) {
	free( geom->faces );
	free( geom->faceTris );
	free( geom->faceEdges );
	free( geom->faceClusters );
	geom->faces = NULL;
	geom->faceTris = NULL;
	geom->faceEdges = NULL;
	geom->faceClusters = NULL;
	geom->numFaces = geom->numFaceEdges = geom->numFaceClusters = 0;
}


// whether triangle t lies on the plane (n, dist): its normal within
// SPG_FACE_COS of n, its corners within SPG_FACE_DIST of the plane
static qboolean SPG_OnPlane( const spGeometry_t *geom, int t, const vec3_t triNormal, const vec3_t n, float dist ) {
	int k;
	if ( DotProduct( triNormal, n ) < SPG_FACE_COS )
		return qfalse;
	for ( k = 0; k < 3; k++ )
		if ( fabsf( DotProduct( geom->verts[geom->tris[t][k]], n ) - dist ) > SPG_FACE_DIST )
			return qfalse;
	return qtrue;
}


/*
Appends the outline of one face along one line: edges[0 .. n - 1], all of
the face and on the line. Each edge covers its span once, in its
triangle's direction; where the covers don't cancel is outline. An edge
two triangles share cancels, and so does a long edge against the short
ones that meet it across a T-junction.
*/
static void SPG_LineOutline( spGeometry_t *geom, const spgEdge_t *edges, int n, spgEvent_t *ev ) {
	spFace_t *f = &geom->faces[edges[0].key];
	int i, j, cover = 0, open = 0, start = -1;
	for ( i = 0; i < n; i++ ) {
		ev[i * 2].t = edges[i].t0;
		ev[i * 2].delta = edges[i].dir;
		ev[i * 2].vert = edges[i].v0;
		ev[i * 2 + 1].t = edges[i].t1;
		ev[i * 2 + 1].delta = -edges[i].dir;
		ev[i * 2 + 1].vert = edges[i].v1;
	}
	qsort( ev, n * 2, sizeof( *ev ), SPG_EventCompare );
	for ( i = 0; i < n * 2; i = j ) {
		// every change at this point; the first vertex there stands for it
		for ( j = i; j < n * 2 && ev[j].t == ev[i].t; j++ )
			cover += ev[j].delta;
		if ( open && cover != open ) {
			// a run of one coverage ends: an outline edge, wound as its triangles have it
			vec3_t *e = geom->faceEdges[geom->numFaceEdges++];
			VectorCopy( geom->verts[open > 0 ? start : ev[i].vert], e[0] );
			VectorCopy( geom->verts[open > 0 ? ev[i].vert : start], e[1] );
			f->numEdges++;
		}
		if ( cover != open ) {
			open = cover;
			start = ev[i].vert;
		}
	}
}


/*
================
SP_BuildFaces

Merges the triangles that are not from patches into faces of one material
on one plane. Triangles meet where their edges overlap on one line, matched
by position (so across draw surfaces, and across T-junctions). A face grows
from its largest triangle, whose plane it keeps while it grows: a triangle
joins it when it meets one of its triangles and lies on that plane
(SPG_OnPlane), so a curved soup can't drift off it a degree at a time, and
which stays the face's plane, so each of its triangles is within
SPG_FACE_COS and SPG_FACE_DIST of it. Its outline is where its triangles'
edges don't cancel (SPG_LineOutline).
================
*/
void SP_BuildFaces( spGeometry_t *geom ) {
	spgEdge_t *edges;
	spgEvent_t *events;
	int (*q)[3];
	int (*pairs)[2];
	spgSeed_t *order;
	int *faceOf, *faceSeed, *queue, *adjStart, *adj;
	vec3_t *triNormal;
	float *triArea;
	int numEdges = 0, numPairs = 0, maxPairs, numFaces = 0, maxLine = 0, i, j, k;

	SPG_FreeFaces( geom );
	if ( geom->numTris <= 0 )
		return;

	// the vertices on a grid, so edges match across draw surfaces
	q = malloc( geom->numVerts * sizeof( *q ) );
	for ( i = 0; i < geom->numVerts; i++ )
		for ( k = 0; k < 3; k++ )
			q[i][k] = (int)floorf( geom->verts[i][k] * SPG_WELD + 0.5f );

	// each triangle's plane and edges
	triNormal = malloc( geom->numTris * sizeof( *triNormal ) );
	triArea = malloc( geom->numTris * sizeof( *triArea ) );
	edges = malloc( geom->numTris * 3 * sizeof( *edges ) );
	for ( i = 0; i < geom->numTris; i++ ) {
		const int *t = geom->tris[i];
		vec3_t e1, e2;
		VectorSubtract( geom->verts[t[1]], geom->verts[t[0]], e1 );
		VectorSubtract( geom->verts[t[2]], geom->verts[t[0]], e2 );
		CrossProduct( e1, e2, triNormal[i] );
		triArea[i] = 0.5f * VectorNormalize( triNormal[i] );
		if ( geom->triPatch && geom->triPatch[i] )
			continue;
		for ( k = 0; k < 3; k++ ) {
			const int v0 = t[k], v1 = t[( k + 1 ) % 3];
			spgEdge_t *e = &edges[numEdges];
			if ( !SPG_MakeEdge( e, q[v0], q[v1] ) )
				continue;		// welded to a point
			e->key = i;
			if ( e->dir < 0 ) {
				const int64_t s = e->t0;
				e->t0 = e->t1;
				e->t1 = s;
				e->v0 = v1;
				e->v1 = v0;
			} else {
				e->v0 = v0;
				e->v1 = v1;
			}
			numEdges++;
		}
	}
	free( q );

	// triangles meet where their edges overlap on a line
	qsort( edges, numEdges, sizeof( *edges ), SPG_EdgeCompareLine );
	maxPairs = numEdges + 16;
	pairs = malloc( maxPairs * sizeof( *pairs ) );
	for ( i = 0; i < numEdges; i = j ) {
		for ( j = i + 1; j < numEdges && !SPG_LineCompare( &edges[i], &edges[j] ); j++ )
			;
		maxLine = MAX( maxLine, j - i );
		for ( k = i; k < j; k++ ) {
			int m;
			for ( m = k + 1; m < j && edges[m].t0 < edges[k].t1; m++ ) {
				if ( edges[m].key == edges[k].key )
					continue;
				if ( numPairs + 2 > maxPairs ) {
					maxPairs *= 2;
					pairs = realloc( pairs, maxPairs * sizeof( *pairs ) );
				}
				pairs[numPairs][0] = edges[k].key;
				pairs[numPairs++][1] = edges[m].key;
				pairs[numPairs][0] = edges[m].key;
				pairs[numPairs++][1] = edges[k].key;
			}
		}
	}
	qsort( pairs, numPairs, sizeof( *pairs ), SPG_IntCompare );
	adjStart = malloc( ( geom->numTris + 1 ) * sizeof( *adjStart ) );
	adj = malloc( MAX( numPairs, 1 ) * sizeof( *adj ) );
	for ( i = 0, k = 0, j = 0; i < geom->numTris; i++ ) {
		adjStart[i] = j;
		for ( ; k < numPairs && pairs[k][0] == i; k++ )
			if ( j == adjStart[i] || adj[j - 1] != pairs[k][1] )
				adj[j++] = pairs[k][1];
	}
	adjStart[geom->numTris] = j;
	free( pairs );

	// the faces, each grown from its largest triangle on that triangle's plane
	order = malloc( geom->numTris * sizeof( *order ) );
	queue = malloc( geom->numTris * sizeof( *queue ) );
	faceOf = malloc( geom->numTris * sizeof( *faceOf ) );
	faceSeed = malloc( geom->numTris * sizeof( *faceSeed ) );
	for ( i = 0; i < geom->numTris; i++ ) {
		order[i].area = triArea[i];
		order[i].tri = i;
		faceOf[i] = -1;
	}
	qsort( order, geom->numTris, sizeof( *order ), SPG_SeedCompare );
	for ( i = 0; i < geom->numTris; i++ ) {
		const int seed = order[i].tri;
		float dist;
		int head = 0, tail = 0;
		if ( faceOf[seed] >= 0 || ( geom->triPatch && geom->triPatch[seed] ) )
			continue;
		dist = DotProduct( triNormal[seed], geom->verts[geom->tris[seed][0]] );
		faceSeed[numFaces] = seed;
		faceOf[seed] = numFaces;
		queue[tail++] = seed;
		while ( head < tail ) {
			const int t = queue[head++];
			for ( k = adjStart[t]; k < adjStart[t + 1]; k++ ) {
				const int o = adj[k];
				if ( faceOf[o] >= 0 || geom->materials[o] != geom->materials[seed] )
					continue;
				if ( !SPG_OnPlane( geom, o, triNormal[o], triNormal[seed], dist ) )
					continue;
				faceOf[o] = numFaces;
				queue[tail++] = o;
			}
		}
		numFaces++;
	}
	free( order );
	free( queue );
	free( adj );
	free( adjStart );

	geom->faces = calloc( MAX( numFaces, 1 ), sizeof( *geom->faces ) );
	geom->faceTris = malloc( geom->numTris * sizeof( *geom->faceTris ) );
	geom->numFaces = numFaces;
	for ( i = 0; i < geom->numTris; i++ ) {
		spFace_t *f;
		if ( faceOf[i] < 0 )
			continue;
		f = &geom->faces[faceOf[i]];
		f->numTris++;
		f->material = geom->materials[i];
	}
	for ( i = 0, k = 0; i < numFaces; i++ ) {
		geom->faces[i].firstTri = k;
		k += geom->faces[i].numTris;
		geom->faces[i].numTris = 0;
		ClearBounds( geom->faces[i].mins, geom->faces[i].maxs );
	}
	for ( i = 0; i < geom->numTris; i++ ) {
		spFace_t *f;
		if ( faceOf[i] < 0 )
			continue;
		f = &geom->faces[faceOf[i]];
		geom->faceTris[f->firstTri + f->numTris++] = i;
		f->area += triArea[i];
		for ( k = 0; k < 3; k++ )
			AddPointToBounds( geom->verts[geom->tris[i][k]], f->mins, f->maxs );
	}
	for ( i = 0; i < numFaces; i++ ) {
		// the plane: its seed's, which each of its triangles is on
		spFace_t *f = &geom->faces[i];
		VectorCopy( triNormal[faceSeed[i]], f->normal );
		f->dist = DotProduct( f->normal, geom->verts[geom->tris[faceSeed[i]][0]] );
	}
	free( faceSeed );

	// outlines, line by line within each face; a line's runs are at most
	// twice its edges
	for ( i = 0; i < numEdges; i++ )
		edges[i].key = faceOf[edges[i].key];
	qsort( edges, numEdges, sizeof( *edges ), SPG_EdgeCompareKey );
	geom->faceEdges = malloc( MAX( numEdges * 2, 1 ) * sizeof( *geom->faceEdges ) );
	events = malloc( MAX( maxLine * 2, 1 ) * sizeof( *events ) );
	for ( i = 0; i < numEdges; i = j ) {
		spFace_t *f = &geom->faces[edges[i].key];
		for ( j = i + 1; j < numEdges && edges[j].key == edges[i].key && !SPG_LineCompare( &edges[i], &edges[j] ); j++ )
			;
		if ( !f->numEdges )
			f->firstEdge = geom->numFaceEdges;
		SPG_LineOutline( geom, edges + i, j - i, events );
	}

	free( events );
	free( edges );
	free( faceOf );
	free( triArea );
	free( triNormal );
}



/*
================
SPG_FaceClusters

The clusters each face is in: those of the leaves that list one of its
draw surfaces.
================
*/
static void SPG_FaceClusters( spGeometry_t *geom, const dleaf_t *leafs, int numLeafs, const int *leafSurfaces, int numLeafSurfaces,
	int numSurfs ) {
	spgPair_t *surfFace, *faceCluster;
	int *surfStart;
	int numSurfFace = 0, numFaceCluster = 0, maxFaceCluster, i, j, k;

	free( geom->faceClusters );
	geom->faceClusters = NULL;
	geom->numFaceClusters = 0;
	if ( !geom->numFaces || !geom->triSurface || numSurfs <= 0 )
		return;

	// each surface's faces
	surfFace = malloc( geom->numTris * sizeof( *surfFace ) );
	for ( i = 0; i < geom->numFaces; i++ ) {
		const spFace_t *f = &geom->faces[i];
		for ( j = 0; j < f->numTris; j++ ) {
			const int s = geom->triSurface[geom->faceTris[f->firstTri + j]];
			if ( s < 0 || s >= numSurfs )
				continue;
			surfFace[numSurfFace].a = s;
			surfFace[numSurfFace].b = i;
			numSurfFace++;
		}
	}
	qsort( surfFace, numSurfFace, sizeof( *surfFace ), SPG_PairCompare );
	for ( i = 0, k = 0; i < numSurfFace; i++ )
		if ( !k || SPG_PairCompare( &surfFace[k - 1], &surfFace[i] ) )
			surfFace[k++] = surfFace[i];
	numSurfFace = k;
	surfStart = calloc( numSurfs + 1, sizeof( *surfStart ) );
	for ( i = 0; i < numSurfFace; i++ )
		surfStart[surfFace[i].a + 1]++;
	for ( i = 0; i < numSurfs; i++ )
		surfStart[i + 1] += surfStart[i];

	// (face, cluster) for each leaf's surfaces
	maxFaceCluster = 1024;
	faceCluster = malloc( maxFaceCluster * sizeof( *faceCluster ) );
	for ( i = 0; i < numLeafs; i++ ) {
		const int cluster = LittleLong( leafs[i].cluster );
		const int first = LittleLong( leafs[i].firstLeafSurface ), count = LittleLong( leafs[i].numLeafSurfaces );
		if ( cluster < 0 || first < 0 || count < 0 || first + count > numLeafSurfaces )
			continue;
		for ( j = first; j < first + count; j++ ) {
			const int s = LittleLong( leafSurfaces[j] );
			if ( s < 0 || s >= numSurfs )
				continue;
			for ( k = surfStart[s]; k < surfStart[s + 1]; k++ ) {
				if ( numFaceCluster == maxFaceCluster ) {
					maxFaceCluster *= 2;
					faceCluster = realloc( faceCluster, maxFaceCluster * sizeof( *faceCluster ) );
				}
				faceCluster[numFaceCluster].a = surfFace[k].b;
				faceCluster[numFaceCluster].b = cluster;
				numFaceCluster++;
			}
		}
	}
	qsort( faceCluster, numFaceCluster, sizeof( *faceCluster ), SPG_PairCompare );
	geom->faceClusters = malloc( MAX( numFaceCluster, 1 ) * sizeof( *geom->faceClusters ) );
	for ( i = 0; i < numFaceCluster; i++ ) {
		spFace_t *f;
		if ( i && !SPG_PairCompare( &faceCluster[i - 1], &faceCluster[i] ) )
			continue;
		f = &geom->faces[faceCluster[i].a];
		if ( !f->numClusters )
			f->firstCluster = geom->numFaceClusters;
		geom->faceClusters[geom->numFaceClusters++] = faceCluster[i].b;
		f->numClusters++;
	}
	free( faceCluster );
	free( surfStart );
	free( surfFace );
}


// =======================================================================
// Visibility (#16)
// =======================================================================

int SP_PointCluster( const spVis_t *vis, const vec3_t p ) {
	int node = 0, steps = 0;
	if ( !vis->numNodes || !vis->numLeafs )
		return -1;
	while ( node >= 0 ) {
		const float *plane;
		if ( node >= vis->numNodes || ++steps > vis->numNodes )
			return -1;		// a damaged tree
		plane = vis->planes[vis->nodes[node][0]];
		node = ( DotProduct( p, plane ) - plane[3] >= 0.0f ) ? vis->nodes[node][1] : vis->nodes[node][2];
	}
	node = -( node + 1 );
	return node < vis->numLeafs ? vis->leafCluster[node] : -1;
}


qboolean SP_ClusterSees( const spVis_t *vis, int from, int to ) {
	if ( !vis->vis || from < 0 || to < 0 || from >= vis->numClusters || to >= vis->numClusters )
		return qtrue;
	return ( vis->vis[from * vis->clusterBytes + ( to >> 3 )] & ( 1 << ( to & 7 ) ) ) ? qtrue : qfalse;
}


void SP_FreeVis( spVis_t *vis ) {
	free( vis->planes );
	free( vis->nodes );
	free( vis->leafCluster );
	free( vis->vis );
	Com_Memset( vis, 0, sizeof( *vis ) );
}


// the tree, the leaves' clusters and the visibility; a damaged tree leaves
// it empty, and damaged visibility leaves it without (every cluster then
// sees every other)
static void SPG_LoadVis( spVis_t *vis, const dplane_t *planes, int numPlanes, const dnode_t *nodes, int numNodes,
	const dleaf_t *leafs, int numLeafs, const byte *visData, int visLen ) {
	int i, k;

	Com_Memset( vis, 0, sizeof( *vis ) );
	if ( numPlanes <= 0 || numNodes <= 0 || numLeafs <= 0 )
		return;
	vis->planes = malloc( numPlanes * sizeof( *vis->planes ) );
	vis->nodes = malloc( numNodes * sizeof( *vis->nodes ) );
	vis->leafCluster = malloc( numLeafs * sizeof( *vis->leafCluster ) );
	vis->numPlanes = numPlanes;
	vis->numNodes = numNodes;
	vis->numLeafs = numLeafs;
	for ( i = 0; i < numPlanes; i++ ) {
		for ( k = 0; k < 3; k++ )
			vis->planes[i][k] = LittleFloat( planes[i].normal[k] );
		vis->planes[i][3] = LittleFloat( planes[i].dist );
	}
	for ( i = 0; i < numNodes; i++ ) {
		vis->nodes[i][0] = LittleLong( nodes[i].planeNum );
		vis->nodes[i][1] = LittleLong( nodes[i].children[0] );
		vis->nodes[i][2] = LittleLong( nodes[i].children[1] );
		if ( vis->nodes[i][0] < 0 || vis->nodes[i][0] >= numPlanes ) {
			SP_FreeVis( vis );
			return;
		}
	}
	for ( i = 0; i < numLeafs; i++ )
		vis->leafCluster[i] = LittleLong( leafs[i].cluster );
	if ( visLen >= 8 ) {
		const int numClusters = LittleLong( ( (const int *)visData )[0] );
		const int clusterBytes = LittleLong( ( (const int *)visData )[1] );
		if ( numClusters > 0 && clusterBytes > 0 && clusterBytes >= ( numClusters + 7 ) / 8
			&& (int64_t)numClusters * clusterBytes <= visLen - 8 ) {
			vis->numClusters = numClusters;
			vis->clusterBytes = clusterBytes;
			vis->vis = malloc( numClusters * clusterBytes );
			Com_Memcpy( vis->vis, visData + 8, numClusters * clusterBytes );
		}
	}
}


// the lumps a model's surfaces are read from
typedef struct {
	const dshader_t		*shaders;
	const dsurface_t	*surfs;
	const drawVert_t	*dverts;
	const int			*dindexes;
	int					numShaders, numSurfs, numDVerts, numDIndexes;
	const int			*shaderMaterials;	// each shader's (SPG_ShaderMaterials)
} spgLumps_t;


/*
The material of each of a BSP's shaders: the level's own (table) or guessed
from its flags and name; -1 for a shader whose surfaces the sound geometry
skips: sky, nodraw and non-solid ones (water, fog, decals). entries (NULL
for none) gets the entry of table each came from, -1 for none.
*/
static void SPG_ShaderMaterials( const dshader_t *shaders, int numShaders, const spSurfaceTable_t *table,
	int *materials, int *entries ) {
	int i;

	for ( i = 0; i < numShaders; i++ ) {
		const int surfaceFlags = LittleLong( shaders[i].surfaceFlags );
		const int contents = LittleLong( shaders[i].contentFlags );
		char name[MAX_QPATH];
		int entry = -1;

		if ( ( surfaceFlags & ( SURF_SKY | SURF_NODRAW ) ) || !( contents & CONTENTS_SOLID ) ) {
			materials[i] = -1;
		} else {
			Q_strncpyz( name, shaders[i].shader, sizeof( name ) );
			materials[i] = SP_SurfaceMaterial( table, name, surfaceFlags, &entry );
		}
		if ( entries )
			entries[i] = entry;
	}
}


// the solid surfaces first .. first + count - 1 into b
static void SPG_ReadSurfaces( spgBuild_t *b, const spgLumps_t *l, int first, int count ) {
	int i, j;

	if ( first < 0 || count < 0 || first + count > l->numSurfs )
		return;
	for ( i = first; i < first + count; i++ ) {
		const dsurface_t *s = &l->surfs[i];
		const int type = LittleLong( s->surfaceType );
		const int shaderNum = LittleLong( s->shaderNum );
		const int firstVert = LittleLong( s->firstVert ), numVerts = LittleLong( s->numVerts );
		const int firstIndex = LittleLong( s->firstIndex ), numIndexes = LittleLong( s->numIndexes );
		int material;

		if ( shaderNum < 0 || shaderNum >= l->numShaders )
			continue;
		if ( firstVert < 0 || numVerts < 0 || firstVert + numVerts > l->numDVerts )
			continue;
		material = l->shaderMaterials[shaderNum];
		if ( material < 0 )
			continue;		// sky, nodraw or not solid
		b->surface = i;
		b->inPatch = ( type == MST_PATCH );

		if ( type == MST_PLANAR || type == MST_TRIANGLE_SOUP ) {
			const drawVert_t *dv = l->dverts + firstVert;
			int base;
			if ( firstIndex < 0 || numIndexes < 3 || firstIndex + numIndexes > l->numDIndexes )
				continue;
			SPG_Grow( b, numVerts, numIndexes / 3 );
			base = b->numVerts;
			for ( j = 0; j < numVerts; j++ ) {
				b->verts[base + j][0] = LittleFloat( dv[j].xyz[0] );
				b->verts[base + j][1] = LittleFloat( dv[j].xyz[1] );
				b->verts[base + j][2] = LittleFloat( dv[j].xyz[2] );
			}
			b->numVerts += numVerts;
			for ( j = 0; j + 2 < numIndexes; j += 3 ) {
				const int i0 = LittleLong( l->dindexes[firstIndex + j] );
				const int i1 = LittleLong( l->dindexes[firstIndex + j + 1] );
				const int i2 = LittleLong( l->dindexes[firstIndex + j + 2] );
				vec3_t nrm;
				if ( i0 < 0 || i1 < 0 || i2 < 0 || i0 >= numVerts || i1 >= numVerts || i2 >= numVerts )
					continue;
				// face the way the surface does
				nrm[0] = LittleFloat( dv[i0].normal[0] ) + LittleFloat( dv[i1].normal[0] ) + LittleFloat( dv[i2].normal[0] );
				nrm[1] = LittleFloat( dv[i0].normal[1] ) + LittleFloat( dv[i1].normal[1] ) + LittleFloat( dv[i2].normal[1] );
				nrm[2] = LittleFloat( dv[i0].normal[2] ) + LittleFloat( dv[i1].normal[2] ) + LittleFloat( dv[i2].normal[2] );
				SPG_AddTri( b, base + i0, base + i1, base + i2, nrm, material );
			}
		} else if ( type == MST_PATCH ) {
			const int w = LittleLong( s->patchWidth ), h = LittleLong( s->patchHeight );
			if ( w * h != numVerts )
				continue;
			SPG_AddPatch( b, l->dverts + firstVert, w, h, material );
		}
	}
}


// b's triangles as a geometry (taking its arrays), with its faces; NULL and b freed if it has none
static spGeometry_t *SPG_FromBuild( spgBuild_t *b, const char *name ) {
	spGeometry_t *geom;
	if ( !b->numTris ) {
		free( b->verts );
		free( b->tris );
		free( b->materials );
		free( b->surfaces );
		free( b->patch );
		Com_Memset( b, 0, sizeof( *b ) );
		return NULL;
	}
	geom = calloc( 1, sizeof( *geom ) );
	geom->verts = b->verts;
	geom->numVerts = b->numVerts;
	geom->tris = b->tris;
	geom->materials = b->materials;
	geom->triSurface = b->surfaces;
	geom->triPatch = b->patch;
	geom->numTris = b->numTris;
	Q_strncpyz( geom->name, name, sizeof( geom->name ) );
	Com_Memset( b, 0, sizeof( *b ) );
	SP_BuildFaces( geom );
	return geom;
}


// bspName's file, if it is a Quake III BSP with its lumps inside it, in
// *buf (for FS_FreeFile); NULL, with nothing to free, if it isn't
static const dheader_t *SPG_ReadBSP( const char *bspName, void **buf ) {
	const dheader_t *header;
	int length, i;

	length = FS_ReadFile( bspName, buf );
	if ( !*buf )
		return NULL;
	header = (const dheader_t *)*buf;
	if ( length < (int)sizeof( *header ) || LittleLong( header->ident ) != BSP_IDENT || LittleLong( header->version ) != BSP_VERSION ) {
		Com_Printf( S_COLOR_YELLOW "sound geometry: %s is not a Quake III BSP\n", bspName );
		FS_FreeFile( *buf );
		*buf = NULL;
		return NULL;
	}
	for ( i = 0; i < HEADER_LUMPS; i++ ) {
		const int ofs = LittleLong( header->lumps[i].fileofs ), len = LittleLong( header->lumps[i].filelen );
		if ( ofs < 0 || len < 0 || ofs + len > length ) {
			Com_Printf( S_COLOR_YELLOW "sound geometry: %s is damaged\n", bspName );
			FS_FreeFile( *buf );
			*buf = NULL;
			return NULL;
		}
	}
	return header;
}

// a lump of the BSP header (SPG_ReadBSP) as an array of type, its length in count
#define SPG_LUMP( header, type, lump, count ) \
	( count = LittleLong( (header)->lumps[lump].filelen ) / (int)sizeof( type ), \
	  (const type *)( (const byte *)(header) + LittleLong( (header)->lumps[lump].fileofs ) ) )


/*
================
SP_LoadMapGeometryWith

Returns NULL if the map can't be read or has no usable surfaces. The world
model's surfaces are the geometry; each inline model's (doors, platforms and
other brush entities, #229) are a geometry of its own in geom->models, in
the model's frame. Each shader's material is the level's own from table
(#257) or guessed.
================
*/
spGeometry_t *SP_LoadMapGeometryWith( const char *bspName, const spSurfaceTable_t *table ) {
	void *buf;
	const dheader_t *header;
	const dmodel_t *models;
	const dplane_t *planes;
	const dnode_t *nodes;
	const dleaf_t *leafs;
	const int *leafSurfaces;
	const byte *visData;
	int i, numModels;
	int numPlanes, numNodes, numLeafs, numLeafSurfaces, visLen;
	int first, count;
	int *shaderMaterials;
	spgLumps_t l;
	spgBuild_t b;
	spGeometry_t *geom;

	header = SPG_ReadBSP( bspName, &buf );
	if ( !header )
		return NULL;
	l.shaders = SPG_LUMP( header, dshader_t, LUMP_SHADERS, l.numShaders );
	l.surfs = SPG_LUMP( header, dsurface_t, LUMP_SURFACES, l.numSurfs );
	l.dverts = SPG_LUMP( header, drawVert_t, LUMP_DRAWVERTS, l.numDVerts );
	l.dindexes = SPG_LUMP( header, int, LUMP_DRAWINDEXES, l.numDIndexes );
	models = SPG_LUMP( header, dmodel_t, LUMP_MODELS, numModels );
	planes = SPG_LUMP( header, dplane_t, LUMP_PLANES, numPlanes );
	nodes = SPG_LUMP( header, dnode_t, LUMP_NODES, numNodes );
	leafs = SPG_LUMP( header, dleaf_t, LUMP_LEAFS, numLeafs );
	leafSurfaces = SPG_LUMP( header, int, LUMP_LEAFSURFACES, numLeafSurfaces );
	visData = SPG_LUMP( header, byte, LUMP_VISIBILITY, visLen );
	if ( numModels < 1 ) {
		FS_FreeFile( buf );
		return NULL;
	}

	// each shader's material, the level's own (#257) or guessed
	shaderMaterials = malloc( MAX( l.numShaders, 1 ) * sizeof( *shaderMaterials ) );
	SPG_ShaderMaterials( l.shaders, l.numShaders, table, shaderMaterials, NULL );
	l.shaderMaterials = shaderMaterials;

	// the world model
	first = LittleLong( models[0].firstSurface );
	count = LittleLong( models[0].numSurfaces );
	if ( first < 0 || count < 0 || first + count > l.numSurfs )
		count = 0;
	Com_Memset( &b, 0, sizeof( b ) );
	SPG_ReadSurfaces( &b, &l, first, count );
	geom = SPG_FromBuild( &b, bspName );
	if ( !geom ) {
		free( shaderMaterials );
		FS_FreeFile( buf );
		return NULL;
	}
	SPG_LoadVis( &geom->vis, planes, numPlanes, nodes, numNodes, leafs, numLeafs, visData, visLen );
	SPG_FaceClusters( geom, leafs, numLeafs, leafSurfaces, numLeafSurfaces, first + count );

	// the inline models, each on its own so that no face spans two
	numModels = MIN( numModels, SP_MAX_MODELS );
	geom->models = calloc( numModels, sizeof( *geom->models ) );
	if ( geom->models ) {
		geom->numModels = numModels;
		for ( i = 1; i < numModels; i++ ) {
			Com_Memset( &b, 0, sizeof( b ) );
			SPG_ReadSurfaces( &b, &l, LittleLong( models[i].firstSurface ), LittleLong( models[i].numSurfaces ) );
			geom->models[i] = SPG_FromBuild( &b, va( "%s *%i", bspName, i ) );
		}
	}
	free( shaderMaterials );
	FS_FreeFile( buf );
	return geom;
}


/*
================
SP_LoadMapGeometry

SP_LoadMapGeometryWith the level's surfaces from its props file.
================
*/
spGeometry_t *SP_LoadMapGeometry( const char *bspName ) {
	spSurfaceTable_t table;
	spGeometry_t *geom;

	SP_LoadSurfaceTable( &table, bspName );
	geom = SP_LoadMapGeometryWith( bspName, &table );
	SP_FreeSurfaceTable( &table );
	return geom;
}


int SP_MapShaderMaterials( const char *bspName, const spSurfaceTable_t *table, spShaderMaterial_t *out, int max ) {
	void *buf;
	const dheader_t *header = SPG_ReadBSP( bspName, &buf );
	const dshader_t *shaders;
	const dsurface_t *surfs;
	int numShaders, numSurfs, *materials, *entries, *uses, i, n = 0;

	if ( !header )
		return -1;
	shaders = SPG_LUMP( header, dshader_t, LUMP_SHADERS, numShaders );
	surfs = SPG_LUMP( header, dsurface_t, LUMP_SURFACES, numSurfs );
	materials = malloc( MAX( numShaders, 1 ) * 3 * sizeof( *materials ) );
	entries = materials + MAX( numShaders, 1 );
	uses = entries + MAX( numShaders, 1 );
	SPG_ShaderMaterials( shaders, numShaders, table, materials, entries );
	Com_Memset( uses, 0, MAX( numShaders, 1 ) * sizeof( *uses ) );
	for ( i = 0; i < numSurfs; i++ ) {
		const int shaderNum = LittleLong( surfs[i].shaderNum );
		if ( shaderNum >= 0 && shaderNum < numShaders )
			uses[shaderNum]++;
	}
	for ( i = 0; i < numShaders && n < max; i++ ) {
		if ( materials[i] < 0 || !uses[i] )
			continue;
		Q_strncpyz( out[n].shader, shaders[i].shader, sizeof( out[n].shader ) );
		out[n].material = materials[i];
		out[n].entry = entries[i];
		out[n].numSurfaces = uses[i];
		n++;
	}
	free( materials );
	FS_FreeFile( buf );
	return n;
}


int SP_ModelTris( const spGeometry_t *geom, int *numVerts ) {
	int i, n = 0, v = 0;
	for ( i = 1; geom && i < geom->numModels; i++ ) {
		if ( geom->models[i] ) {
			n += geom->models[i]->numTris;
			v += geom->models[i]->numVerts;
		}
	}
	if ( numVerts )
		*numVerts = v;
	return n;
}


spGeometry_t *SP_CopyModels( const spGeometry_t *geom ) {
	spGeometry_t *copy;
	int i;
	if ( !geom || !SP_ModelTris( geom, NULL ) )
		return NULL;
	copy = calloc( 1, sizeof( *copy ) );
	copy->models = calloc( geom->numModels, sizeof( *copy->models ) );
	copy->numModels = geom->numModels;
	Q_strncpyz( copy->name, geom->name, sizeof( copy->name ) );
	for ( i = 1; i < geom->numModels; i++ ) {
		const spGeometry_t *m = geom->models[i];
		spGeometry_t *c;
		if ( !m )
			continue;
		c = copy->models[i] = calloc( 1, sizeof( *c ) );
		c->verts = malloc( m->numVerts * sizeof( *c->verts ) );
		c->tris = malloc( m->numTris * sizeof( *c->tris ) );
		c->materials = malloc( m->numTris * sizeof( *c->materials ) );
		Com_Memcpy( c->verts, m->verts, m->numVerts * sizeof( *c->verts ) );
		Com_Memcpy( c->tris, m->tris, m->numTris * sizeof( *c->tris ) );
		Com_Memcpy( c->materials, m->materials, m->numTris * sizeof( *c->materials ) );
		c->numVerts = m->numVerts;
		c->numTris = m->numTris;
		Q_strncpyz( c->name, m->name, sizeof( c->name ) );
	}
	return copy;
}


int SP_PlaceModels( const spGeometry_t *geom, const spPoseSet_t *poses, vec3_t *verts, int (*tris)[3], int *materials ) {
	byte placed[SP_MAX_MODELS];
	int i, k, numVerts = 0, numTris = 0;
	if ( !geom || !poses || poses->numModels != geom->numModels )
		return 0;
	Com_Memset( placed, 0, sizeof( placed ) );
	for ( i = 0; i < poses->num; i++ ) {
		const spPose_t *p = &poses->pose[i];
		const spGeometry_t *m = ( p->model > 0 && p->model < geom->numModels ) ? geom->models[p->model] : NULL;
		if ( !m || placed[p->model] )
			continue;		// none, or placed already (the buffers hold each model once)
		placed[p->model] = 1;
		for ( k = 0; k < m->numVerts; k++ )
			SP_PosePoint( p, m->verts[k], verts[numVerts + k] );
		for ( k = 0; k < m->numTris; k++ ) {
			tris[numTris][0] = m->tris[k][0] + numVerts;
			tris[numTris][1] = m->tris[k][1] + numVerts;
			tris[numTris][2] = m->tris[k][2] + numVerts;
			if ( materials )
				materials[numTris] = m->materials[k];
			numTris++;
		}
		numVerts += m->numVerts;
	}
	return numTris;
}


void SP_FreeGeometry( spGeometry_t *geom ) {
	if ( !geom )
		return;
	free( geom->verts );
	free( geom->tris );
	free( geom->materials );
	free( geom->triSurface );
	free( geom->triPatch );
	SPG_FreeFaces( geom );
	SP_FreeVis( &geom->vis );
	free( geom->probes );
	if ( geom->models ) {
		int i;
		for ( i = 0; i < geom->numModels; i++ )
			SP_FreeGeometry( geom->models[i] );
		free( geom->models );
	}
	free( geom );
}
