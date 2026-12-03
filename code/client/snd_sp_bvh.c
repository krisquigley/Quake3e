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
 * snd_sp_bvh.c -- a bounding volume hierarchy over triangles (#16); see
 * snd_sp_bvh.h
 *
 * Built top down, each node split where the surface area heuristic over
 * BVH_BINS bins of the triangles' centroids along its longest axis is
 * lowest (Wald 2007, "On fast construction of SAH-based bounding volume
 * hierarchies"). Segments are tested with the slab test against each box
 * and Moeller and Trumbore's test (1997) against each triangle.
 */

#include "snd_sp_bvh.h"

#define BVH_BINS		12
#define BVH_LEAF		4			// triangles a node may keep without splitting
#define BVH_MAX_LEAF	16			// a node with no split cheaper than its triangles keeps up to this many
#define BVH_STACK		64

typedef struct {
	float	mins[3], maxs[3];
	int		start;		// a leaf's first triangle; an inner node's left child (the right is start + 1)
	int		count;		// a leaf's triangles; 0 for an inner node
} bvhNode_t;

struct bvhTree_s {
	bvhNode_t	*nodes;
	int			numNodes;
	float		(*tris)[9];		// v0, e1 = v1 - v0, e2 = v2 - v0, in leaf order
	int			*index;			// each one's number in the triangles given to BVH_Build
	int			numTris;
	int			depth;
};

typedef struct {
	const vec3_t	*verts;
	const int		(*tris)[3];
	int				*order;			// triangle numbers, partitioned as nodes are split
	float			(*centroid)[3];
	float			(*bmin)[3], (*bmax)[3];		// each triangle's box
	bvhTree_t		*tree;
} bvhBuild_t;


static float BVH_Area( const float *mins, const float *maxs ) {
	const float dx = maxs[0] - mins[0], dy = maxs[1] - mins[1], dz = maxs[2] - mins[2];
	if ( dx < 0.0f || dy < 0.0f || dz < 0.0f )
		return 0.0f;
	return dx * dy + dy * dz + dz * dx;
}


static void BVH_Grow( float *mins, float *maxs, const float *bmin, const float *bmax ) {
	int k;
	for ( k = 0; k < 3; k++ ) {
		if ( bmin[k] < mins[k] ) mins[k] = bmin[k];
		if ( bmax[k] > maxs[k] ) maxs[k] = bmax[k];
	}
}


static void BVH_Leaf( bvhBuild_t *b, bvhNode_t *node, int first, int count ) {
	node->start = first;
	node->count = count;
}


static void BVH_Split( bvhBuild_t *b, int nodeNum, int first, int count, int depth ) {
	bvhNode_t *node = &b->tree->nodes[nodeNum];
	float cmin[3], cmax[3], binMin[BVH_BINS][3], binMax[BVH_BINS][3];
	float leftArea[BVH_BINS], rightArea[BVH_BINS], scale, best, extent = 0.0f;
	int binCount[BVH_BINS], leftCount[BVH_BINS], axis = 0, split = -1, i, k, mid;

	if ( depth > b->tree->depth )
		b->tree->depth = depth;
	node->mins[0] = node->mins[1] = node->mins[2] = cmin[0] = cmin[1] = cmin[2] = 1e30f;
	node->maxs[0] = node->maxs[1] = node->maxs[2] = cmax[0] = cmax[1] = cmax[2] = -1e30f;
	for ( i = first; i < first + count; i++ ) {
		const int t = b->order[i];
		BVH_Grow( node->mins, node->maxs, b->bmin[t], b->bmax[t] );
		BVH_Grow( cmin, cmax, b->centroid[t], b->centroid[t] );
	}
	if ( count <= BVH_LEAF || depth >= BVH_STACK - 2 ) {
		BVH_Leaf( b, node, first, count );
		return;
	}
	for ( k = 0; k < 3; k++ ) {
		if ( cmax[k] - cmin[k] > extent ) {
			extent = cmax[k] - cmin[k];
			axis = k;
		}
	}

	if ( extent > 1e-4f ) {
		// the surface area heuristic over the bins
		scale = BVH_BINS / extent * 0.9999f;
		for ( k = 0; k < BVH_BINS; k++ ) {
			binCount[k] = 0;
			binMin[k][0] = binMin[k][1] = binMin[k][2] = 1e30f;
			binMax[k][0] = binMax[k][1] = binMax[k][2] = -1e30f;
		}
		for ( i = first; i < first + count; i++ ) {
			const int t = b->order[i];
			const int bin = (int)( ( b->centroid[t][axis] - cmin[axis] ) * scale );
			binCount[bin]++;
			BVH_Grow( binMin[bin], binMax[bin], b->bmin[t], b->bmax[t] );
		}
		{
			float mins[3] = { 1e30f, 1e30f, 1e30f }, maxs[3] = { -1e30f, -1e30f, -1e30f };
			int n = 0;
			for ( k = 0; k < BVH_BINS - 1; k++ ) {
				n += binCount[k];
				BVH_Grow( mins, maxs, binMin[k], binMax[k] );
				leftCount[k] = n;
				leftArea[k] = BVH_Area( mins, maxs );
			}
			mins[0] = mins[1] = mins[2] = 1e30f;
			maxs[0] = maxs[1] = maxs[2] = -1e30f;
			for ( k = BVH_BINS - 1; k > 0; k-- ) {
				BVH_Grow( mins, maxs, binMin[k], binMax[k] );
				rightArea[k - 1] = BVH_Area( mins, maxs );
			}
		}
		best = count * BVH_Area( node->mins, node->maxs );		// a leaf's cost
		for ( k = 0; k < BVH_BINS - 1; k++ ) {
			const float cost = leftArea[k] * leftCount[k] + rightArea[k] * ( count - leftCount[k] );
			if ( leftCount[k] > 0 && leftCount[k] < count && cost < best ) {
				best = cost;
				split = k;
			}
		}
		if ( split < 0 && count <= BVH_MAX_LEAF ) {
			BVH_Leaf( b, node, first, count );
			return;
		}
	}

	if ( split >= 0 ) {
		// partition: bins up to split on the left
		int lo = first, hi = first + count - 1;
		while ( lo <= hi ) {
			const int t = b->order[lo];
			if ( (int)( ( b->centroid[t][axis] - cmin[axis] ) * scale ) <= split ) {
				lo++;
			} else {
				b->order[lo] = b->order[hi];
				b->order[hi--] = t;
			}
		}
		mid = lo;
	} else {
		// all the centroids together: halve by count
		mid = first + count / 2;
	}
	if ( mid <= first || mid >= first + count )
		mid = first + count / 2;

	node->count = 0;
	node->start = b->tree->numNodes;
	b->tree->numNodes += 2;
	BVH_Split( b, node->start, first, mid - first, depth + 1 );
	BVH_Split( b, b->tree->nodes[nodeNum].start + 1, mid, first + count - mid, depth + 1 );
}


bvhTree_t *BVH_Build( const vec3_t *verts, const int (*tris)[3], int numTris ) {
	bvhBuild_t b;
	bvhTree_t *tree;
	int i, k;

	if ( numTris <= 0 )
		return NULL;
	tree = calloc( 1, sizeof( *tree ) );
	tree->nodes = malloc( 2 * numTris * sizeof( *tree->nodes ) );
	tree->tris = malloc( numTris * sizeof( *tree->tris ) );
	tree->numTris = numTris;
	tree->numNodes = 1;

	Com_Memset( &b, 0, sizeof( b ) );
	b.verts = verts;
	b.tris = tris;
	b.tree = tree;
	b.order = malloc( numTris * sizeof( *b.order ) );
	b.centroid = malloc( numTris * sizeof( *b.centroid ) );
	b.bmin = malloc( numTris * sizeof( *b.bmin ) );
	b.bmax = malloc( numTris * sizeof( *b.bmax ) );
	for ( i = 0; i < numTris; i++ ) {
		const float *v0 = verts[tris[i][0]], *v1 = verts[tris[i][1]], *v2 = verts[tris[i][2]];
		b.order[i] = i;
		for ( k = 0; k < 3; k++ ) {
			b.bmin[i][k] = MIN( v0[k], MIN( v1[k], v2[k] ) );
			b.bmax[i][k] = MAX( v0[k], MAX( v1[k], v2[k] ) );
			b.centroid[i][k] = ( v0[k] + v1[k] + v2[k] ) * ( 1.0f / 3.0f );
		}
	}
	BVH_Split( &b, 0, 0, numTris, 0 );

	// the triangles in leaf order, ready for the test
	for ( i = 0; i < numTris; i++ ) {
		const int t = b.order[i];
		const float *v0 = verts[tris[t][0]], *v1 = verts[tris[t][1]], *v2 = verts[tris[t][2]];
		for ( k = 0; k < 3; k++ ) {
			tree->tris[i][k] = v0[k];
			tree->tris[i][3 + k] = v1[k] - v0[k];
			tree->tris[i][6 + k] = v2[k] - v0[k];
		}
	}
	tree->index = b.order;
	free( b.centroid );
	free( b.bmin );
	free( b.bmax );
	return tree;
}


void BVH_Free( bvhTree_t **tree ) {
	if ( !*tree )
		return;
	free( ( *tree )->nodes );
	free( ( *tree )->tris );
	free( ( *tree )->index );
	free( *tree );
	*tree = NULL;
}


int BVH_NumNodes( const bvhTree_t *tree ) {
	return tree ? tree->numNodes : 0;
}


int BVH_Depth( const bvhTree_t *tree ) {
	return tree ? tree->depth : 0;
}


size_t BVH_Bytes( const bvhTree_t *tree ) {
	if ( !tree )
		return 0;
	return sizeof( *tree ) + 2 * tree->numTris * sizeof( *tree->nodes )
		+ tree->numTris * ( sizeof( *tree->tris ) + sizeof( *tree->index ) );
}


// whether the ray o + t d enters the box for some t in [t0, t1]
static ID_INLINE qboolean BVH_Box( const bvhNode_t *n, const float *o, const float *inv, float t0, float t1 ) {
	int k;
	for ( k = 0; k < 3; k++ ) {
		float a = ( n->mins[k] - o[k] ) * inv[k];
		float b = ( n->maxs[k] - o[k] ) * inv[k];
		if ( a > b ) {
			const float x = a;
			a = b;
			b = x;
		}
		if ( a > t0 ) t0 = a;
		if ( b < t1 ) t1 = b;
		if ( t0 > t1 )
			return qfalse;
	}
	return qtrue;
}


// the ray parameter where o + t d crosses the triangle, or a negative number
static ID_INLINE float BVH_Triangle( const float *tri, const float *o, const float *d ) {
	const float *e1 = tri + 3, *e2 = tri + 6;
	vec3_t p, s, q;
	float det, inv, u, v;
	CrossProduct( d, e2, p );
	det = DotProduct( e1, p );
	if ( det > -1e-12f && det < 1e-12f )
		return -1.0f;		// parallel
	inv = 1.0f / det;
	VectorSubtract( o, tri, s );
	u = DotProduct( s, p ) * inv;
	if ( u < 0.0f || u > 1.0f )
		return -1.0f;
	CrossProduct( s, e1, q );
	v = DotProduct( d, q ) * inv;
	if ( v < 0.0f || u + v > 1.0f )
		return -1.0f;
	return DotProduct( e2, q ) * inv;
}


// the nearest crossing in (t0, t1), or any one when anyHit; t1 when none.
// hit: the crossed triangle's place in leaf order, untouched when none
static float BVH_Cast( const bvhTree_t *tree, const vec3_t start, const vec3_t end, float t0, float t1, qboolean anyHit, int *hit ) {
	int stack[BVH_STACK], sp = 0, k;
	vec3_t d;
	float inv[3];

	VectorSubtract( end, start, d );
	for ( k = 0; k < 3; k++ )
		inv[k] = ( d[k] > 1e-20f || d[k] < -1e-20f ) ? 1.0f / d[k] : ( d[k] < 0.0f ? -1e30f : 1e30f );
	stack[sp++] = 0;
	while ( sp > 0 ) {
		const bvhNode_t *n = &tree->nodes[stack[--sp]];
		if ( !BVH_Box( n, start, inv, t0, t1 ) )
			continue;
		if ( n->count ) {
			int i;
			for ( i = n->start; i < n->start + n->count; i++ ) {
				const float t = BVH_Triangle( tree->tris[i], start, d );
				if ( t > t0 && t < t1 ) {
					t1 = t;
					if ( hit )
						*hit = i;
					if ( anyHit )
						return t;
				}
			}
		} else if ( sp + 2 <= BVH_STACK ) {
			stack[sp++] = n->start;
			stack[sp++] = n->start + 1;
		}
	}
	return t1;
}


qboolean BVH_Blocked( const bvhTree_t *tree, const vec3_t start, const vec3_t end, float margin ) {
	const float len = Distance( start, end );
	float t0, t1;
	if ( !tree || len <= 2.0f * margin )
		return qfalse;
	t0 = margin / len;
	t1 = 1.0f - t0;
	return BVH_Cast( tree, start, end, t0, t1, qtrue, NULL ) < t1 ? qtrue : qfalse;
}


float BVH_Trace( const bvhTree_t *tree, const vec3_t start, const vec3_t end ) {
	if ( !tree )
		return 1.0f;
	return BVH_Cast( tree, start, end, 0.0f, 1.0f, qfalse, NULL );
}


float BVH_TraceTri( const bvhTree_t *tree, const vec3_t start, const vec3_t end, int *tri ) {
	int leaf = -1;
	float t;
	*tri = -1;
	if ( !tree )
		return 1.0f;
	t = BVH_Cast( tree, start, end, 0.0f, 1.0f, qfalse, &leaf );
	if ( leaf >= 0 )
		*tri = tree->index[leaf];
	return t;
}
