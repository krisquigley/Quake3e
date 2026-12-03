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
 * Built top down as a binary tree, each node split where the surface area
 * heuristic over BVH_BINS bins of the triangles' centroids along its longest
 * axis is lowest (Wald 2007, "On fast construction of SAH-based bounding
 * volume hierarchies"). The binary tree is then collapsed into a 4-wide one
 * (#198): each node keeps up to four of its descendants' boxes, opening the
 * largest first, and a leaf's triangles are packed four to a packet. A
 * segment tests a node's four boxes at once with the slab test, visits the
 * ones it enters nearest first and skips any it enters beyond the nearest
 * crossing found so far, and tests a packet's four triangles at once with
 * Moeller and Trumbore's test (1997).
 *
 * SSE2 on x86 and x86-64, NEON on arm64, and plain C elsewhere (or with
 * BVH_SCALAR defined). All three do the same operations in the same order
 * on each lane, with no fused multiply-add, so they give the same answers.
 * Each test is exactly the binary tree's, and a box a segment misses holds
 * no box it enters, so the wide tree finds the crossings the binary tree's
 * traversal did.
 */

#include "snd_sp_bvh.h"

#if !defined( BVH_SCALAR ) && ( defined( __SSE2__ ) || defined( _M_X64 ) || ( defined( _M_IX86_FP ) && _M_IX86_FP >= 2 ) )
#define BVH_SSE
#include <emmintrin.h>
#elif !defined( BVH_SCALAR ) && ( defined( __aarch64__ ) || defined( _M_ARM64 ) )
#define BVH_NEON
#include <arm_neon.h>
#endif

#define BVH_BINS		12
#define BVH_LEAF		4			// triangles a node may keep without splitting
#define BVH_MAX_LEAF	16			// a node with no split cheaper than its triangles keeps up to this many
#define BVH_STACK		64			// the binary tree's depth stays below this
#define BVH_WIDTH		4
#define BVH_WIDE_STACK	( ( BVH_WIDTH - 1 ) * BVH_STACK + 1 )

typedef struct {
	float	mins[3], maxs[3];
	int		start;		// a leaf's first triangle; an inner node's left child (the right is start + 1)
	int		count;		// a leaf's triangles; 0 for an inner node
} bvhNode_t;

#define BVH_EMPTY		1e30f		// an unused lane's box: a point no segment reaches
#define BVH_ALIGN		64			// the nodes and packets start on cache lines

// a node of the wide tree, two cache lines: its children's boxes, a lane each
typedef struct {
	float	mins[3][BVH_WIDTH], maxs[3][BVH_WIDTH];
	int		child[BVH_WIDTH];	// an inner child's node, a leaf's first packet
	int		count[BVH_WIDTH];	// a leaf's triangles; 0 for an inner child or an unused lane
} bvhWide_t;

// up to four of a leaf's triangles, a lane each: v0, e1 = v1 - v0 and
// e2 = v2 - v0. An empty lane's edges are zero, so nothing crosses it.
typedef struct {
	float	v0[3][BVH_WIDTH], e1[3][BVH_WIDTH], e2[3][BVH_WIDTH];
} bvhPacket_t;

struct bvhTree_s {
	bvhNode_t	*nodes;			// the binary tree, while building
	int			numNodes;
	bvhWide_t	*wide;
	int			numWide;
	bvhPacket_t	*packets;
	int			(*index)[BVH_WIDTH];	// per packet, each lane's number in the triangles given to BVH_Build
	int			numPackets;
	void		*wideMem, *packetMem;	// as allocated, before alignment
	int			numTris;
	int			depth;			// the binary tree's while building, then the wide tree's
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


// packs a leaf's triangles (first to first + count in leaf order) four to a
// packet; returns the first packet
static int BVH_Pack( bvhBuild_t *b, int first, int count ) {
	bvhTree_t *tree = b->tree;
	const int firstPacket = tree->numPackets;
	int i, j, k;

	for ( i = 0; i < count; i += BVH_WIDTH ) {
		int *index = tree->index[tree->numPackets];
		bvhPacket_t *p = &tree->packets[tree->numPackets++];
		Com_Memset( p, 0, sizeof( *p ) );
		for ( j = 0; j < BVH_WIDTH; j++ ) {
			int t;
			if ( i + j >= count ) {
				index[j] = -1;
				continue;
			}
			t = b->order[first + i + j];
			index[j] = t;
			for ( k = 0; k < 3; k++ ) {
				const float v0 = b->verts[b->tris[t][0]][k];
				p->v0[k][j] = v0;
				p->e1[k][j] = b->verts[b->tris[t][1]][k] - v0;
				p->e2[k][j] = b->verts[b->tris[t][2]][k] - v0;
			}
		}
	}
	return firstPacket;
}


static void BVH_SetLane( bvhBuild_t *b, int wideNum, int lane, int binNode, int depth );

// a wide node from up to BVH_WIDTH of the binary node's descendants, the
// largest inner one opened first; returns its number
static int BVH_Collapse( bvhBuild_t *b, int binNode, int depth ) {
	bvhTree_t *tree = b->tree;
	const int w = tree->numWide++;
	int kids[BVH_WIDTH], n = 0, i, j;

	if ( depth > tree->depth )
		tree->depth = depth;
	Com_Memset( &tree->wide[w], 0, sizeof( tree->wide[w] ) );
	for ( i = 0; i < 3; i++ ) {
		for ( j = 0; j < BVH_WIDTH; j++ )
			tree->wide[w].mins[i][j] = tree->wide[w].maxs[i][j] = BVH_EMPTY;
	}
	if ( tree->nodes[binNode].count ) {
		kids[n++] = binNode;		// a leaf at the root
	} else {
		kids[n++] = tree->nodes[binNode].start;
		kids[n++] = tree->nodes[binNode].start + 1;
	}
	while ( n < BVH_WIDTH ) {
		float bestArea = -1.0f;
		int best = -1;
		for ( i = 0; i < n; i++ ) {
			const bvhNode_t *c = &tree->nodes[kids[i]];
			const float area = BVH_Area( c->mins, c->maxs );
			if ( !c->count && area > bestArea ) {
				bestArea = area;
				best = i;
			}
		}
		if ( best < 0 )
			break;
		i = kids[best];
		kids[best] = tree->nodes[i].start;
		kids[n++] = tree->nodes[i].start + 1;
	}
	for ( i = 0; i < n; i++ )
		BVH_SetLane( b, w, i, kids[i], depth );
	return w;
}


static void BVH_SetLane( bvhBuild_t *b, int wideNum, int lane, int binNode, int depth ) {
	bvhTree_t *tree = b->tree;
	const bvhNode_t *c = &tree->nodes[binNode];
	bvhWide_t *w;
	int k, child;

	if ( c->count )
		child = BVH_Pack( b, c->start, c->count );
	else
		child = BVH_Collapse( b, binNode, depth + 1 );
	w = &tree->wide[wideNum];
	for ( k = 0; k < 3; k++ ) {
		w->mins[k][lane] = c->mins[k];
		w->maxs[k][lane] = c->maxs[k];
	}
	w->child[lane] = child;
	w->count[lane] = c->count;
}


// count elements of size bytes, starting on a cache line; *mem is what to free
static void *BVH_Aligned( int count, size_t size, void **mem ) {
	*mem = malloc( count * size + BVH_ALIGN - 1 );
	if ( !*mem )
		return NULL;
	return (void *)( ( (uintptr_t)*mem + BVH_ALIGN - 1 ) & ~(uintptr_t)( BVH_ALIGN - 1 ) );
}


bvhTree_t *BVH_Build( const vec3_t *verts, const int (*tris)[3], int numTris ) {
	bvhBuild_t b;
	bvhTree_t *tree;
	int i, k;

	if ( numTris <= 0 )
		return NULL;
	tree = calloc( 1, sizeof( *tree ) );
	if ( !tree )
		return NULL;
	Com_Memset( &b, 0, sizeof( b ) );
	b.verts = verts;
	b.tris = tris;
	b.tree = tree;
	tree->nodes = malloc( 2 * numTris * sizeof( *tree->nodes ) );
	// at most a wide node for each inner binary node, and a packet for each
	// triangle; copied to their own size once built
	tree->wide = malloc( numTris * sizeof( *tree->wide ) );
	tree->packets = malloc( numTris * sizeof( *tree->packets ) );
	tree->index = malloc( numTris * sizeof( *tree->index ) );
	b.order = malloc( numTris * sizeof( *b.order ) );
	b.centroid = malloc( numTris * sizeof( *b.centroid ) );
	b.bmin = malloc( numTris * sizeof( *b.bmin ) );
	b.bmax = malloc( numTris * sizeof( *b.bmax ) );
	if ( !tree->nodes || !tree->wide || !tree->packets || !tree->index || !b.order || !b.centroid || !b.bmin || !b.bmax ) {
		free( b.order );
		free( b.centroid );
		free( b.bmin );
		free( b.bmax );
		BVH_Free( &tree );
		return NULL;
	}
	tree->numTris = numTris;
	tree->numNodes = 1;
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

	// the wide tree, with the triangles in leaf order in packets
	tree->depth = 0;
	BVH_Collapse( &b, 0, 0 );
	{
		bvhWide_t *wide = BVH_Aligned( tree->numWide, sizeof( *wide ), &tree->wideMem );
		bvhPacket_t *packets = BVH_Aligned( tree->numPackets, sizeof( *packets ), &tree->packetMem );
		int (*index)[BVH_WIDTH] = realloc( tree->index, tree->numPackets * sizeof( *tree->index ) );
		if ( index )
			tree->index = index;
		if ( wide )
			Com_Memcpy( wide, tree->wide, tree->numWide * sizeof( *wide ) );
		if ( packets )
			Com_Memcpy( packets, tree->packets, tree->numPackets * sizeof( *packets ) );
		free( tree->wide );
		free( tree->packets );
		tree->wide = wide;
		tree->packets = packets;
	}
	free( tree->nodes );
	tree->nodes = NULL;
	tree->numNodes = 0;
	free( b.order );
	free( b.centroid );
	free( b.bmin );
	free( b.bmax );
	if ( !tree->wide || !tree->packets ) {
		BVH_Free( &tree );
		return NULL;
	}
	return tree;
}


void BVH_Free( bvhTree_t **tree ) {
	if ( !*tree )
		return;
	if ( ( *tree )->nodes ) {
		free( ( *tree )->wide );		// still building: not yet aligned copies
		free( ( *tree )->packets );
	}
	free( ( *tree )->nodes );
	free( ( *tree )->wideMem );			// the aligned copies, either of which may have failed
	free( ( *tree )->packetMem );
	free( ( *tree )->index );
	free( *tree );
	*tree = NULL;
}


int BVH_NumNodes( const bvhTree_t *tree ) {
	return tree ? tree->numWide : 0;
}


int BVH_Depth( const bvhTree_t *tree ) {
	return tree ? tree->depth : 0;
}


size_t BVH_Bytes( const bvhTree_t *tree ) {
	if ( !tree )
		return 0;
	return sizeof( *tree ) + tree->numWide * sizeof( *tree->wide )
		+ tree->numPackets * ( sizeof( *tree->packets ) + sizeof( *tree->index ) );
}


/*
 * Four lanes at a time. Each operation is the IEEE one on each lane; a
 * comparison gives a mask, and BVH_Bits its lanes as bits 0 to 3.
 */
#if defined( BVH_SSE )

typedef __m128 bvhV;
typedef __m128 bvhM;
#define BVH_Load( p )		_mm_loadu_ps( p )
#define BVH_Set( x )		_mm_set1_ps( x )
#define BVH_Add( a, b )		_mm_add_ps( a, b )
#define BVH_Sub( a, b )		_mm_sub_ps( a, b )
#define BVH_Mul( a, b )		_mm_mul_ps( a, b )
#define BVH_Div( a, b )		_mm_div_ps( a, b )
#define BVH_Min( a, b )		_mm_min_ps( a, b )
#define BVH_Max( a, b )		_mm_max_ps( a, b )
#define BVH_Le( a, b )		_mm_cmple_ps( a, b )
#define BVH_Lt( a, b )		_mm_cmplt_ps( a, b )
#define BVH_Ge( a, b )		_mm_cmpge_ps( a, b )
#define BVH_Gt( a, b )		_mm_cmpgt_ps( a, b )
#define BVH_And( a, b )		_mm_and_ps( a, b )
#define BVH_Or( a, b )		_mm_or_ps( a, b )
#define BVH_Bits( m )		_mm_movemask_ps( m )
#define BVH_Store( p, a )	_mm_storeu_ps( p, a )

#elif defined( BVH_NEON )

typedef float32x4_t bvhV;
typedef uint32x4_t bvhM;
#define BVH_Load( p )		vld1q_f32( p )
#define BVH_Set( x )		vdupq_n_f32( x )
#define BVH_Add( a, b )		vaddq_f32( a, b )
#define BVH_Sub( a, b )		vsubq_f32( a, b )
#define BVH_Mul( a, b )		vmulq_f32( a, b )
#define BVH_Div( a, b )		vdivq_f32( a, b )
#define BVH_Min( a, b )		vminq_f32( a, b )
#define BVH_Max( a, b )		vmaxq_f32( a, b )
#define BVH_Le( a, b )		vcleq_f32( a, b )
#define BVH_Lt( a, b )		vcltq_f32( a, b )
#define BVH_Ge( a, b )		vcgeq_f32( a, b )
#define BVH_Gt( a, b )		vcgtq_f32( a, b )
#define BVH_And( a, b )		vandq_u32( a, b )
#define BVH_Or( a, b )		vorrq_u32( a, b )
#define BVH_Store( p, a )	vst1q_f32( p, a )
static ID_INLINE int BVH_Bits( bvhM m ) {
	static const int32_t shifts[4] = { 0, 1, 2, 3 };
	return (int)vaddvq_u32( vshlq_u32( vshrq_n_u32( m, 31 ), vld1q_s32( shifts ) ) );
}

#else

typedef struct { float f[BVH_WIDTH]; } bvhV;
typedef struct { int m[BVH_WIDTH]; } bvhM;
#define BVH_LANES( op )		int i; for ( i = 0; i < BVH_WIDTH; i++ ) { op; }
static ID_INLINE bvhV BVH_Load( const float *p ) { bvhV r; BVH_LANES( r.f[i] = p[i] ) return r; }
static ID_INLINE bvhV BVH_Set( float x ) { bvhV r; BVH_LANES( r.f[i] = x ) return r; }
static ID_INLINE bvhV BVH_Add( bvhV a, bvhV b ) { bvhV r; BVH_LANES( r.f[i] = a.f[i] + b.f[i] ) return r; }
static ID_INLINE bvhV BVH_Sub( bvhV a, bvhV b ) { bvhV r; BVH_LANES( r.f[i] = a.f[i] - b.f[i] ) return r; }
static ID_INLINE bvhV BVH_Mul( bvhV a, bvhV b ) { bvhV r; BVH_LANES( r.f[i] = a.f[i] * b.f[i] ) return r; }
static ID_INLINE bvhV BVH_Div( bvhV a, bvhV b ) { bvhV r; BVH_LANES( r.f[i] = a.f[i] / b.f[i] ) return r; }
static ID_INLINE bvhV BVH_Min( bvhV a, bvhV b ) { bvhV r; BVH_LANES( r.f[i] = a.f[i] < b.f[i] ? a.f[i] : b.f[i] ) return r; }
static ID_INLINE bvhV BVH_Max( bvhV a, bvhV b ) { bvhV r; BVH_LANES( r.f[i] = a.f[i] > b.f[i] ? a.f[i] : b.f[i] ) return r; }
static ID_INLINE bvhM BVH_Le( bvhV a, bvhV b ) { bvhM r; BVH_LANES( r.m[i] = a.f[i] <= b.f[i] ) return r; }
static ID_INLINE bvhM BVH_Lt( bvhV a, bvhV b ) { bvhM r; BVH_LANES( r.m[i] = a.f[i] < b.f[i] ) return r; }
static ID_INLINE bvhM BVH_Ge( bvhV a, bvhV b ) { bvhM r; BVH_LANES( r.m[i] = a.f[i] >= b.f[i] ) return r; }
static ID_INLINE bvhM BVH_Gt( bvhV a, bvhV b ) { bvhM r; BVH_LANES( r.m[i] = a.f[i] > b.f[i] ) return r; }
static ID_INLINE bvhM BVH_And( bvhM a, bvhM b ) { bvhM r; BVH_LANES( r.m[i] = a.m[i] & b.m[i] ) return r; }
static ID_INLINE bvhM BVH_Or( bvhM a, bvhM b ) { bvhM r; BVH_LANES( r.m[i] = a.m[i] | b.m[i] ) return r; }
static ID_INLINE int BVH_Bits( bvhM m ) { int bits = 0; BVH_LANES( bits |= ( m.m[i] ? 1 : 0 ) << i ) return bits; }
static ID_INLINE void BVH_Store( float *p, bvhV a ) { BVH_LANES( p[i] = a.f[i] ) }

#endif


// a segment as the tests take it, each lane alike: start o, direction d
// (end - start) and 1 / d per axis
typedef struct {
	bvhV	o[3], d[3], inv[3];
} bvhRay_t;


// which of a wide node's boxes the ray enters for some t in [t0, t1], as
// bits, and where it enters each: per axis the parameters at the two
// planes, and the box is entered if the latest of the nearer ones is not
// past the earliest of the further ones (the slab test)
static ID_INLINE int BVH_Boxes( const bvhWide_t *n, const bvhRay_t *r, float t0, float t1, float *enter ) {
	bvhV lo = BVH_Set( t0 ), hi = BVH_Set( t1 );
	int k;
	for ( k = 0; k < 3; k++ ) {
		const bvhV a = BVH_Mul( BVH_Sub( BVH_Load( n->mins[k] ), r->o[k] ), r->inv[k] );
		const bvhV b = BVH_Mul( BVH_Sub( BVH_Load( n->maxs[k] ), r->o[k] ), r->inv[k] );
		lo = BVH_Max( lo, BVH_Min( a, b ) );
		hi = BVH_Min( hi, BVH_Max( a, b ) );
	}
	BVH_Store( enter, lo );
	return BVH_Bits( BVH_Le( lo, hi ) );
}


// which of a packet's triangles the ray crosses at some t in (t0, t1), as
// bits, and where it crosses each (Moeller and Trumbore)
static ID_INLINE int BVH_Triangles( const bvhPacket_t *p, const bvhRay_t *r, float t0, float t1, float *at ) {
	const bvhV e1x = BVH_Load( p->e1[0] ), e1y = BVH_Load( p->e1[1] ), e1z = BVH_Load( p->e1[2] );
	const bvhV e2x = BVH_Load( p->e2[0] ), e2y = BVH_Load( p->e2[1] ), e2z = BVH_Load( p->e2[2] );
	const bvhV zero = BVH_Set( 0.0f ), one = BVH_Set( 1.0f );
	bvhV px, py, pz, det, inv, sx, sy, sz, qx, qy, qz, u, v, t;
	bvhM ok;

	// p = d x e2, det = e1 . p
	px = BVH_Sub( BVH_Mul( r->d[1], e2z ), BVH_Mul( r->d[2], e2y ) );
	py = BVH_Sub( BVH_Mul( r->d[2], e2x ), BVH_Mul( r->d[0], e2z ) );
	pz = BVH_Sub( BVH_Mul( r->d[0], e2y ), BVH_Mul( r->d[1], e2x ) );
	det = BVH_Add( BVH_Add( BVH_Mul( e1x, px ), BVH_Mul( e1y, py ) ), BVH_Mul( e1z, pz ) );
	ok = BVH_Or( BVH_Le( det, BVH_Set( -1e-12f ) ), BVH_Ge( det, BVH_Set( 1e-12f ) ) );		// not parallel
	inv = BVH_Div( one, det );
	// s = o - v0, u = ( s . p ) / det
	sx = BVH_Sub( r->o[0], BVH_Load( p->v0[0] ) );
	sy = BVH_Sub( r->o[1], BVH_Load( p->v0[1] ) );
	sz = BVH_Sub( r->o[2], BVH_Load( p->v0[2] ) );
	u = BVH_Mul( BVH_Add( BVH_Add( BVH_Mul( sx, px ), BVH_Mul( sy, py ) ), BVH_Mul( sz, pz ) ), inv );
	ok = BVH_And( ok, BVH_And( BVH_Ge( u, zero ), BVH_Le( u, one ) ) );
	// q = s x e1, v = ( d . q ) / det, t = ( e2 . q ) / det
	qx = BVH_Sub( BVH_Mul( sy, e1z ), BVH_Mul( sz, e1y ) );
	qy = BVH_Sub( BVH_Mul( sz, e1x ), BVH_Mul( sx, e1z ) );
	qz = BVH_Sub( BVH_Mul( sx, e1y ), BVH_Mul( sy, e1x ) );
	v = BVH_Mul( BVH_Add( BVH_Add( BVH_Mul( r->d[0], qx ), BVH_Mul( r->d[1], qy ) ), BVH_Mul( r->d[2], qz ) ), inv );
	ok = BVH_And( ok, BVH_And( BVH_Ge( v, zero ), BVH_Le( BVH_Add( u, v ), one ) ) );
	t = BVH_Mul( BVH_Add( BVH_Add( BVH_Mul( e2x, qx ), BVH_Mul( e2y, qy ) ), BVH_Mul( e2z, qz ) ), inv );
	ok = BVH_And( ok, BVH_And( BVH_Gt( t, BVH_Set( t0 ) ), BVH_Lt( t, BVH_Set( t1 ) ) ) );
	BVH_Store( at, t );
	return BVH_Bits( ok );
}


typedef struct {
	int		child, count;		// as a wide node's lane has them; the root is child 0, count 0
	float	enter;				// where the segment enters its box
} bvhEntry_t;

// the nearest crossing in (t0, t1), or any one when anyHit; t1 when none.
// hit: the crossed triangle's number in BVH_Build's, untouched when none
static float BVH_Cast( const bvhTree_t *tree, const vec3_t start, const vec3_t end, float t0, float t1, qboolean anyHit, int *hit ) {
	bvhEntry_t stack[BVH_WIDE_STACK], cur;
	bvhRay_t ray;
	vec3_t d;
	int sp = 0, k;

	VectorSubtract( end, start, d );
	for ( k = 0; k < 3; k++ ) {
		const float inv = ( d[k] > 1e-20f || d[k] < -1e-20f ) ? 1.0f / d[k] : ( d[k] < 0.0f ? -1e30f : 1e30f );
		ray.o[k] = BVH_Set( start[k] );
		ray.d[k] = BVH_Set( d[k] );
		ray.inv[k] = BVH_Set( inv );
	}
	cur.child = 0;
	cur.count = 0;
	cur.enter = t0;
	for ( ;; ) {
		float at[BVH_WIDTH];
		int bits, i;

		if ( cur.enter <= t1 && cur.count ) {
			// a leaf: its packets in order and each one's lanes in order,
			// so that of equal crossings the first triangle is kept
			const bvhPacket_t *p = &tree->packets[cur.child];
			const bvhPacket_t *last = p + ( cur.count + BVH_WIDTH - 1 ) / BVH_WIDTH;
			for ( ; p < last; p++ ) {
				bits = BVH_Triangles( p, &ray, t0, t1, at );
				for ( i = 0; bits; i++, bits >>= 1 ) {
					if ( ( bits & 1 ) && at[i] < t1 ) {
						t1 = at[i];
						if ( hit )
							*hit = tree->index[p - tree->packets][i];
						if ( anyHit )
							return t1;
					}
				}
			}
		} else if ( cur.enter <= t1 ) {
			// an inner node: on into the nearest box entered, the others
			// pushed furthest first, so that the nearer come off first
			const bvhWide_t *n = &tree->wide[cur.child];
			bits = BVH_Boxes( n, &ray, t0, t1, at );
			if ( bits ) {
				int order[BVH_WIDTH], num = 0, j;
				for ( i = 0; bits; i++, bits >>= 1 ) {
					if ( !( bits & 1 ) )
						continue;
					// any crossing will do for anyHit: no order
					for ( j = num++; !anyHit && j > 0 && at[order[j - 1]] < at[i]; j-- )
						order[j] = order[j - 1];
					order[j] = i;
				}
				for ( j = 0; j < num - 1; j++ ) {
					stack[sp].child = n->child[order[j]];
					stack[sp].count = n->count[order[j]];
					stack[sp++].enter = at[order[j]];
				}
				cur.child = n->child[order[j]];
				cur.count = n->count[order[j]];
				cur.enter = at[order[j]];
				continue;
			}
		}
		if ( !sp )
			break;
		cur = stack[--sp];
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
	*tri = -1;
	if ( !tree )
		return 1.0f;
	return BVH_Cast( tree, start, end, 0.0f, 1.0f, qfalse, tri );
}
