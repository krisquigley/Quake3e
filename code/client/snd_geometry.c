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
 * The materials' acoustic values live here, for Steam Audio's scene and the
 * image sources alike.
 */

#include "snd_local.h"
#include "snd_sp_surfaces.h"

#define SPG_PATCH_STEPS		4		// subdivisions per bezier span
// faces: triangles sharing an edge merge when their normals are within 1
// degree and their plane distances within half a unit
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
// (spMaterial_t); Steam Audio's presets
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

typedef struct {
	int		q[3];
	int		vert;
} spgWeld_t;

typedef struct {
	int		a, b;			// welded vertices, a < b
	int		key;			// a triangle, or a face
	int		v0, v1;			// the edge's vertices as the triangle has them
} spgEdge_t;

typedef struct {
	int		a, b;
} spgPair_t;

static int SPG_WeldCompare( const void *x, const void *y ) {
	const spgWeld_t *a = x, *b = y;
	int i;
	for ( i = 0; i < 3; i++ )
		if ( a->q[i] != b->q[i] )
			return a->q[i] < b->q[i] ? -1 : 1;
	return a->vert - b->vert;
}

// by key, then vertices
static int SPG_EdgeCompare( const void *x, const void *y ) {
	const spgEdge_t *a = x, *b = y;
	if ( a->key != b->key )
		return a->key < b->key ? -1 : 1;
	if ( a->a != b->a )
		return a->a < b->a ? -1 : 1;
	return a->b < b->b ? -1 : a->b > b->b;
}

// by vertices, then key
static int SPG_EdgeCompareAB( const void *x, const void *y ) {
	const spgEdge_t *a = x, *b = y;
	if ( a->a != b->a )
		return a->a < b->a ? -1 : 1;
	if ( a->b != b->b )
		return a->b < b->b ? -1 : 1;
	return a->key < b->key ? -1 : a->key > b->key;
}

static int SPG_PairCompare( const void *x, const void *y ) {
	const spgPair_t *a = x, *b = y;
	if ( a->a != b->a )
		return a->a < b->a ? -1 : 1;
	return a->b < b->b ? -1 : a->b > b->b;
}

