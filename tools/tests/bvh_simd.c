/* gcc -O2 -ffp-contract=off -DBVH_SCALAR_COPY -c tools/tests/bvh_simd.c -o /tmp/bvh-scalar.o
 * gcc -O2 -ffp-contract=off tools/tests/bvh_simd.c /tmp/bvh-scalar.o -lm -o /tmp/bvh-test
 * /tmp/bvh-test
 *
 * The sound BVH (code/client/snd_sp_bvh.c, #198) tests four boxes and four
 * triangles at once with SSE2 or NEON, or in plain C with BVH_SCALAR. Each
 * must give the same answers bit for bit, and the nearest crossing must be
 * the one every triangle tested in turn gives. Random scenes, with a grid of
 * shared edges for ties, and random segments.
 */
#ifdef BVH_SCALAR_COPY

// the plain C build, under other names
#define BVH_SCALAR
#define BVH_Build		BVHScalar_Build
#define BVH_Free		BVHScalar_Free
#define BVH_Blocked		BVHScalar_Blocked
#define BVH_Trace		BVHScalar_Trace
#define BVH_TraceTri	BVHScalar_TraceTri
#define BVH_Bytes		BVHScalar_Bytes
#define BVH_NumNodes	BVHScalar_NumNodes
#define BVH_Depth		BVHScalar_Depth
#include "../../code/client/snd_sp_bvh.c"

#else

#include "../../code/client/snd_sp_bvh.c"
#include <stdio.h>

bvhTree_t	*BVHScalar_Build( const vec3_t *verts, const int (*tris)[3], int numTris );
void		BVHScalar_Free( bvhTree_t **tree );
qboolean	BVHScalar_Blocked( const bvhTree_t *tree, const vec3_t start, const vec3_t end, float margin );
float		BVHScalar_TraceTri( const bvhTree_t *tree, const vec3_t start, const vec3_t end, int *tri );

#define TRIS		6000
#define GRID		24			// a floor of GRID x GRID squares, two triangles each
#define SEGMENTS	200000
#define BRUTE_EVERY	10			// segments: every triangle in turn for one in this many

static unsigned rs = 1;
static float Rand( float lo, float hi ) {
	rs ^= rs << 13;
	rs ^= rs >> 17;
	rs ^= rs << 5;
	return lo + ( hi - lo ) * ( rs >> 8 ) * ( 1.0f / 16777216.0f );
}

// every triangle in turn, as the tree's packets test them
static float Brute( const vec3_t *verts, const int (*tris)[3], int numTris, const vec3_t start, const vec3_t end ) {
	vec3_t d;
	float t1 = 1.0f;
	int i;
	VectorSubtract( end, start, d );
	for ( i = 0; i < numTris; i++ ) {
		const float *v0 = verts[tris[i][0]];
		vec3_t e1, e2, p, s, q;
		float det, inv, u, v, t;
		VectorSubtract( verts[tris[i][1]], v0, e1 );
		VectorSubtract( verts[tris[i][2]], v0, e2 );
		CrossProduct( d, e2, p );
		det = DotProduct( e1, p );
		if ( det > -1e-12f && det < 1e-12f )
			continue;
		inv = 1.0f / det;
		VectorSubtract( start, v0, s );
		u = DotProduct( s, p ) * inv;
		if ( u < 0.0f || u > 1.0f )
			continue;
		CrossProduct( s, e1, q );
		v = DotProduct( d, q ) * inv;
		if ( v < 0.0f || u + v > 1.0f )
			continue;
		t = DotProduct( e2, q ) * inv;
		if ( t > 0.0f && t < t1 )
			t1 = t;
	}
	return t1;
}

