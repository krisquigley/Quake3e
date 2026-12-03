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
 * snd_imagesource.c -- early reflections from image sources (#16); see
 * snd_imagesource.h
 */

#include "snd_local.h"
#include "snd_imagesource.h"
#include "snd_sp_bvh.h"

#define IS_UNITS_PER_METRE	SND_UNITS_PER_METRE
#define IS_SPEED			( SND_SPEED_OF_SOUND * SND_UNITS_PER_METRE )	// units per second

// a face that reflects, with what the tests of a reflection point need: its
// triangles and outline in two coordinates of its plane
typedef struct {
	float	plane[4];				// normal, dist
	float	gain[SND_BANDS];		// pressure it mirrors per band (SP_MaterialReflection)
	vec3_t	mins, maxs;
	vec3_t	u, v;					// axes in the plane
	int		firstTri, numTris;		// into tris
	int		firstEdge, numEdges;	// into edges
	int		firstCluster, numClusters;	// into clusters
	int		geomFace;				// the face in the spGeometry_t it was built from
	// a mover's face (#229): its model, and where it is in the model's frame.
	// The fields above are where IS_PlaceMovers last put it; its triangles
	// and edges stay in the model's frame, u and v placed with it, so a
	// point's coordinates are its own along u and v less uo and vo
	int		model;					// 0: the world's
	qboolean	off;				// its model has no pose: it neither reflects nor is seen
	float	lplane[4];
	vec3_t	lu, lv, lmins, lmaxs;
	float	uo, vo;
} isFace_t;

struct isLevel_s {
	isFace_t	*faces;
	int			numFaces;
	int			numWorldFaces;		// the world's first, then the movers'
	float		(*tris)[6];			// u, v of three corners
	float		(*edges)[4];		// u, v of two ends
	int			*clusters;
	spVis_t		vis;
	bvhTree_t	*bvh;				// every triangle, for the legs
	int			numTris;
	int			buildMs;
	char		desc[320];
	// the movers (#229)
	spGeometry_t	*models;		// the inline models' triangles, in their frames (SP_CopyModels)
	int			numMovers;			// models with triangles
	bvhTree_t	*moverBvh;			// the placed movers' triangles, for the legs; NULL: none placed
	vec3_t		*placedVerts;		// scratch for it
	int			(*placedTris)[3];
	spPose_t	pose[SP_MAX_MODELS];	// where each was placed
	byte		posed[SP_MAX_MODELS];
	isPlaced_t	placed;
};


// =======================================================================
// The level
// =======================================================================

static void IS_CopyVis( spVis_t *to, const spVis_t *from ) {
	Com_Memset( to, 0, sizeof( *to ) );
	if ( !from->numNodes || !from->numLeafs )
		return;
	*to = *from;
	to->planes = malloc( from->numPlanes * sizeof( *to->planes ) );
	to->nodes = malloc( from->numNodes * sizeof( *to->nodes ) );
	to->leafCluster = malloc( from->numLeafs * sizeof( *to->leafCluster ) );
	Com_Memcpy( to->planes, from->planes, from->numPlanes * sizeof( *to->planes ) );
	Com_Memcpy( to->nodes, from->nodes, from->numNodes * sizeof( *to->nodes ) );
	Com_Memcpy( to->leafCluster, from->leafCluster, from->numLeafs * sizeof( *to->leafCluster ) );
	if ( from->vis ) {
		to->vis = malloc( from->numClusters * from->clusterBytes );
		Com_Memcpy( to->vis, from->vis, from->numClusters * from->clusterBytes );
	}
}


// the faces of geom of at least minArea after level's; with no level->faces
// yet, only counted
static void IS_AddFaces( isLevel_t *level, const spGeometry_t *geom, float minArea, int model, int *numTris, int *numEdges, int *numClusters ) {
	int i, j, k;
	for ( i = 0; i < geom->numFaces; i++ ) {
		const spFace_t *f = &geom->faces[i];
		isFace_t *o;
		if ( f->area < minArea )
			continue;
		if ( !level->faces ) {
			level->numFaces++;
			*numTris += f->numTris;
			*numEdges += f->numEdges;
			*numClusters += f->numClusters;
			continue;
		}
		o = &level->faces[level->numFaces++];
		VectorCopy( f->normal, o->plane );
		o->plane[3] = f->dist;
		for ( k = 0; k < SND_BANDS; k++ )
			o->gain[k] = SP_MaterialReflection( f->material, k );
		VectorCopy( f->mins, o->mins );
		VectorCopy( f->maxs, o->maxs );
		PerpendicularVector( o->u, f->normal );
		CrossProduct( f->normal, o->u, o->v );
		o->geomFace = i;
		o->model = model;
		Vector4Copy( o->plane, o->lplane );
		VectorCopy( o->u, o->lu );
		VectorCopy( o->v, o->lv );
		VectorCopy( o->mins, o->lmins );
		VectorCopy( o->maxs, o->lmaxs );
		o->off = model != 0;		// until placed

		o->firstTri = *numTris;
		o->numTris = f->numTris;
		for ( j = 0; j < f->numTris; j++ ) {
			const int *t = geom->tris[geom->faceTris[f->firstTri + j]];
			for ( k = 0; k < 3; k++ ) {
				level->tris[*numTris][k * 2] = DotProduct( geom->verts[t[k]], o->u );
				level->tris[*numTris][k * 2 + 1] = DotProduct( geom->verts[t[k]], o->v );
			}
			( *numTris )++;
		}
		o->firstEdge = *numEdges;
		o->numEdges = f->numEdges;
		for ( j = 0; j < f->numEdges; j++ ) {
			const vec3_t *e = geom->faceEdges[f->firstEdge + j];
			level->edges[*numEdges][0] = DotProduct( e[0], o->u );
			level->edges[*numEdges][1] = DotProduct( e[0], o->v );
			level->edges[*numEdges][2] = DotProduct( e[1], o->u );
			level->edges[*numEdges][3] = DotProduct( e[1], o->v );
			( *numEdges )++;
		}
		o->firstCluster = *numClusters;
		o->numClusters = f->numClusters;
		for ( j = 0; j < f->numClusters; j++ )
			level->clusters[( *numClusters )++] = geom->faceClusters[f->firstCluster + j];
	}
}


isLevel_t *IS_BuildLevel( const spGeometry_t *geom, float minArea ) {
	isLevel_t *level;
	int numTris = 0, numEdges = 0, numClusters = 0, pass, m, moverVerts = 0, moverTris;

	if ( !geom || !geom->numFaces )
		return NULL;
	level = calloc( 1, sizeof( *level ) );
	// counted, then copied: the world's faces, then each model's
	for ( pass = 0; pass < 2; pass++ ) {
		if ( pass ) {
			level->faces = calloc( MAX( level->numFaces, 1 ), sizeof( *level->faces ) );
			level->tris = malloc( MAX( numTris, 1 ) * sizeof( *level->tris ) );
			level->edges = malloc( MAX( numEdges, 1 ) * sizeof( *level->edges ) );
			level->clusters = malloc( MAX( numClusters, 1 ) * sizeof( *level->clusters ) );
			level->numFaces = numTris = numEdges = numClusters = 0;
		}
		IS_AddFaces( level, geom, minArea, 0, &numTris, &numEdges, &numClusters );
		level->numWorldFaces = level->numFaces;
		for ( m = 1; m < geom->numModels; m++ ) {
			if ( geom->models[m] )
				IS_AddFaces( level, geom->models[m], minArea, m, &numTris, &numEdges, &numClusters );
		}
	}
	IS_CopyVis( &level->vis, &geom->vis );
	{
		const int start = Sys_Milliseconds();
		level->bvh = BVH_Build( (const vec3_t *)geom->verts, (const int (*)[3])geom->tris, geom->numTris );
		level->numTris = geom->numTris;
		level->buildMs = Sys_Milliseconds() - start;
	}
	moverTris = SP_ModelTris( geom, &moverVerts );
	if ( moverTris ) {
		level->models = SP_CopyModels( geom );
		level->placedVerts = malloc( moverVerts * sizeof( *level->placedVerts ) );
		level->placedTris = malloc( moverTris * sizeof( *level->placedTris ) );
		for ( m = 1; m < geom->numModels; m++ )
			level->numMovers += geom->models[m] != NULL;
	}
	Com_sprintf( level->desc, sizeof( level->desc ), "%i of %i faces reflect, %i triangles in a hierarchy of %i nodes (depth %i, built in %i ms), %s; "
		"%i inline models with %i faces that reflect and %i triangles",
		level->numWorldFaces, geom->numFaces, level->numTris, BVH_NumNodes( level->bvh ), BVH_Depth( level->bvh ), level->buildMs,
		level->vis.vis ? va( "%i visibility clusters", level->vis.numClusters ) : "no visibility data",
		level->numMovers, level->numFaces - level->numWorldFaces, moverTris );
	return level;
}


void IS_FreeLevel( isLevel_t **level ) {
	isLevel_t *l = *level;
	if ( !l )
		return;
	free( l->faces );
	free( l->tris );
	free( l->edges );
	free( l->clusters );
	SP_FreeVis( &l->vis );
	BVH_Free( &l->bvh );
	BVH_Free( &l->moverBvh );
	SP_FreeGeometry( l->models );
	free( l->placedVerts );
	free( l->placedTris );
	free( l );
	*level = NULL;
}


int IS_NumReflectors( const isLevel_t *level ) {
	return level ? level->numFaces : 0;
}


const char *IS_DescribeLevel( const isLevel_t *level ) {
	return level ? level->desc : "no level";
}


// =======================================================================
// Paths
// =======================================================================

static ID_INLINE void IS_Mirror( const float *plane, const vec3_t p, vec3_t out ) {
	const float d = 2.0f * ( DotProduct( plane, p ) - plane[3] );
	out[0] = p[0] - d * plane[0];
	out[1] = p[1] - d * plane[1];
	out[2] = p[2] - d * plane[2];
}


void IS_PathImage( const isPath_t *path, const vec3_t source, vec3_t image ) {
	int k;
	VectorCopy( source, image );
	for ( k = 0; k < path->order; k++ )
		IS_Mirror( path->plane[k], image, image );
}


void IS_PathPlace( isPath_t *path, const spPose_t *const *byModel ) {
	int k;
	for ( k = 0; k < path->order; k++ ) {
		const spPose_t *p;
		if ( !path->model[k] || !( p = byModel[path->model[k]] ) )
			continue;
		SP_PoseDir( p, path->local[k], path->plane[k] );
		path->plane[k][3] = path->local[k][3] + DotProduct( path->plane[k], p->origin );
	}
}


// a mover's face where p puts it
static void IS_PlaceFace( isFace_t *f, const spPose_t *p ) {
	int i;
	SP_PoseDir( p, f->lplane, f->plane );
	f->plane[3] = f->lplane[3] + DotProduct( f->plane, p->origin );
	SP_PoseDir( p, f->lu, f->u );
	SP_PoseDir( p, f->lv, f->v );
	f->uo = DotProduct( p->origin, f->u );
	f->vo = DotProduct( p->origin, f->v );
	ClearBounds( f->mins, f->maxs );
	for ( i = 0; i < 8; i++ ) {
		vec3_t c;
		c[0] = ( i & 1 ) ? f->lmaxs[0] : f->lmins[0];
		c[1] = ( i & 2 ) ? f->lmaxs[1] : f->lmins[1];
		c[2] = ( i & 4 ) ? f->lmaxs[2] : f->lmins[2];
		SP_PosePoint( p, c, c );
		AddPointToBounds( c, f->mins, f->maxs );
	}
	f->off = qfalse;
}


void IS_PlaceMovers( isLevel_t *level, const spPoseSet_t *poses, isPlaced_t *placed ) {
	const spPose_t *byModel[SP_MAX_MODELS];
	qboolean moved = qfalse;
	int i, m;

	if ( !level->models ) {
		if ( placed )
			Com_Memset( placed, 0, sizeof( *placed ) );
		return;
	}
	Com_Memset( (void *)byModel, 0, sizeof( byModel ) );
	if ( poses && poses->numModels != level->models->numModels )
		poses = NULL;		// of another level: none placed
	for ( i = 0; poses && i < poses->num; i++ ) {
		const spPose_t *p = &poses->pose[i];
		if ( p->model > 0 && p->model < level->models->numModels && level->models->models[p->model] && !byModel[p->model] )
			byModel[p->model] = p;
	}
	// moved: a model placed, taken away, or placed elsewhere
	for ( m = 1; m < level->models->numModels; m++ ) {
		const spPose_t *p = byModel[m];
		if ( !p != !level->posed[m] || ( p && memcmp( p, &level->pose[m], sizeof( *p ) ) ) )
			moved = qtrue;
		level->posed[m] = p != NULL;
		if ( p )
			level->pose[m] = *p;
	}
	if ( !moved ) {
		level->placed.moved = qfalse;
		if ( placed )
			*placed = level->placed;
		return;
	}
	Com_Memset( &level->placed, 0, sizeof( level->placed ) );
	level->placed.moved = qtrue;
	for ( i = level->numWorldFaces; i < level->numFaces; i++ ) {
		isFace_t *f = &level->faces[i];
		if ( byModel[f->model] ) {
			IS_PlaceFace( f, byModel[f->model] );
			level->placed.faces++;
		} else {
			f->off = qtrue;
		}
	}
	for ( m = 1; m < level->models->numModels; m++ )
		level->placed.movers += byModel[m] != NULL;
	BVH_Free( &level->moverBvh );
	level->placed.tris = SP_PlaceModels( level->models, poses, level->placedVerts, level->placedTris, NULL );
	if ( level->placed.tris )
		level->moverBvh = BVH_Build( (const vec3_t *)level->placedVerts, (const int (*)[3])level->placedTris, level->placed.tris );
	if ( placed )
		*placed = level->placed;
}


// whether the leg from a to b is blocked: by the world, or by a mover
static qboolean IS_Blocked( const isLevel_t *level, const vec3_t a, const vec3_t b ) {
	return BVH_Blocked( level->bvh, a, b, IS_LEG_MARGIN ) || ( level->moverBvh && BVH_Blocked( level->moverBvh, a, b, IS_LEG_MARGIN ) );
}


float IS_DistanceGain( float units ) {
	const float metres = units / IS_UNITS_PER_METRE;
	return metres > 1.0f ? 1.0f / metres : 1.0f;
}


// square of the distance from (x, y) to the segment e
static float IS_SegmentDistSq( const float *e, float x, float y ) {
	const float dx = e[2] - e[0], dy = e[3] - e[1];
	const float len = dx * dx + dy * dy;
	float t = 0.0f, ex, ey;
	if ( len > 0.0f ) {
		t = ( ( x - e[0] ) * dx + ( y - e[1] ) * dy ) / len;
		if ( t < 0.0f ) t = 0.0f;
		else if ( t > 1.0f ) t = 1.0f;
	}
	ex = e[0] + t * dx - x;
	ey = e[1] + t * dy - y;
	return ex * ex + ey * ey;
}


static qboolean IS_InTriangle( const float *t, float x, float y ) {
	const float d0 = ( t[2] - t[0] ) * ( y - t[1] ) - ( t[3] - t[1] ) * ( x - t[0] );
	const float d1 = ( t[4] - t[2] ) * ( y - t[3] ) - ( t[5] - t[3] ) * ( x - t[2] );
	const float d2 = ( t[0] - t[4] ) * ( y - t[5] ) - ( t[1] - t[5] ) * ( x - t[4] );
	return ( d0 >= 0.0f && d1 >= 0.0f && d2 >= 0.0f ) || ( d0 <= 0.0f && d1 <= 0.0f && d2 <= 0.0f );
}


/*
================
IS_InFace

Whether p (on the face's plane) lies inside the face grown by margin, or
shrunk by -margin when margin is negative: inside and at least -margin from
its outline, or inside or within margin of it.
================
*/
static qboolean IS_InFace( const isLevel_t *level, const isFace_t *f, const vec3_t p, float margin ) {
	const float m = fabsf( margin );
	float x, y, best;
	qboolean inside = qfalse;
	int i;

	for ( i = 0; i < 3; i++ )
		if ( p[i] < f->mins[i] - m - 1.0f || p[i] > f->maxs[i] + m + 1.0f )
			return qfalse;
	x = DotProduct( p, f->u ) - f->uo;
	y = DotProduct( p, f->v ) - f->vo;
	for ( i = 0; i < f->numTris && !inside; i++ )
		inside = IS_InTriangle( level->tris[f->firstTri + i], x, y );
	if ( margin == 0.0f || ( margin < 0.0f && !inside ) || ( margin > 0.0f && inside ) )
		return inside;
	best = m * m;
	for ( i = 0; i < f->numEdges; i++ ) {
		if ( IS_SegmentDistSq( level->edges[f->firstEdge + i], x, y ) < best )
			return margin > 0.0f;		// near the outline: in the grown face, not in the shrunk one
	}
	return margin < 0.0f;
}


// p within the face's bounds grown by m: IS_InFace's first test
static ID_INLINE qboolean IS_InBox( const isFace_t *f, const vec3_t p, float m ) {
	return p[0] >= f->mins[0] - m && p[0] <= f->maxs[0] + m && p[1] >= f->mins[1] - m && p[1] <= f->maxs[1] + m
		&& p[2] >= f->mins[2] - m && p[2] <= f->maxs[2] + m;
}


qboolean IS_TracePath( const isLevel_t *level, const int *faces, int order, const vec3_t source, const vec3_t listener,
	float margin, isPath_t *path, vec3_t *points ) {
	vec3_t images[IS_MAX_ORDER + 1], q;
	int k, b;

	if ( order < 1 || order > IS_MAX_ORDER )
		return qfalse;
	path->order = order;
	for ( b = 0; b < SND_BANDS; b++ )
		path->gain[b] = 1.0f;
	VectorCopy( source, images[0] );
	for ( k = 0; k < order; k++ ) {
		const isFace_t *f = &level->faces[faces[k]];
		if ( f->off )
			return qfalse;		// a mover not placed
		path->face[k] = faces[k];
		Vector4Copy( f->plane, path->plane[k] );
		path->model[k] = f->model;
		Vector4Copy( f->lplane, path->local[k] );
		for ( b = 0; b < SND_BANDS; b++ )
			path->gain[b] *= f->gain[b];
		IS_Mirror( f->plane, images[k], images[k + 1] );
	}

	// back from the listener: towards each image in turn, through its face
	VectorCopy( listener, q );
	for ( k = order - 1; k >= 0; k-- ) {
		const isFace_t *f = &level->faces[faces[k]];
		const float dq = DotProduct( f->plane, q ) - f->plane[3];
		const float di = DotProduct( f->plane, images[k + 1] ) - f->plane[3];
		vec3_t p;
		float t;
		if ( dq <= 0.0f || di >= 0.0f )
			return qfalse;		// behind the face, or the image in front: no reflection off its front
		t = dq / ( dq - di );
		p[0] = q[0] + t * ( images[k + 1][0] - q[0] );
		p[1] = q[1] + t * ( images[k + 1][1] - q[1] );
		p[2] = q[2] + t * ( images[k + 1][2] - q[2] );
		if ( !IS_InFace( level, f, p, margin ) )
			return qfalse;
		if ( points )
			VectorCopy( p, points[k] );
		VectorCopy( p, q );
	}
	// the source must be in front of the first face (its image behind it, tested above)
	return qtrue;
}


// =======================================================================
// Validity
// =======================================================================

void IS_BeginQuery( const isLevel_t *level, isQuery_t *query, const vec3_t listener, qboolean vis ) {
	int i, k;

	if ( query->numSeen < level->numFaces ) {
		const int n = MAX( level->numFaces, 1 );
		free( query->seen );
		free( query->last );
		free( query->lastImage );
		free( query->first );
		free( query->firstImage );
		query->seen = malloc( n );
		query->last = malloc( n * sizeof( query->last[0] ) );
		query->lastImage = malloc( n * sizeof( query->lastImage[0] ) );
		query->first = malloc( n * sizeof( query->first[0] ) );
		query->firstImage = malloc( n * sizeof( query->firstImage[0] ) );
		query->numSeen = level->numFaces;
	}
	VectorCopy( listener, query->listener );
	query->cluster = vis ? SP_PointCluster( &level->vis, listener ) : -1;
	query->numLast = 0;
	for ( i = 0; i < level->numFaces; i++ ) {
		const isFace_t *f = &level->faces[i];
		query->seen[i] = !f->off && ( query->cluster < 0 || !level->vis.vis || !f->numClusters );
		for ( k = 0; k < f->numClusters && !query->seen[i]; k++ )
			query->seen[i] = SP_ClusterSees( &level->vis, query->cluster, level->clusters[f->firstCluster + k] );
		if ( query->seen[i] && DotProduct( f->plane, listener ) - f->plane[3] > 0.0f ) {
			query->last[query->numLast] = i;
			IS_Mirror( f->plane, listener, query->lastImage[query->numLast] );
			query->numLast++;
		}
	}
}


void IS_FreeQuery( isQuery_t *query ) {
	free( query->seen );
	free( query->last );
	free( query->lastImage );
	free( query->first );
	free( query->firstImage );
	Com_Memset( query, 0, sizeof( *query ) );
}


// whether a path over these faces was valid at the last update
static qboolean IS_WasValid( const isValid_t *valid, const int *faces, int order ) {
	int i, k;
	for ( i = 0; i < valid->numPaths; i++ ) {
		const isPath_t *p = &valid->paths[i];
		if ( p->order != order )
			continue;
		for ( k = 0; k < order && p->face[k] == faces[k]; k++ )
			;
		if ( k == order )
			return qtrue;
	}
	return qfalse;
}


// keeps path among out's strongest maxPaths, in order (s: its strength)
static void IS_Keep( isValid_t *out, float *strength, int maxPaths, const isPath_t *path, float s, isCounts_t *c ) {
	int k;
	for ( k = out->numPaths; k > 0 && strength[k - 1] < s; k-- )
		;
	if ( k >= maxPaths ) {
		c->dropped++;
		return;
	}
	if ( out->numPaths == maxPaths )
		c->dropped++;
	else
		out->numPaths++;
	memmove( &out->paths[k + 1], &out->paths[k], ( out->numPaths - 1 - k ) * sizeof( out->paths[0] ) );
	memmove( &strength[k + 1], &strength[k], ( out->numPaths - 1 - k ) * sizeof( strength[0] ) );
	out->paths[k] = *path;
	strength[k] = s;
}


// whether the source's cluster (-1: no vis) may see the face
static qboolean IS_SourceSees( const isLevel_t *level, int sourceCluster, const isFace_t *f ) {
	int k;
	if ( sourceCluster < 0 || !f->numClusters )
		return qtrue;
	for ( k = 0; k < f->numClusters; k++ )
		if ( SP_ClusterSees( &level->vis, sourceCluster, level->clusters[f->firstCluster + k] ) )
			return qtrue;
	return qfalse;
}


// the path over faces f1 then f2, if valid: into out among the strongest
static void IS_TryPair( const isLevel_t *level, const isQuery_t *query, const isSettings_t *settings, int f1, int f2,
	const vec3_t source, float window, const isValid_t *valid, isValid_t *out, float *strength, int maxPaths, isCounts_t *c ) {
	const int faces[2] = { f1, f2 };
	isPath_t path;
	vec3_t points[2], image;
	float len;

	if ( !IS_TracePath( level, faces, 2, source, query->listener, IS_WasValid( valid, faces, 2 ) ? settings->edge : -settings->edge,
		&path, points ) )
		return;
	IS_PathImage( &path, source, image );
	len = Distance( image, query->listener );
	if ( len > window )
		return;
	c->inside++;
	c->legs++;
	if ( IS_Blocked( level, source, points[0] ) )
		return;
	c->legs++;
	if ( IS_Blocked( level, points[0], points[1] ) )
		return;
	c->legs++;
	if ( IS_Blocked( level, points[1], query->listener ) )
		return;
	c->valid++;
	IS_Keep( out, strength, maxPaths, &path, path.gain[1] * IS_DistanceGain( len ), c );
}


/*
================
IS_Validate

The source's paths of order 1 over the reflectors that pass the pruning:
the source and the listener in front of the face, the face in a cluster
both of theirs may see, and the path within the window. A path is valid
when its reflection point lies inside the face (shrunk by the edge margin,
grown by it for a path valid at the last update) and both legs are clear.

With settings->order 2, also the paths over two faces (#154), from pairs:
a first face the source is in front of, in a cluster the source's may see,
whose image is within the window of the listener (a path over it and any
other is at least that long); and a last face the listener is in front of,
seen from the listener's cluster, across which the listener's image is
within the window of the source (likewise). The first image must be in
front of the last face, the second within the window, and the reflection
point off the last face within its bounds, before the path is traced back
and its three legs tested.

The pairs cost far more than the faces, so only with search are they
searched; without it, the paths of order 2 valid at the last update are
checked again, and none new is found.

The strongest maxPaths of either order are kept (by their mid band at
their length).
================
*/
void IS_Validate( const isLevel_t *level, const isQuery_t *query, const isSettings_t *settings, const vec3_t source,
	qboolean search, isValid_t *valid, isCounts_t *counts ) {
	isValid_t out;
	float strength[IS_MAX_PATHS];
	const float direct = Distance( source, query->listener );
	const float window = settings->window + ( settings->fromEmission ? 0.0f : direct );
	const int maxPaths = MIN( MAX( settings->maxPaths, 0 ), IS_MAX_PATHS );
	const qboolean second = settings->order >= 2 && query->first;
	isCounts_t c;
	int sourceCluster, numFirst = 0, i;

	Com_Memset( &c, 0, sizeof( c ) );
	c.sources = 1;
	out.numPaths = 0;
	sourceCluster = ( settings->vis && level->vis.vis ) ? SP_PointCluster( &level->vis, source ) : -1;
	for ( i = 0; i < level->numFaces; i++ ) {
		const isFace_t *f = &level->faces[i];
		const float ds = DotProduct( f->plane, source ) - f->plane[3];
		const float dl = DotProduct( f->plane, query->listener ) - f->plane[3];
		const qboolean last = dl > 0.0f && query->seen[i];
		isPath_t path;
		vec3_t image, point;
		float len;

		if ( ds <= 0.0f || ( !last && !second ) || f->off )
			continue;
		// the image is 2 ds behind the face; the path is as long as it is far from the listener
		VectorMA( source, -2.0f * ds, f->plane, image );
		len = Distance( image, query->listener );
		if ( len > window )
			continue;
		if ( !IS_SourceSees( level, sourceCluster, f ) )
			continue;
		if ( second ) {
			query->first[numFirst] = i;
			VectorCopy( image, query->firstImage[numFirst] );
			numFirst++;
		}
		if ( !last )
			continue;
		c.candidates++;

		if ( !IS_TracePath( level, &i, 1, source, query->listener, IS_WasValid( valid, &i, 1 ) ? settings->edge : -settings->edge,
			&path, &point ) )
			continue;
		c.inside++;
		c.legs++;
		if ( IS_Blocked( level, source, point ) )
			continue;
		c.legs++;
		if ( IS_Blocked( level, point, query->listener ) )
			continue;
		c.valid++;
		IS_Keep( &out, strength, maxPaths, &path, path.gain[1] * IS_DistanceGain( len ), &c );
	}

	if ( second && search ) {
		const float window2 = window * window;
		const float m = settings->edge + 1.0f;
		int a, b;
		for ( b = 0; b < query->numLast; b++ ) {
			const int j = query->last[b];
			const isFace_t *f2 = &level->faces[j];
			const float *listener2 = query->lastImage[b];
			const float dl = DotProduct( f2->plane, query->listener ) - f2->plane[3];
			if ( DistanceSquared( listener2, source ) > window2 )
				continue;
			for ( a = 0; a < numFirst; a++ ) {
				const float *image1 = query->firstImage[a];
				const float di = DotProduct( f2->plane, image1 ) - f2->plane[3];
				const isFace_t *f1;
				vec3_t p, q;
				float t, dp;
				// the first image in front of the last face, to be mirrored behind
				// it, and the path (as long as the first image is far from the
				// listener's across the last face) within the window
				if ( di <= 0.0f || query->first[a] == j || DistanceSquared( image1, listener2 ) > window2 )
					continue;
				// the reflection point off the last face, on the line from the
				// listener's image to the first image, within its bounds
				t = dl / ( dl + di );
				p[0] = listener2[0] + t * ( image1[0] - listener2[0] );
				p[1] = listener2[1] + t * ( image1[1] - listener2[1] );
				p[2] = listener2[2] + t * ( image1[2] - listener2[2] );
				if ( !IS_InBox( f2, p, m ) )
					continue;
				// and the one off the first face, from there towards the first image
				f1 = &level->faces[query->first[a]];
				dp = DotProduct( f1->plane, p ) - f1->plane[3];
				if ( dp <= 0.0f )
					continue;		// the last reflection is behind the first face
				t = dp / ( dp - ( DotProduct( f1->plane, image1 ) - f1->plane[3] ) );
				q[0] = p[0] + t * ( image1[0] - p[0] );
				q[1] = p[1] + t * ( image1[1] - p[1] );
				q[2] = p[2] + t * ( image1[2] - p[2] );
				if ( !IS_InBox( f1, q, m ) )
					continue;
				c.pairs++;
				IS_TryPair( level, query, settings, query->first[a], j, source, window, valid, &out, strength, maxPaths, &c );
			}
		}
	} else if ( second ) {
		// between searches: the paths of order 2 valid at the last update, checked again
		for ( i = 0; i < valid->numPaths; i++ ) {
			const isPath_t *p = &valid->paths[i];
			const isFace_t *f2;
			if ( p->order != 2 )
				continue;
			// as in the search: the last face seen from the listener, the first from the source
			f2 = &level->faces[p->face[1]];
			if ( DotProduct( f2->plane, query->listener ) - f2->plane[3] <= 0.0f || !query->seen[p->face[1]]
				|| !IS_SourceSees( level, sourceCluster, &level->faces[p->face[0]] ) )
				continue;
			c.pairs++;
			IS_TryPair( level, query, settings, p->face[0], p->face[1], source, window, valid, &out, strength, maxPaths, &c );
		}
	}

	*valid = out;
	for ( i = 0; i < out.numPaths; i++ )
		c.moverPaths += out.paths[i].model[0] || ( out.paths[i].order > 1 && out.paths[i].model[1] );
	if ( counts ) {
		counts->sources += c.sources;
		counts->candidates += c.candidates;
		counts->pairs += c.pairs;
		counts->inside += c.inside;
		counts->legs += c.legs;
		counts->valid += c.valid;
		counts->dropped += c.dropped;
		counts->moverPaths += c.moverPaths;
	}
}


// =======================================================================
// s_imageSourceTest box
// =======================================================================

/*
================
IS_BoxTest

A room [0, size] built of 12 triangles facing in, each wall of another
material, so every reflection's gain is checked against its wall. The
faces must come out as the six walls. Every valid path of orders 1 and 2
must be one of Allen and Berkley's images and every image one of the
paths, with the same delay (path length less the direct path's, over the
speed of sound) and gain per band (the walls' reflections times the
distance law), computed here in double.
================
*/
qboolean IS_BoxTest( const vec3_t size, const vec3_t source, const vec3_t listener, int rate ) {
	// walls x = 0, x = size, y = 0, y = size, z = 0, z = size
	static const int wallMaterial[6] = { SP_MAT_STONE, SP_MAT_METAL, SP_MAT_WOOD, SP_MAT_GLASS, SP_MAT_TILE, SP_MAT_FABRIC };
	// corners: bit 0 x, bit 1 y, bit 2 z; each wall's four in order round it
	static const int wallCorners[6][4] = {
		{ 0, 4, 6, 2 }, { 1, 3, 7, 5 },		// x = 0, x = size
		{ 0, 1, 5, 4 }, { 2, 6, 7, 3 },		// y
		{ 0, 2, 3, 1 }, { 4, 5, 7, 6 },		// z
	};
	spGeometry_t geom;
	vec3_t verts[8];
	int tris[12][3], materials[12], surfaces[12];
	isLevel_t *level;
	isPath_t path;
	double direct, maxDelayErr = 0.0, maxDelayRel = 0.0, maxGainErr = 0.0;
	int found[IS_MAX_ORDER + 1], expected[IS_MAX_ORDER + 1], unmatched = 0;
	struct {
		vec3_t		image;
		double		delay;
		double		gain[SND_BANDS];
		int			order;
		int			face[IS_MAX_ORDER];
		qboolean	matched;
	} ours[64];
	int numOurs = 0, i, j, k, b, order;
	qboolean ok;

	for ( i = 0; i < 3; i++ ) {
		if ( size[i] <= 0.0f || source[i] <= 0.0f || source[i] >= size[i] || listener[i] <= 0.0f || listener[i] >= size[i] ) {
			Com_Printf( "s_imageSourceTest box: the source and listener must be inside the room\n" );
			return qfalse;
		}
	}
	for ( i = 0; i < 8; i++ )
		VectorSet( verts[i], ( i & 1 ) ? size[0] : 0.0f, ( i & 2 ) ? size[1] : 0.0f, ( i & 4 ) ? size[2] : 0.0f );
	for ( i = 0; i < 6; i++ ) {
		for ( k = 0; k < 2; k++ ) {
			tris[i * 2 + k][0] = wallCorners[i][0];
			tris[i * 2 + k][1] = wallCorners[i][1 + k];
			tris[i * 2 + k][2] = wallCorners[i][2 + k];
			materials[i * 2 + k] = wallMaterial[i];
			surfaces[i * 2 + k] = i;
		}
	}
	// wound to face into the room
	for ( i = 0; i < 12; i++ ) {
		vec3_t e1, e2, n, in;
		VectorSubtract( verts[tris[i][1]], verts[tris[i][0]], e1 );
		VectorSubtract( verts[tris[i][2]], verts[tris[i][0]], e2 );
		CrossProduct( e1, e2, n );
		VectorScale( size, 0.5f, in );
		VectorSubtract( in, verts[tris[i][0]], in );
		if ( DotProduct( n, in ) < 0.0f ) {
			k = tris[i][1];
			tris[i][1] = tris[i][2];
			tris[i][2] = k;
		}
	}
	Com_Memset( &geom, 0, sizeof( geom ) );
	geom.verts = verts;
	geom.numVerts = 8;
	geom.tris = tris;
	geom.materials = materials;
	geom.triSurface = surfaces;
	geom.numTris = 12;
	SP_BuildFaces( &geom );
	level = IS_BuildLevel( &geom, 0.0f );
	if ( !level ) {
		Com_Printf( "imagesourcetest box: no faces\n" );
		return qfalse;
	}

	// our paths, over every sequence of faces
	direct = sqrt( (double)DistanceSquared( source, listener ) );
	Com_Memset( found, 0, sizeof( found ) );
	for ( order = 1; order <= IS_MAX_ORDER; order++ ) {
		int seq[IS_MAX_ORDER];
		const int combos = order == 1 ? level->numFaces : level->numFaces * level->numFaces;
		for ( i = 0; i < combos; i++ ) {
			vec3_t image;
			float len;
			seq[0] = i % level->numFaces;
			seq[1] = i / level->numFaces;
			if ( order == 2 && seq[0] == seq[1] )
				continue;
			if ( !IS_TracePath( level, seq, order, source, listener, 0.0f, &path, NULL ) )
				continue;
			found[order]++;
			if ( numOurs == ARRAY_LEN( ours ) )
				continue;
			IS_PathImage( &path, source, image );
			len = Distance( image, listener );
			VectorCopy( image, ours[numOurs].image );
			ours[numOurs].delay = ( len - (float)direct ) / IS_SPEED * rate;
			for ( b = 0; b < SND_BANDS; b++ )
				ours[numOurs].gain[b] = path.gain[b] * IS_DistanceGain( len );
			ours[numOurs].order = order;
			ours[numOurs].face[0] = seq[0];
			ours[numOurs].face[1] = order == 2 ? seq[1] : -1;
			ours[numOurs].matched = qfalse;
			numOurs++;
		}
	}

	// Allen and Berkley: image coordinate (1 - 2 q) s + 2 n L on each axis,
	// |2 n - q| reflections, |n - q| off the wall at 0 and |n| off the wall at L
	Com_Memset( expected, 0, sizeof( expected ) );
	for ( i = 0; i < 8 * 27; i++ ) {
		const int q[3] = { i & 1, ( i >> 1 ) & 1, ( i >> 2 ) & 1 };
		const int n[3] = { ( i >> 3 ) % 3 - 1, ( i >> 3 ) / 3 % 3 - 1, ( i >> 3 ) / 9 - 1 };
		double image[3], gain[SND_BANDS], dist = 0.0, best = 1e30;
		int match = -1;
		order = 0;
		for ( k = 0; k < 3; k++ ) {
			order += abs( 2 * n[k] - q[k] );
			image[k] = ( q[k] ? -(double)source[k] : (double)source[k] ) + 2.0 * n[k] * size[k];
			dist += ( image[k] - listener[k] ) * ( image[k] - listener[k] );
		}
		if ( order < 1 || order > IS_MAX_ORDER )
			continue;
		expected[order]++;
		dist = sqrt( dist );
		for ( b = 0; b < SND_BANDS; b++ ) {
			gain[b] = dist > IS_UNITS_PER_METRE ? IS_UNITS_PER_METRE / dist : 1.0;
			for ( k = 0; k < 3; k++ ) {
				const spAcoustics_t *m0 = &spg_acoustics[wallMaterial[k * 2]], *m1 = &spg_acoustics[wallMaterial[k * 2 + 1]];
				const double r0 = sqrt( ( 1.0 - m0->absorption[b] ) * ( 1.0 - m0->scattering ) );
				const double r1 = sqrt( ( 1.0 - m1->absorption[b] ) * ( 1.0 - m1->scattering ) );
				gain[b] *= pow( r0, abs( n[k] - q[k] ) ) * pow( r1, abs( n[k] ) );
			}
		}
		for ( j = 0; j < numOurs; j++ ) {
			double d = 0.0;
			for ( k = 0; k < 3; k++ )
				d += ( ours[j].image[k] - image[k] ) * ( ours[j].image[k] - image[k] );
			if ( d < best ) {
				best = d;
				match = j;
			}
		}
		if ( match < 0 || best > 0.01 * 0.01 || ours[match].matched || ours[match].order != order ) {
			unmatched++;
			continue;
		}
		ours[match].matched = qtrue;
		maxDelayErr = MAX( maxDelayErr, fabs( ours[match].delay - ( dist - direct ) / IS_SPEED * rate ) );
		maxDelayRel = MAX( maxDelayRel, fabs( ours[match].delay - ( dist - direct ) / IS_SPEED * rate ) / ( dist / IS_SPEED * rate ) );
		for ( b = 0; b < SND_BANDS; b++ )
			maxGainErr = MAX( maxGainErr, fabs( ours[match].gain[b] - gain[b] ) / gain[b] );
	}
	for ( j = 0; j < numOurs; j++ )
		if ( !ours[j].matched )
			unmatched++;

	ok = level->numFaces == 6 && !unmatched && found[1] == expected[1] && found[2] == expected[2];
	Com_Printf( "imagesourcetest box: %i faces; order 1: %i paths, %i images of Allen and Berkley; order 2: %i paths, %i images; "
		"%i unmatched; largest delay difference %.3g samples (%.3g of the path's), largest gain difference %.3g (relative)\n",
		level->numFaces, found[1], expected[1], found[2], expected[2], unmatched, maxDelayErr, maxDelayRel, maxGainErr );

	{
		// IS_Validate at order 2, with its pruning, legs and the strongest
		// IS_MAX_PATHS kept, must find the strongest of the paths above
		isSettings_t settings;
		isQuery_t query;
		isValid_t valid;
		isValid_t again;
		int kept = 0, theirs = 0, missed = 0, still = 0;
		isCounts_t counts;
		Com_Memset( &settings, 0, sizeof( settings ) );
		settings.order = 2;
		settings.window = 1e9f;
		settings.fromEmission = qtrue;
		settings.maxPaths = IS_MAX_PATHS;
		Com_Memset( &query, 0, sizeof( query ) );
		Com_Memset( &valid, 0, sizeof( valid ) );
		IS_BeginQuery( level, &query, listener, qfalse );
		Com_Memset( &counts, 0, sizeof( counts ) );
		IS_Validate( level, &query, &settings, source, qtrue, &valid, &counts );
		// and an update without the search keeps them all
		again = valid;
		IS_Validate( level, &query, &settings, source, qfalse, &again, NULL );
		IS_FreeQuery( &query );
		for ( i = 0; i < again.numPaths; i++ ) {
			for ( k = 0; k < valid.numPaths; k++ ) {
				if ( again.paths[i].order == valid.paths[k].order && !memcmp( again.paths[i].face, valid.paths[k].face, again.paths[i].order * sizeof( int ) ) ) {
					still++;
					break;
				}
			}
		}
		for ( j = 0; j < numOurs; j++ ) {
			qboolean in = qfalse;
			for ( i = 0; i < valid.numPaths && !in; i++ ) {
				const isPath_t *v = &valid.paths[i];
				in = v->order == ours[j].order && v->face[0] == ours[j].face[0] && ( v->order == 1 || v->face[1] == ours[j].face[1] );
			}
			theirs += in;
			// the paths left out may be no stronger than the weakest kept
			for ( i = 0; i < numOurs && !in; i++ ) {
				qboolean keptI = qfalse;
				for ( k = 0; k < valid.numPaths && !keptI; k++ ) {
					const isPath_t *v = &valid.paths[k];
					keptI = v->order == ours[i].order && v->face[0] == ours[i].face[0] && ( v->order == 1 || v->face[1] == ours[i].face[1] );
				}
				if ( keptI && ours[i].gain[1] < ours[j].gain[1] * ( 1.0 - 1e-6 ) ) {
					missed++;
					break;
				}
			}
		}
		kept = valid.numPaths;
		ok = ok && kept == MIN( numOurs, IS_MAX_PATHS ) && theirs == kept && !missed && still == kept && again.numPaths == kept && counts.valid == numOurs;
		Com_Printf( "imagesourcetest box: validation at order 2: %i paths kept of %i, %i of them the search's, %i stronger left out; "
			"without the search %i kept, %i of them the same; %i valid before the limit\n", kept, numOurs, theirs, missed, again.numPaths, still,
			counts.valid );
	}
	IS_FreeLevel( &level );
	free( geom.faces );
	free( geom.faceTris );
	free( geom.faceEdges );
	free( geom.faceClusters );
	return ok;
}


// =======================================================================
// s_imageSourceTest mover
// =======================================================================

// a box's 12 triangles from 8 corners at verts[base ..], wound to face out
// of it, or into it with inward
static void IS_TestBox( const vec3_t mins, const vec3_t maxs, qboolean inward, vec3_t *verts, int base, int (*tris)[3] ) {
	static const int faceCorners[6][4] = {
		{ 0, 4, 6, 2 }, { 1, 3, 7, 5 }, { 0, 1, 5, 4 }, { 2, 6, 7, 3 }, { 0, 2, 3, 1 }, { 4, 5, 7, 6 },
	};
	vec3_t centre;
	int i, k;
	for ( i = 0; i < 8; i++ )
		VectorSet( verts[base + i], ( i & 1 ) ? maxs[0] : mins[0], ( i & 2 ) ? maxs[1] : mins[1], ( i & 4 ) ? maxs[2] : mins[2] );
	VectorAdd( mins, maxs, centre );
	VectorScale( centre, 0.5f, centre );
	for ( i = 0; i < 12; i++ ) {
		vec3_t e1, e2, n, out;
		int *t = tris[i];
		t[0] = base + faceCorners[i / 2][0];
		t[1] = base + faceCorners[i / 2][1 + ( i & 1 )];
		t[2] = base + faceCorners[i / 2][2 + ( i & 1 )];
		VectorSubtract( verts[t[1]], verts[t[0]], e1 );
		VectorSubtract( verts[t[2]], verts[t[0]], e2 );
		CrossProduct( e1, e2, n );
		VectorSubtract( verts[t[0]], centre, out );
		if ( ( DotProduct( n, out ) < 0.0f ) != inward ) {
			k = t[1];
			t[1] = t[2];
			t[2] = k;
		}
	}
}


// a geometry of the triangles given, with its faces; each run of two triangles a surface of its own
static void IS_TestGeom( spGeometry_t *geom, vec3_t *verts, int numVerts, int (*tris)[3], int numTris, int *materials, int *surfaces ) {
	int i;
	Com_Memset( geom, 0, sizeof( *geom ) );
	for ( i = 0; i < numTris; i++ )
		surfaces[i] = i / 2;
	geom->verts = verts;
	geom->numVerts = numVerts;
	geom->tris = tris;
	geom->materials = materials;
	geom->triSurface = surfaces;
	geom->numTris = numTris;
	SP_BuildFaces( geom );
}


static void IS_TestGeomFree( spGeometry_t *geom ) {
	free( geom->faces );
	free( geom->faceTris );
	free( geom->faceEdges );
	free( geom->faceClusters );
}


// the source's valid paths up to order in level, the strongest IS_MAX_PATHS kept
static void IS_TestPaths( const isLevel_t *level, int order, const vec3_t source, const vec3_t listener, isValid_t *valid ) {
	isSettings_t settings;
	isQuery_t query;
	Com_Memset( &settings, 0, sizeof( settings ) );
	settings.order = order;
	settings.window = 1e9f;
	settings.fromEmission = qtrue;
	settings.edge = 0.0f;
	settings.maxPaths = IS_MAX_PATHS;
	Com_Memset( &query, 0, sizeof( query ) );
	valid->numPaths = 0;
	IS_BeginQuery( level, &query, listener, qfalse );
	IS_Validate( level, &query, &settings, source, qtrue, valid, NULL );
	IS_FreeQuery( &query );
}


/*
================
IS_MoverTest

A room 512 x 512 x 256 and a panel 8 x 128 x 128 (a door), in two levels:
the panel built in place as part of the world, and the panel as inline
model 1 in its own frame, placed by IS_PlaceMovers. At each pose (moved,
turned, tilted) the two must find the same paths at order 2, with the same
images and gains to float rounding: so the panel's faces reflect where it
is, and its triangles block the legs. The room's path off the far wall
must be blocked by the panel, and a path off the panel found. A path's
planes placed anew on the render side (IS_PathPlace) must be those the
next update finds there; a path off the panel must keep its faces as the
panel moves less than the edge (s_imageSourceEdge's hysteresis); and
without a pose the panel must be gone.
================
*/
qboolean IS_MoverTest( void ) {
	static const vec3_t room = { 512.0f, 512.0f, 256.0f };
	static const vec3_t panelMins = { -4.0f, -64.0f, -64.0f }, panelMaxs = { 4.0f, 64.0f, 64.0f };
	static const vec3_t source = { 100.0f, 240.0f, 120.0f }, listener = { 180.0f, 270.0f, 136.0f };
	static const float poses[][6] = {		// origin, then pitch, yaw, roll
		{ 300.0f, 256.0f, 128.0f, 0.0f, 0.0f, 0.0f },
		{ 330.0f, 250.0f, 120.0f, 0.0f, 0.0f, 0.0f },
		{ 300.0f, 256.0f, 128.0f, 0.0f, 30.0f, 0.0f },
		{ 310.0f, 260.0f, 128.0f, 15.0f, -20.0f, 5.0f },
	};
	vec3_t worldVerts[16], panelVerts[8], roomVerts[8];
	int worldTris[24][3], panelTris[12][3], roomTris[12][3];
	int worldMats[24], panelMats[12], roomMats[12], worldSurfs[24], panelSurfs[12], roomSurfs[12];
	spGeometry_t inPlace, roomGeom, panelGeom, *models[2];
	isLevel_t *moverLevel, *roomLevel;
	isValid_t roomAlone, absent;
	spPoseSet_t set;
	double worst = 0.0, worstGain = 0.0, worstPlane = 0.0;
	int p, i, j, k, unmatched = 0, offPanel = 0, blocked = 0, placedPlanes = 0, kept = 0, keptOf = 0, absentPanel = 0, nudged = 0, nudgedOf = 0;
	qboolean ok = qtrue;

	// the room, alone and as the movers' level's world
	IS_TestBox( vec3_origin, room, qtrue, roomVerts, 0, roomTris );
	for ( i = 0; i < 12; i++ )
		roomMats[i] = SP_MAT_STONE;
	IS_TestGeom( &roomGeom, roomVerts, 8, roomTris, 12, roomMats, roomSurfs );
	// the panel in its frame
	IS_TestBox( panelMins, panelMaxs, qfalse, panelVerts, 0, panelTris );
	for ( i = 0; i < 12; i++ )
		panelMats[i] = SP_MAT_WOOD;
	IS_TestGeom( &panelGeom, panelVerts, 8, panelTris, 12, panelMats, panelSurfs );
	models[0] = NULL;
	models[1] = &panelGeom;
	roomGeom.models = models;
	roomGeom.numModels = 2;
	moverLevel = IS_BuildLevel( &roomGeom, 0.0f );
	roomGeom.models = NULL;
	roomGeom.numModels = 0;
	roomLevel = IS_BuildLevel( &roomGeom, 0.0f );
	if ( !moverLevel || !roomLevel ) {
		Com_Printf( "imagesourcetest mover: no faces\n" );
		IS_FreeLevel( &moverLevel );
		IS_FreeLevel( &roomLevel );
		IS_TestGeomFree( &roomGeom );
		IS_TestGeomFree( &panelGeom );
		return qfalse;
	}
	IS_TestPaths( roomLevel, 1, source, listener, &roomAlone );

	for ( p = 0; p < (int)ARRAY_LEN( poses ); p++ ) {
		spPose_t *pose = &set.pose[0];
		isLevel_t *placedLevel;
		isValid_t a, b;
		isPlaced_t placed;
		int matched = 0, panelPaths = 0, roomBlocked = 0;
		double big = 0.0;

		set.numModels = 2;
		set.num = 1;
		pose->model = 1;
		VectorCopy( poses[p], pose->origin );
		AnglesToAxis( poses[p] + 3, pose->axis );

		// the panel built in place
		for ( i = 0; i < 8; i++ ) {
			VectorCopy( roomVerts[i], worldVerts[i] );
			SP_PosePoint( pose, panelVerts[i], worldVerts[8 + i] );
		}
		for ( i = 0; i < 12; i++ ) {
			for ( k = 0; k < 3; k++ ) {
				worldTris[i][k] = roomTris[i][k];
				worldTris[12 + i][k] = panelTris[i][k] + 8;
			}
			worldMats[i] = SP_MAT_STONE;
			worldMats[12 + i] = SP_MAT_WOOD;
		}
		IS_TestGeom( &inPlace, worldVerts, 16, worldTris, 24, worldMats, worldSurfs );
		placedLevel = IS_BuildLevel( &inPlace, 0.0f );
		IS_TestGeomFree( &inPlace );
		IS_PlaceMovers( moverLevel, &set, &placed );
		if ( !placedLevel || placed.movers != 1 || placed.faces != 6 || placed.tris != 12 ) {
			ok = qfalse;
			IS_FreeLevel( &placedLevel );
			continue;
		}
		IS_TestPaths( placedLevel, 2, source, listener, &a );
		IS_TestPaths( moverLevel, 2, source, listener, &b );
		IS_FreeLevel( &placedLevel );

		// the same paths: each of the mover's matched by image to one in place
		for ( i = 0; i < b.numPaths; i++ ) {
			vec3_t ib, ia;
			double best = 1e30;
			int match = -1;
			IS_PathImage( &b.paths[i], source, ib );
			for ( j = 0; j < a.numPaths; j++ ) {
				double d;
				if ( a.paths[j].order != b.paths[i].order )
					continue;
				IS_PathImage( &a.paths[j], source, ia );
				d = Distance( ia, ib );
				if ( d < best ) {
					best = d;
					match = j;
				}
			}
			if ( match < 0 || best > 0.05 ) {
				unmatched++;
				continue;
			}
			matched++;
			big = MAX( big, best );
			for ( k = 0; k < SND_BANDS; k++ )
				worstGain = MAX( worstGain, fabs( a.paths[match].gain[k] - b.paths[i].gain[k] ) / a.paths[match].gain[k] );
			panelPaths += b.paths[i].model[0] || ( b.paths[i].order > 1 && b.paths[i].model[1] );
		}
		unmatched += a.numPaths - matched;
		worst = MAX( worst, big );
		// the room's paths off one wall the panel blocks: those of the room alone gone at order 1 with it
		{
			isValid_t one;
			IS_TestPaths( moverLevel, 1, source, listener, &one );
			for ( i = 0; i < roomAlone.numPaths; i++ ) {
				for ( j = 0; j < one.numPaths; j++ ) {
					if ( one.paths[j].order == 1 && one.paths[j].face[0] == roomAlone.paths[i].face[0] )
						break;
				}
				roomBlocked += j == one.numPaths;
			}
		}
		offPanel += panelPaths;
		blocked += roomBlocked;
		Com_Printf( "imagesourcetest mover: pose %i (%g %g %g, angles %g %g %g): %i paths with the panel built in place, %i with it placed, %i matched, "
			"largest image difference %.3g units; %i off the panel, %i of the room's alone blocked\n", p,
			poses[p][0], poses[p][1], poses[p][2], poses[p][3], poses[p][4], poses[p][5], a.numPaths, b.numPaths, matched, big, panelPaths, roomBlocked );

		if ( p > 0 ) {
			// the render side's planes: the paths of the pose before placed by
			// this one, against those this one finds over the same faces
			isValid_t before;
			spPoseSet_t prev;
			const spPose_t *byModel[2];
			prev.numModels = 2;
			prev.num = 1;
			prev.pose[0].model = 1;
			VectorCopy( poses[p - 1], prev.pose[0].origin );
			AnglesToAxis( poses[p - 1] + 3, prev.pose[0].axis );
			IS_PlaceMovers( moverLevel, &prev, NULL );
			IS_TestPaths( moverLevel, 2, source, listener, &before );
			byModel[0] = NULL;
			byModel[1] = pose;
			for ( i = 0; i < before.numPaths; i++ ) {
				if ( !before.paths[i].model[0] && !( before.paths[i].order > 1 && before.paths[i].model[1] ) )
					continue;
				keptOf++;
				IS_PathPlace( &before.paths[i], byModel );
				for ( j = 0; j < b.numPaths; j++ ) {
					if ( b.paths[j].order == before.paths[i].order && !memcmp( b.paths[j].face, before.paths[i].face, b.paths[j].order * sizeof( int ) ) )
						break;
				}
				if ( j == b.numPaths )
					continue;		// not valid here
				kept++;
				for ( k = 0; k < before.paths[i].order; k++ ) {
					int c;
					for ( c = 0; c < 4; c++ )
						worstPlane = MAX( worstPlane, fabs( before.paths[i].plane[k][c] - b.paths[j].plane[k][c] ) );
					placedPlanes++;
				}
			}
		}
		ok = ok && matched == a.numPaths && matched == b.numPaths && panelPaths > 0 && ( p > 0 || roomBlocked > 0 );
	}

	{
		// a small move (2 units, inside the edge) keeps the paths off the panel, by their faces
		isValid_t v0, v1;
		set.num = 1;
		set.pose[0].model = 1;
		VectorCopy( poses[0], set.pose[0].origin );
		AnglesToAxis( poses[0] + 3, set.pose[0].axis );
		IS_PlaceMovers( moverLevel, &set, NULL );
		IS_TestPaths( moverLevel, 2, source, listener, &v0 );
		set.pose[0].origin[1] += 2.0f;
		IS_PlaceMovers( moverLevel, &set, NULL );
		v1 = v0;
		{
			isSettings_t settings;
			isQuery_t query;
			Com_Memset( &settings, 0, sizeof( settings ) );
			settings.order = 2;
			settings.window = 1e9f;
			settings.fromEmission = qtrue;
			settings.edge = 8.0f;
			settings.maxPaths = IS_MAX_PATHS;
			Com_Memset( &query, 0, sizeof( query ) );
			IS_BeginQuery( moverLevel, &query, listener, qfalse );
			IS_Validate( moverLevel, &query, &settings, source, qfalse, &v1, NULL );
			IS_FreeQuery( &query );
		}
		for ( i = 0; i < v0.numPaths; i++ ) {
			if ( !v0.paths[i].model[0] && !( v0.paths[i].order > 1 && v0.paths[i].model[1] ) )
				continue;
			nudgedOf++;
			for ( j = 0; j < v1.numPaths; j++ ) {
				if ( v1.paths[j].order == v0.paths[i].order && !memcmp( v1.paths[j].face, v0.paths[i].face, v1.paths[j].order * sizeof( int ) ) )
					break;
			}
			nudged += j < v1.numPaths;
		}
	}

	// no pose: the panel is gone
	set.num = 0;
	IS_PlaceMovers( moverLevel, &set, NULL );
	IS_TestPaths( moverLevel, 1, source, listener, &absent );
	for ( i = 0; i < absent.numPaths; i++ )
		absentPanel += absent.paths[i].model[0] || ( absent.paths[i].order > 1 && absent.paths[i].model[1] );

	ok = ok && !unmatched && worst <= 0.05 && worstGain <= 1e-6 && placedPlanes > 0 && worstPlane <= 1e-3
		&& nudgedOf > 0 && nudged == nudgedOf && absent.numPaths == roomAlone.numPaths && !absentPanel;
	Com_Printf( "imagesourcetest mover: %i unmatched, largest image difference %.3g units, gain %.3g (relative); %i paths off the panel, %i of the room's blocked; "
		"%i planes placed anew on the render side, largest difference %.3g; %i of %i paths off the panel valid at the next pose; "
		"moved 2 units, %i of %i paths off it kept; without a pose %i paths (the room's alone %i), %i off the panel: %s\n",
		unmatched, worst, worstGain, offPanel, blocked, placedPlanes, worstPlane, kept, keptOf, nudged, nudgedOf, absent.numPaths, roomAlone.numPaths, absentPanel,
		ok ? "ok" : "FAILED" );

	IS_FreeLevel( &moverLevel );
	IS_FreeLevel( &roomLevel );
	IS_TestGeomFree( &roomGeom );
	IS_TestGeomFree( &panelGeom );
	return ok;
}


// =======================================================================
// s_imageSourceTest faces
// =======================================================================

#define IS_FT_ARC_FACETS	100			// the curved wall's facets
#define IS_FT_ARC_STEP		0.9f		// degrees between them: each pair within SP_BuildFaces' 1
#define IS_FT_ARC_RADIUS	512.0f
#define IS_FT_PATCH_STEPS	8			// the patch's columns

// a level's paths of order 1 with s_imageSourceEdge edge, from none before
static int IS_FacesTestPaths( const isLevel_t *level, float edge, const vec3_t source, const vec3_t listener ) {
	isSettings_t settings;
	isQuery_t query;
	isValid_t valid;
	Com_Memset( &settings, 0, sizeof( settings ) );
	settings.order = 1;
	settings.window = 1e9f;
	settings.fromEmission = qtrue;
	settings.edge = edge;
	settings.maxPaths = IS_MAX_PATHS;
	Com_Memset( &query, 0, sizeof( query ) );
	valid.numPaths = 0;
	IS_BeginQuery( level, &query, listener, qfalse );
	IS_Validate( level, &query, &settings, source, qtrue, &valid, NULL );
	IS_FreeQuery( &query );
	return valid.numPaths;
}

/*
================
IS_FacesTest

SP_BuildFaces (#273) on three pieces of geometry built in code:
- a floor 128 x 128 of two draw surfaces whose seam is a T-junction: the
  left half two triangles, the right half three round a vertex half way
  along the seam. It must be one face, outlined by its 4 sides with nothing
  on the seam, and a reflection off the seam must be found with
  s_imageSourceEdge 8 as with 0;
- a curved wall, a quarter circle of facets IS_FT_ARC_STEP degrees apart:
  each pair is within the merge's degree, so facets must merge (a face of
  2 facets or more), but no face may hold a triangle more than a degree off
  its normal or half a unit off its plane;
- a curved patch: none of its triangles may be in a face.
================
*/
qboolean IS_FacesTest( void ) {
	// the floor: the left half's 4 corners, then the right half's 5
	static const float floorXY[9][2] = {
		{ 0, 0 }, { 64, 0 }, { 64, 128 }, { 0, 128 },
		{ 64, 0 }, { 128, 0 }, { 128, 128 }, { 64, 128 }, { 64, 64 },
	};
	static const int floorTris[5][3] = { { 0, 1, 2 }, { 0, 2, 3 }, { 4, 5, 8 }, { 5, 6, 8 }, { 6, 7, 8 } };
	static const vec3_t source = { 40.0f, 64.0f, 48.0f }, listener = { 88.0f, 64.0f, 48.0f };	// the reflection lands on the seam
	const int arcVerts = ( IS_FT_ARC_FACETS + 1 ) * 2, patchVerts = ( IS_FT_PATCH_STEPS + 1 ) * 2;
	vec3_t floorV[9], *arcV, *patchV;
	int floorT[5][3], floorM[5], floorS[5];
	int (*arcT)[3], *arcM, *arcS;
	int (*patchT)[3], *patchM, *patchS;
	byte *patchP;
	spGeometry_t floorGeom, arcGeom, patchGeom;
	isLevel_t *floorLevel;
	float outline = 0.0f, seam = 0.0f, arcPlane = 0.0f, arcAngle = 0.0f;
	int i, j, k, paths0 = 0, paths8 = 0, arcMost = 0, patchInFaces = 0;
	qboolean ok;

	// the floor, facing up: two surfaces, the halves
	for ( i = 0; i < 9; i++ )
		VectorSet( floorV[i], floorXY[i][0], floorXY[i][1], 0.0f );
	for ( i = 0; i < 5; i++ ) {
		for ( k = 0; k < 3; k++ )
			floorT[i][k] = floorTris[i][k];
		floorM[i] = SP_MAT_STONE;
		floorS[i] = i < 2 ? 0 : 1;
	}
	Com_Memset( &floorGeom, 0, sizeof( floorGeom ) );
	floorGeom.verts = floorV;
	floorGeom.numVerts = 9;
	floorGeom.tris = floorT;
	floorGeom.materials = floorM;
	floorGeom.triSurface = floorS;
	floorGeom.numTris = 5;
	SP_BuildFaces( &floorGeom );
	for ( i = 0; i < floorGeom.numFaceEdges; i++ ) {
		const vec3_t *e = floorGeom.faceEdges[i];
		outline += Distance( e[0], e[1] );
		if ( e[0][0] > 1.0f && e[0][0] < 127.0f && e[1][0] > 1.0f && e[1][0] < 127.0f )
			seam += Distance( e[0], e[1] );		// between the floor's sides
	}
	floorLevel = IS_BuildLevel( &floorGeom, 0.0f );
	if ( floorLevel ) {
		paths0 = IS_FacesTestPaths( floorLevel, 0.0f, source, listener );
		paths8 = IS_FacesTestPaths( floorLevel, 8.0f, source, listener );
	}

	// the curved wall: facets of a quarter circle round the z axis, facing in
	arcV = malloc( arcVerts * sizeof( *arcV ) );
	arcT = malloc( IS_FT_ARC_FACETS * 2 * sizeof( *arcT ) );
	arcM = malloc( IS_FT_ARC_FACETS * 2 * sizeof( *arcM ) );
	arcS = malloc( IS_FT_ARC_FACETS * 2 * sizeof( *arcS ) );
	for ( i = 0; i <= IS_FT_ARC_FACETS; i++ ) {
		const float a = DEG2RAD( i * IS_FT_ARC_STEP );
		VectorSet( arcV[i * 2], IS_FT_ARC_RADIUS * cosf( a ), IS_FT_ARC_RADIUS * sinf( a ), 0.0f );
		VectorSet( arcV[i * 2 + 1], IS_FT_ARC_RADIUS * cosf( a ), IS_FT_ARC_RADIUS * sinf( a ), 128.0f );
	}
	for ( i = 0; i < IS_FT_ARC_FACETS * 2; i++ ) {
		// (b - a) x (c - a) points to the axis
		const int a0 = ( i / 2 ) * 2;
		if ( i & 1 ) {
			arcT[i][0] = a0 + 2; arcT[i][1] = a0 + 1; arcT[i][2] = a0 + 3;
		} else {
			arcT[i][0] = a0; arcT[i][1] = a0 + 1; arcT[i][2] = a0 + 2;
		}
		arcM[i] = SP_MAT_STONE;
		arcS[i] = 0;
	}
	Com_Memset( &arcGeom, 0, sizeof( arcGeom ) );
	arcGeom.verts = arcV;
	arcGeom.numVerts = arcVerts;
	arcGeom.tris = arcT;
	arcGeom.materials = arcM;
	arcGeom.triSurface = arcS;
	arcGeom.numTris = IS_FT_ARC_FACETS * 2;
	SP_BuildFaces( &arcGeom );
	for ( i = 0; i < arcGeom.numFaces; i++ ) {
		const spFace_t *f = &arcGeom.faces[i];
		arcMost = MAX( arcMost, f->numTris );
		for ( j = 0; j < f->numTris; j++ ) {
			const int *t = arcGeom.tris[arcGeom.faceTris[f->firstTri + j]];
			vec3_t e1, e2, n;
			VectorSubtract( arcV[t[1]], arcV[t[0]], e1 );
			VectorSubtract( arcV[t[2]], arcV[t[0]], e2 );
			CrossProduct( e1, e2, n );
			VectorNormalize( n );
			arcAngle = MAX( arcAngle, RAD2DEG( acosf( Com_Clamp( -1.0f, 1.0f, DotProduct( n, f->normal ) ) ) ) );
			for ( k = 0; k < 3; k++ )
				arcPlane = MAX( arcPlane, fabsf( DotProduct( arcV[t[k]], f->normal ) - f->dist ) );
		}
	}

	// the patch: the wall's first facets, as a tessellated patch's
	patchV = malloc( patchVerts * sizeof( *patchV ) );
	patchT = malloc( IS_FT_PATCH_STEPS * 2 * sizeof( *patchT ) );
	patchM = malloc( IS_FT_PATCH_STEPS * 2 * sizeof( *patchM ) );
	patchS = malloc( IS_FT_PATCH_STEPS * 2 * sizeof( *patchS ) );
	patchP = malloc( IS_FT_PATCH_STEPS * 2 );
	Com_Memcpy( patchV, arcV, patchVerts * sizeof( *patchV ) );
	Com_Memcpy( patchT, arcT, IS_FT_PATCH_STEPS * 2 * sizeof( *patchT ) );
	for ( i = 0; i < IS_FT_PATCH_STEPS * 2; i++ ) {
		patchM[i] = SP_MAT_STONE;
		patchS[i] = 0;
		patchP[i] = 1;
	}
	Com_Memset( &patchGeom, 0, sizeof( patchGeom ) );
	patchGeom.verts = patchV;
	patchGeom.numVerts = patchVerts;
	patchGeom.tris = patchT;
	patchGeom.materials = patchM;
	patchGeom.triSurface = patchS;
	patchGeom.triPatch = patchP;
	patchGeom.numTris = IS_FT_PATCH_STEPS * 2;
	SP_BuildFaces( &patchGeom );
	for ( i = 0; i < patchGeom.numFaces; i++ )
		patchInFaces += patchGeom.faces[i].numTris;

	ok = floorGeom.numFaces == 1 && floorGeom.numFaceEdges == 4 && fabsf( outline - 512.0f ) < 0.01f && seam == 0.0f
		&& paths0 == 1 && paths8 == 1
		&& arcGeom.numFaces > 1 && arcMost >= 4 && arcAngle <= 1.0f && arcPlane <= 0.5f
		&& !patchInFaces;
	Com_Printf( "imagesourcetest faces: floor across a T-junction: %i faces, %i outline edges %.1f units long (%.1f on the seam), "
		"%i paths off the seam at edge 0 and %i at edge 8; curved wall of %i facets %.1f degrees apart: %i faces of at most %i triangles, "
		"a triangle at most %.2f degrees off its face's normal and %.3f units off its plane; patch: %i of its %i triangles in faces: %s\n",
		floorGeom.numFaces, floorGeom.numFaceEdges, outline, seam, paths0, paths8, IS_FT_ARC_FACETS, IS_FT_ARC_STEP,
		arcGeom.numFaces, arcMost, arcAngle, arcPlane, patchInFaces, patchGeom.numTris, ok ? "ok" : "FAILED" );

	IS_FreeLevel( &floorLevel );
	IS_TestGeomFree( &floorGeom );
	IS_TestGeomFree( &arcGeom );
	IS_TestGeomFree( &patchGeom );
	free( arcV );
	free( arcT );
	free( arcM );
	free( arcS );
	free( patchV );
	free( patchT );
	free( patchM );
	free( patchS );
	free( patchP );
	return ok;
}