static int SPG_Find( int *parent, int i ) {
	while ( parent[i] != i ) {
		parent[i] = parent[parent[i]];
		i = parent[i];
	}
	return i;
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


/*
================
SP_BuildFaces

Merges the triangles that are not from patches into faces: triangles that
share an edge (matched by position, so across draw surfaces), are of one
material, and whose planes agree (SPG_FACE_COS, SPG_FACE_DIST). A face's
plane is the area-weighted mean of its triangles'; its outline is the
edges that only one of its triangles has.
================
*/
void SP_BuildFaces( spGeometry_t *geom ) {
	spgWeld_t *weld;
	spgEdge_t *edges;
	int *weldId, *parent, *faceOf;
	vec3_t *triNormal;
	float *triDist, *triArea;
	int numEdges = 0, numFaces = 0, i, j, k, id;

	SPG_FreeFaces( geom );
	if ( geom->numTris <= 0 )
		return;

	// weld the vertices on a grid, so edges match across draw surfaces
	weld = malloc( geom->numVerts * sizeof( *weld ) );
	weldId = malloc( geom->numVerts * sizeof( *weldId ) );
	for ( i = 0; i < geom->numVerts; i++ ) {
		for ( k = 0; k < 3; k++ )
			weld[i].q[k] = (int)floorf( geom->verts[i][k] * SPG_WELD + 0.5f );
		weld[i].vert = i;
	}
	qsort( weld, geom->numVerts, sizeof( *weld ), SPG_WeldCompare );
	for ( i = 0, id = -1; i < geom->numVerts; i++ ) {
		if ( i == 0 || weld[i - 1].q[0] != weld[i].q[0] || weld[i - 1].q[1] != weld[i].q[1] || weld[i - 1].q[2] != weld[i].q[2] )
			id++;
		weldId[weld[i].vert] = id;
	}
	free( weld );

	// each triangle's plane
	triNormal = malloc( geom->numTris * sizeof( *triNormal ) );
	triDist = malloc( geom->numTris * sizeof( *triDist ) );
	triArea = malloc( geom->numTris * sizeof( *triArea ) );
	parent = malloc( geom->numTris * sizeof( *parent ) );
	edges = malloc( geom->numTris * 3 * sizeof( *edges ) );
	for ( i = 0; i < geom->numTris; i++ ) {
		const int *t = geom->tris[i];
		vec3_t e1, e2;
		VectorSubtract( geom->verts[t[1]], geom->verts[t[0]], e1 );
		VectorSubtract( geom->verts[t[2]], geom->verts[t[0]], e2 );
		CrossProduct( e1, e2, triNormal[i] );
		triArea[i] = 0.5f * VectorNormalize( triNormal[i] );
		triDist[i] = DotProduct( triNormal[i], geom->verts[t[0]] );
		parent[i] = i;
		if ( geom->triPatch && geom->triPatch[i] )
			continue;
		for ( k = 0; k < 3; k++ ) {
			const int v0 = t[k], v1 = t[( k + 1 ) % 3];
			spgEdge_t *e = &edges[numEdges++];
			e->a = MIN( weldId[v0], weldId[v1] );
			e->b = MAX( weldId[v0], weldId[v1] );
			e->key = i;
			e->v0 = v0;
			e->v1 = v1;
		}
	}

	// join the triangles on each shared edge whose planes and materials agree
	qsort( edges, numEdges, sizeof( *edges ), SPG_EdgeCompareAB );
	for ( i = 0; i < numEdges; i = j ) {
		for ( j = i + 1; j < numEdges && edges[j].a == edges[i].a && edges[j].b == edges[i].b; j++ )
			;
		for ( k = i; k < j; k++ ) {
			int m;
			for ( m = k + 1; m < j; m++ ) {
				const int t0 = edges[k].key, t1 = edges[m].key;
				if ( geom->materials[t0] != geom->materials[t1] )
					continue;
				if ( DotProduct( triNormal[t0], triNormal[t1] ) < SPG_FACE_COS )
					continue;
				if ( fabsf( triDist[t0] - triDist[t1] ) > SPG_FACE_DIST )
					continue;
				parent[SPG_Find( parent, t0 )] = SPG_Find( parent, t1 );
			}
		}
	}

	// number the faces
	faceOf = malloc( geom->numTris * sizeof( *faceOf ) );
	for ( i = 0; i < geom->numTris; i++ )
		faceOf[i] = -1;
	for ( i = 0; i < geom->numTris; i++ ) {
		int root;
		if ( geom->triPatch && geom->triPatch[i] )
			continue;
		root = SPG_Find( parent, i );
		if ( faceOf[root] < 0 )
			faceOf[root] = numFaces++;
		faceOf[i] = faceOf[root];
	}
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
		// the plane: area-weighted normals; the distance below, once the normal is known
		VectorMA( f->normal, triArea[i], triNormal[i], f->normal );
		f->area += triArea[i];
		for ( k = 0; k < 3; k++ )
			AddPointToBounds( geom->verts[geom->tris[i][k]], f->mins, f->maxs );
	}
	for ( i = 0; i < numFaces; i++ ) {
		spFace_t *f = &geom->faces[i];
		double dist = 0.0;
		VectorNormalize( f->normal );
		for ( j = 0; j < f->numTris; j++ ) {
			const int t = geom->faceTris[f->firstTri + j];
			vec3_t c;
			VectorAdd( geom->verts[geom->tris[t][0]], geom->verts[geom->tris[t][1]], c );
			VectorAdd( c, geom->verts[geom->tris[t][2]], c );
			dist += triArea[t] * DotProduct( f->normal, c ) / 3.0;
		}
		f->dist = f->area > 0.0f ? (float)( dist / f->area ) : 0.0f;
	}

	// outlines: the edges of a face that only one of its triangles has
	for ( i = 0; i < numEdges; i++ )
		edges[i].key = faceOf[edges[i].key];
	qsort( edges, numEdges, sizeof( *edges ), SPG_EdgeCompare );
	geom->faceEdges = malloc( MAX( numEdges, 1 ) * sizeof( *geom->faceEdges ) );
	for ( i = 0; i < numEdges; i = j ) {
		spFace_t *f = &geom->faces[edges[i].key];
		for ( j = i + 1; j < numEdges && !SPG_EdgeCompare( &edges[i], &edges[j] ); j++ )
			;
		if ( !f->numEdges )
			f->firstEdge = geom->numFaceEdges;
		if ( j == i + 1 ) {
			VectorCopy( geom->verts[edges[i].v0], geom->faceEdges[geom->numFaceEdges][0] );
			VectorCopy( geom->verts[edges[i].v1], geom->faceEdges[geom->numFaceEdges][1] );
			geom->numFaceEdges++;
			f->numEdges++;
		}
	}

	free( edges );
	free( faceOf );
	free( parent );
	free( triArea );
	free( triDist );
	free( triNormal );
	free( weldId );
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
	free( geom->pathCache );
	if ( geom->models ) {
		int i;
		for ( i = 0; i < geom->numModels; i++ )
			SP_FreeGeometry( geom->models[i] );
		free( geom->models );
	}
	free( geom );
}