int main( void ) {
	static vec3_t verts[3 * TRIS + ( GRID + 1 ) * ( GRID + 1 )];
	static int tris[TRIS + 2 * GRID * GRID][3];
	bvhTree_t *simd, *scalar;
	int numVerts = 0, numTris = 0, i, k, differ = 0, wrong = 0, hits = 0, blocked = 0;

	for ( i = 0; i < TRIS; i++ ) {
		vec3_t c;
		for ( k = 0; k < 3; k++ )
			c[k] = Rand( -1000.0f, 1000.0f );
		for ( k = 0; k < 3; k++ ) {
			verts[numVerts][0] = c[0] + Rand( -60.0f, 60.0f );
			verts[numVerts][1] = c[1] + Rand( -60.0f, 60.0f );
			verts[numVerts][2] = c[2] + ( i % 5 ? Rand( -60.0f, 60.0f ) : 0.0f );
			tris[numTris][k] = numVerts++;
		}
		numTris++;
	}
	{
		const int base = numVerts;
		int x, y;
		for ( y = 0; y <= GRID; y++ ) {
			for ( x = 0; x <= GRID; x++ ) {
				VectorSet( verts[numVerts], -960.0f + x * 80.0f, -960.0f + y * 80.0f, -1100.0f );
				numVerts++;
			}
		}
		for ( y = 0; y < GRID; y++ ) {
			for ( x = 0; x < GRID; x++ ) {
				const int a = base + y * ( GRID + 1 ) + x;
				tris[numTris][0] = a, tris[numTris][1] = a + 1, tris[numTris][2] = a + GRID + 1, numTris++;
				tris[numTris][0] = a + 1, tris[numTris][1] = a + GRID + 2, tris[numTris][2] = a + GRID + 1, numTris++;
			}
		}
	}

	simd = BVH_Build( (const vec3_t *)verts, (const int (*)[3])tris, numTris );
	scalar = BVHScalar_Build( (const vec3_t *)verts, (const int (*)[3])tris, numTris );
	if ( !simd || !scalar ) {
		printf( "FAIL: no tree\n" );
		return 1;
	}
	for ( i = 0; i < SEGMENTS; i++ ) {
		vec3_t start, end;
		float t, ts, tb;
		int tri, tris_;
		for ( k = 0; k < 3; k++ ) {
			start[k] = Rand( -1200.0f, 1200.0f );
			end[k] = Rand( -1200.0f, 1200.0f );
		}
		if ( i % 13 == 0 ) {
			// down along a line of the grid, crossing on its triangles' edges
			start[0] = end[0] = -960.0f + 80.0f * ( i % GRID );
			start[2] = Rand( -1000.0f, 1200.0f );
			end[2] = -1200.0f;
		} else if ( i % 7 == 0 )
			end[0] = start[0], end[1] = start[1];		// straight down or up
		else if ( i % 11 == 0 )
			end[1] = start[1];							// along an axis plane
		t = BVH_TraceTri( simd, start, end, &tri );
		ts = BVHScalar_TraceTri( scalar, start, end, &tris_ );
		tb = i % BRUTE_EVERY ? t : Brute( (const vec3_t *)verts, (const int (*)[3])tris, numTris, start, end );
		if ( memcmp( &t, &ts, sizeof( t ) ) || tri != tris_ || BVH_Blocked( simd, start, end, 1.0f ) != BVHScalar_Blocked( scalar, start, end, 1.0f ) )
			differ++;
		if ( t != tb )
			wrong++;
		hits += tri >= 0;
		blocked += BVH_Blocked( simd, start, end, 1.0f );
	}
	printf( "%i triangles, %i nodes, depth %i, %i kB; %i segments, %i cross, %i blocked; "
		"SIMD against plain C: %i differ; against every triangle in turn (%i of them): %i differ\n",
		numTris, BVH_NumNodes( simd ), BVH_Depth( simd ), (int)( BVH_Bytes( simd ) / 1024 ), SEGMENTS, hits, blocked, differ,
		SEGMENTS / BRUTE_EVERY, wrong );
	BVH_Free( &simd );
	BVHScalar_Free( &scalar );
	return differ || wrong || hits == 0 ? 1 : 0;
}

#endif
