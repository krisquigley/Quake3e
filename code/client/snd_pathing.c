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
 * snd_pathing.c -- the engine's own pathing graph and path search (see
 * snd_pathing.h)
 *
 * - Graph. Two probes are linked when they are at most PTH_VISRANGE apart and
 *   more than PTH_THRESHOLD of the rays between PTH_SAMPLES points round each
 *   (the probe, and PTH_RADIUS to either side, level and across the line)
 *   get through, as Steam Audio's bake decides. The bake runs a slice at a
 *   time (PTH_Bake), and the finished graph is saved per level.
 * - Paths. The probes in sight of the sound and of the listener (single
 *   rays, the nearest first) are the two ends. An A* search from the sound's
 *   probes, with the straight distance to the listener as the estimate,
 *   meets the listener's probes in order of the whole path's length, so the
 *   first is the shortest and the next ones are alternatives. Each path is
 *   pulled taut: from each point, the furthest of the next points in sight.
 *   An alternative is kept when it is at most PTH_ALT_RATIO times the
 *   shortest and arrives at least PTH_ALT_ANGLE from every path kept.
 * - Gain. Per band, 1 / the path's length in metres (at least 1), as Steam
 *   Audio scales its paths, times a loss from the angle the path turns
 *   through at its corners, as Steam Audio's deviation model takes it:
 *     loss_b = ( PTH_LOSS_BASE + 10 log10( f_b / f_0 ) ) min( 1, turn / PTH_TURN_ONSET )
 *              + PTH_LOSS_PER_RADIAN turn   (dB)
 *   The frequency slope is that of diffraction past an edge, amplitude as
 *   the square root of the wavelength (the uniform theory of diffraction,
 *   Kouyoumjian and Pathak 1974); the level and the slope with the turn are
 *   fitted to Steam Audio's pathing (36 one-path cases on q3dm1, q3dm6,
 *   q3dm7 and q3dm17, residual RMS 2.1, 3.0 and 4.0 dB per band). Maekawa's
 *   screen attenuation from each corner's detour lost 15 to 32 dB more than
 *   Steam Audio: the probes stand off the edges, so the detours are not an
 *   edge's.
 */

#include "snd_pathing.h"
#include "../qcommon/qcommon.h"

#define PTH_MAGIC		0x47485450	// "PTHG"
#define PTH_VERSION		2			// 2: the map's checksum (#237)
#define PTH_CELL		( PTH_VISRANGE / 4.0f )
#define PTH_CELL_REACH	4			// cells each side that PTH_VISRANGE spans
#define PTH_MAX_ENDS	8			// probes a sound or the listener joins
#define PTH_END_TESTS	24			// the nearest probes tried for those
#define PTH_ALT_RATIO	1.5f
#define PTH_ALT_ANGLE	45.0f		// degrees
#define PTH_UNITS_PER_METRE	SND_UNITS_PER_METRE
#define PTH_LOSS_BASE		1.4f	// dB at the lowest band's centre, once the path has turned
#define PTH_LOSS_PER_RADIAN	0.48f	// dB
#define PTH_TURN_ONSET		DEG2RAD( 15.0f )

// the bands' centres: geometric means of 200 Hz to PTH_XOVER_LOW, the two crossovers, and PTH_XOVER_HIGH to 22 kHz
static const float pth_bandCentre[PTH_BANDS] = { 400.0f, 2530.0f, 13270.0f };

typedef struct {
	int			magic, version, numProbes;
	unsigned	checksum;			// the probe positions
	int			numLinks;			// directed: two per pair
	int			levelChecksum;		// the map's file checksum (CM_Checksum): a rebuilt map is baked again (#237)
} pthHeader_t;

typedef struct {
	float	f, g;
	int		node;
} pthHeap_t;

typedef struct {
	int		probe;
	float	dist;
} pthEnd_t;

static struct {
	vec3_t		*probes;
	int			numProbes;
	unsigned	checksum;
	int			levelChecksum;

	// grid of PTH_CELL cells: the probes in cell c are cellProbes[cellStart[c] .. cellStart[c + 1])
	vec3_t		mins;
	int			dims[3];
	int			*cellStart, *cellProbes;

	// bake
	qboolean	ready, fromCache, unsaved;
	int			bakeProbe;			// next probe to link
	int			*pairs;				// two per link found
	int			numPairs, maxPairs;
	int			bakeMs;				// time spent baking, or loading

	// graph: the links of probe n are linkTo[linkStart[n] .. linkStart[n + 1])
	int			*linkStart, *linkTo;
	float		*linkLen;
	int			numLinks;

	// search, reused: a probe's g, parent and closed hold for this search when its stamp is searchStamp
	float		*g;
	int			*parent, *stamp, *closed, *goal, *chain, *near;
	int			searchStamp;
	pthHeap_t	*heap;
	int			heapSize, heapMax;

	char		desc[128];
} pth;


static qboolean PTH_Sees( const vec3_t a, const vec3_t b ) {
	trace_t tr;
	CM_BoxTrace( &tr, a, b, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
	return tr.fraction >= 1.0f && !tr.startsolid;
}


static unsigned PTH_Checksum( const vec3_t *probes, int n ) {
	const byte *b = (const byte *)probes;
	unsigned h = 2166136261u;
	int i;
	for ( i = 0; i < n * (int)sizeof( vec3_t ); i++ )
		h = ( h ^ b[i] ) * 16777619u;
	return h;
}


// =======================================================================
// Level and grid
// =======================================================================

void PTH_Clear( void ) {
	free( pth.probes );
	free( pth.cellStart );
	free( pth.cellProbes );
	free( pth.pairs );
	free( pth.linkStart );
	free( pth.linkTo );
	free( pth.linkLen );
	free( pth.g );
	free( pth.parent );
	free( pth.stamp );
	free( pth.closed );
	free( pth.goal );
	free( pth.chain );
	free( pth.near );
	free( pth.heap );
	Com_Memset( &pth, 0, sizeof( pth ) );
}


static int PTH_CellAxis( float v, int axis ) {
	const int c = (int)( ( v - pth.mins[axis] ) / PTH_CELL );
	return c < 0 ? 0 : c >= pth.dims[axis] ? pth.dims[axis] - 1 : c;
}


static int PTH_CellIndex( int x, int y, int z ) {
	return ( z * pth.dims[1] + y ) * pth.dims[0] + x;
}


static void PTH_BuildGrid( void ) {
	vec3_t maxs;
	int i, k, cells, *fill;

	VectorCopy( pth.probes[0], pth.mins );
	VectorCopy( pth.probes[0], maxs );
	for ( i = 1; i < pth.numProbes; i++ )
		AddPointToBounds( pth.probes[i], pth.mins, maxs );
	for ( k = 0; k < 3; k++ )
		pth.dims[k] = (int)( ( maxs[k] - pth.mins[k] ) / PTH_CELL ) + 1;
	cells = pth.dims[0] * pth.dims[1] * pth.dims[2];
	pth.cellStart = calloc( cells + 1, sizeof( int ) );
	pth.cellProbes = malloc( pth.numProbes * sizeof( int ) );
	fill = calloc( cells, sizeof( int ) );
	for ( i = 0; i < pth.numProbes; i++ ) {
		const float *p = pth.probes[i];
		pth.cellStart[PTH_CellIndex( PTH_CellAxis( p[0], 0 ), PTH_CellAxis( p[1], 1 ), PTH_CellAxis( p[2], 2 ) ) + 1]++;
	}
	for ( i = 0; i < cells; i++ )
		pth.cellStart[i + 1] += pth.cellStart[i];
	for ( i = 0; i < pth.numProbes; i++ ) {
		const float *p = pth.probes[i];
		const int c = PTH_CellIndex( PTH_CellAxis( p[0], 0 ), PTH_CellAxis( p[1], 1 ), PTH_CellAxis( p[2], 2 ) );
		pth.cellProbes[pth.cellStart[c] + fill[c]++] = i;
	}
	free( fill );
}


// the probes in the cells within PTH_CELL_REACH of p's, into pth.near; returns how many
static int PTH_Near( const vec3_t p ) {
	const int x0 = PTH_CellAxis( p[0], 0 ), y0 = PTH_CellAxis( p[1], 1 ), z0 = PTH_CellAxis( p[2], 2 );
	int x, y, z, k, n = 0;
	for ( z = MAX( z0 - PTH_CELL_REACH, 0 ); z <= MIN( z0 + PTH_CELL_REACH, pth.dims[2] - 1 ); z++ ) {
		for ( y = MAX( y0 - PTH_CELL_REACH, 0 ); y <= MIN( y0 + PTH_CELL_REACH, pth.dims[1] - 1 ); y++ ) {
			for ( x = MAX( x0 - PTH_CELL_REACH, 0 ); x <= MIN( x0 + PTH_CELL_REACH, pth.dims[0] - 1 ); x++ ) {
				const int c = PTH_CellIndex( x, y, z );
				for ( k = pth.cellStart[c]; k < pth.cellStart[c + 1]; k++ )
					pth.near[n++] = pth.cellProbes[k];
			}
		}
	}
	return n;
}


// the graph's arrays from pth.linkStart and pth.linkTo
static void PTH_Finish( void ) {
	int n, e;
	pth.linkLen = malloc( pth.numLinks * sizeof( float ) );
	for ( n = 0; n < pth.numProbes; n++ ) {
		for ( e = pth.linkStart[n]; e < pth.linkStart[n + 1]; e++ )
			pth.linkLen[e] = Distance( pth.probes[n], pth.probes[pth.linkTo[e]] );
	}
	pth.heapMax = pth.numLinks + PTH_MAX_ENDS + 1;
	pth.heap = malloc( pth.heapMax * sizeof( pthHeap_t ) );
	pth.ready = qtrue;
	Com_sprintf( pth.desc, sizeof( pth.desc ), "%i probes, %i links, %s in %.1f s", pth.numProbes, pth.numLinks / 2,
		pth.fromCache ? "loaded" : "baked", pth.bakeMs * 0.001f );
}


static qboolean PTH_Load( const byte *cache, int size ) {
	pthHeader_t h;
	int i, links;
	if ( !cache || size < (int)sizeof( h ) )
		return qfalse;
	Com_Memcpy( &h, cache, sizeof( h ) );
	h.magic = LittleLong( h.magic );
	h.version = LittleLong( h.version );
	h.numProbes = LittleLong( h.numProbes );
	h.checksum = (unsigned)LittleLong( (int)h.checksum );
	h.numLinks = LittleLong( h.numLinks );
	h.levelChecksum = LittleLong( h.levelChecksum );
	if ( h.magic != PTH_MAGIC || h.version != PTH_VERSION || h.numProbes != pth.numProbes || h.checksum != pth.checksum
		|| h.levelChecksum != pth.levelChecksum
		|| h.numLinks < 0 || size != (int)sizeof( h ) + (int)sizeof( int ) * ( pth.numProbes + 1 + h.numLinks ) )
		return qfalse;
	links = h.numLinks;
	pth.linkStart = malloc( ( pth.numProbes + 1 ) * sizeof( int ) );
	pth.linkTo = malloc( MAX( links, 1 ) * sizeof( int ) );
	Com_Memcpy( pth.linkStart, cache + sizeof( h ), ( pth.numProbes + 1 ) * sizeof( int ) );
	Com_Memcpy( pth.linkTo, cache + sizeof( h ) + ( pth.numProbes + 1 ) * sizeof( int ), links * sizeof( int ) );
	for ( i = 0; i <= pth.numProbes; i++ )
		pth.linkStart[i] = LittleLong( pth.linkStart[i] );
	for ( i = 0; i < links; i++ )
		pth.linkTo[i] = LittleLong( pth.linkTo[i] );
	if ( pth.linkStart[0] != 0 || pth.linkStart[pth.numProbes] != links ) {
		free( pth.linkStart );
		free( pth.linkTo );
		pth.linkStart = pth.linkTo = NULL;
		return qfalse;
	}
	for ( i = 0; i < pth.numProbes; i++ ) {
		if ( pth.linkStart[i + 1] < pth.linkStart[i] )
			break;
	}
	for ( i = 0; i < links; i++ ) {
		if ( pth.linkTo[i] < 0 || pth.linkTo[i] >= pth.numProbes )
			break;
	}
	if ( i < links ) {
		free( pth.linkStart );
		free( pth.linkTo );
		pth.linkStart = pth.linkTo = NULL;
		return qfalse;
	}
	pth.numLinks = links;
	pth.fromCache = qtrue;
	return qtrue;
}


void PTH_SetLevel( const vec3_t *probes, int numProbes, int levelChecksum, const byte *cache, int cacheSize ) {
	PTH_Clear();
	if ( !probes || numProbes <= 0 )
		return;
	pth.numProbes = numProbes;
	pth.probes = malloc( numProbes * sizeof( vec3_t ) );
	Com_Memcpy( pth.probes, probes, numProbes * sizeof( vec3_t ) );
	pth.checksum = PTH_Checksum( pth.probes, numProbes );
	pth.levelChecksum = levelChecksum;
	PTH_BuildGrid();
	pth.g = malloc( numProbes * sizeof( float ) );
	pth.parent = malloc( numProbes * sizeof( int ) );
	pth.stamp = calloc( numProbes, sizeof( int ) );
	pth.closed = calloc( numProbes, sizeof( int ) );
	pth.goal = calloc( numProbes, sizeof( int ) );
	pth.chain = malloc( numProbes * sizeof( int ) );
	pth.near = malloc( numProbes * sizeof( int ) );
	pth.bakeMs = Sys_Milliseconds();
	if ( PTH_Load( cache, cacheSize ) ) {
		pth.bakeMs = Sys_Milliseconds() - pth.bakeMs;
		PTH_Finish();
	} else {
		pth.bakeMs = 0;
		Com_sprintf( pth.desc, sizeof( pth.desc ), "%i probes, baking", numProbes );
	}
}


qboolean PTH_Ready( void ) {
	return pth.ready;
}


qboolean PTH_Baking( void ) {
	return pth.numProbes > 0 && !pth.ready;
}


const char *PTH_Describe( void ) {
	return pth.numProbes ? pth.desc : "no probes";
}


// =======================================================================
// Bake
// =======================================================================

static qboolean PTH_Linked( const vec3_t a, const vec3_t b ) {
	const int rays = PTH_SAMPLES * PTH_SAMPLES, need = (int)( PTH_THRESHOLD * rays ) + 1;
	const vec3_t up = { 0.0f, 0.0f, 1.0f };
	vec3_t d, side, pa, pb;
	int k, clear = 0, tried = 0;

	VectorSubtract( b, a, d );
	CrossProduct( d, up, side );
	if ( VectorNormalize( side ) < 1e-3f )
		VectorSet( side, 1.0f, 0.0f, 0.0f );		// one above the other: any level direction
	// the middle pair first, as most links are decided by it and two more
	for ( k = 0; k < rays; k++ ) {
		const int ia = ( k / PTH_SAMPLES + PTH_SAMPLES / 2 ) % PTH_SAMPLES, ib = ( k + PTH_SAMPLES / 2 ) % PTH_SAMPLES;
		const float oa = PTH_RADIUS * ( ia - ( PTH_SAMPLES - 1 ) * 0.5f ) / ( ( PTH_SAMPLES - 1 ) * 0.5f );
		const float ob = PTH_RADIUS * ( ib - ( PTH_SAMPLES - 1 ) * 0.5f ) / ( ( PTH_SAMPLES - 1 ) * 0.5f );
		VectorMA( a, oa, side, pa );
		VectorMA( b, ob, side, pb );
		clear += PTH_Sees( pa, pb );
		tried++;
		if ( clear >= need )
			return qtrue;
		if ( clear + rays - tried < need )
			return qfalse;
	}
	return qfalse;
}


// the graph's arrays from the pairs found
static void PTH_BuildLinks( void ) {
	int i, *fill;
	pth.numLinks = 2 * pth.numPairs;
	pth.linkStart = calloc( pth.numProbes + 1, sizeof( int ) );
	pth.linkTo = malloc( MAX( pth.numLinks, 1 ) * sizeof( int ) );
	for ( i = 0; i < pth.numPairs; i++ ) {
		pth.linkStart[pth.pairs[2 * i] + 1]++;
		pth.linkStart[pth.pairs[2 * i + 1] + 1]++;
	}
	for ( i = 0; i < pth.numProbes; i++ )
		pth.linkStart[i + 1] += pth.linkStart[i];
	fill = calloc( pth.numProbes, sizeof( int ) );
	for ( i = 0; i < pth.numPairs; i++ ) {
		const int a = pth.pairs[2 * i], b = pth.pairs[2 * i + 1];
		pth.linkTo[pth.linkStart[a] + fill[a]++] = b;
		pth.linkTo[pth.linkStart[b] + fill[b]++] = a;
	}
	free( fill );
	free( pth.pairs );
	pth.pairs = NULL;
	pth.numPairs = pth.maxPairs = 0;
}


qboolean PTH_Bake( int budgetMs ) {
	const int start = Sys_Milliseconds();
	if ( pth.ready || !pth.numProbes )
		return pth.ready;
	while ( pth.bakeProbe < pth.numProbes ) {
		const int i = pth.bakeProbe;
		const float *p = pth.probes[i];
		const int numNear = PTH_Near( p );
		int k;
		for ( k = 0; k < numNear; k++ ) {
			const int j = pth.near[k];
			if ( j <= i || DistanceSquared( p, pth.probes[j] ) > PTH_VISRANGE * PTH_VISRANGE || !PTH_Linked( p, pth.probes[j] ) )
				continue;
			if ( pth.numPairs == pth.maxPairs ) {
				pth.maxPairs = pth.maxPairs ? 2 * pth.maxPairs : 4096;
				pth.pairs = realloc( pth.pairs, pth.maxPairs * 2 * sizeof( int ) );
			}
			pth.pairs[2 * pth.numPairs] = i;
			pth.pairs[2 * pth.numPairs + 1] = j;
			pth.numPairs++;
		}
		pth.bakeProbe++;
		if ( Sys_Milliseconds() - start >= budgetMs )
			break;
	}
	pth.bakeMs += Sys_Milliseconds() - start;
	if ( pth.bakeProbe < pth.numProbes )
		return qfalse;
	PTH_BuildLinks();
	pth.unsaved = qtrue;
	PTH_Finish();
	return qtrue;
}


byte *PTH_TakeBake( int *size ) {
	pthHeader_t h;
	byte *out;
	int i, *ints;

	*size = 0;
	if ( !pth.ready || !pth.unsaved )
		return NULL;
	pth.unsaved = qfalse;
	*size = (int)sizeof( h ) + (int)sizeof( int ) * ( pth.numProbes + 1 + pth.numLinks );
	out = malloc( *size );
	h.magic = LittleLong( PTH_MAGIC );
	h.version = LittleLong( PTH_VERSION );
	h.numProbes = LittleLong( pth.numProbes );
	h.checksum = (unsigned)LittleLong( (int)pth.checksum );
	h.numLinks = LittleLong( pth.numLinks );
	h.levelChecksum = LittleLong( pth.levelChecksum );
	Com_Memcpy( out, &h, sizeof( h ) );
	ints = (int *)( out + sizeof( h ) );
	for ( i = 0; i <= pth.numProbes; i++ )
		ints[i] = LittleLong( pth.linkStart[i] );
	for ( i = 0; i < pth.numLinks; i++ )
		ints[pth.numProbes + 1 + i] = LittleLong( pth.linkTo[i] );
	return out;
}


// =======================================================================
// Bands
// =======================================================================

void PTH_InitSplit( pthSplit_t *s, float rate ) {
	s->a1 = 1.0f - expf( -2.0f * M_PI * PTH_XOVER_LOW / rate );
	s->a2 = 1.0f - expf( -2.0f * M_PI * PTH_XOVER_HIGH / rate );
	s->lp1 = s->lp2 = 0.0f;
}


void PTH_Split( pthSplit_t *s, float x, float *bands ) {
	float rest;
	s->lp1 += s->a1 * ( x - s->lp1 );
	rest = x - s->lp1;
	s->lp2 += s->a2 * ( rest - s->lp2 );
	bands[0] = s->lp1;
	bands[1] = s->lp2;
	bands[2] = rest - s->lp2;
}


// =======================================================================
// Paths
// =======================================================================

// up to PTH_MAX_ENDS probes in sight of p, the nearest first
static int PTH_Ends( const vec3_t p, pthEnd_t *ends ) {
	pthEnd_t near[PTH_END_TESTS];
	const int numCand = PTH_Near( p );
	int numNear = 0, numEnds = 0, i, k;

	for ( i = 0; i < numCand; i++ ) {
		const int n = pth.near[i];
		const float d = Distance( p, pth.probes[n] );
		if ( d > PTH_VISRANGE )
			continue;
		// keep the PTH_END_TESTS nearest, sorted
		for ( k = numNear; k > 0 && near[k - 1].dist > d; k-- ) {
			if ( k < PTH_END_TESTS )
				near[k] = near[k - 1];
		}
		if ( k < PTH_END_TESTS ) {
			near[k].probe = n;
			near[k].dist = d;
			if ( numNear < PTH_END_TESTS )
				numNear++;
		}
	}
	for ( i = 0; i < numNear && numEnds < PTH_MAX_ENDS; i++ ) {
		if ( PTH_Sees( p, pth.probes[near[i].probe] ) )
			ends[numEnds++] = near[i];
	}
	return numEnds;
}


static void PTH_Push( float f, float g, int node ) {
	int i = pth.heapSize++;
	while ( i > 0 ) {
		const int up = ( i - 1 ) / 2;
		if ( pth.heap[up].f <= f )
			break;
		pth.heap[i] = pth.heap[up];
		i = up;
	}
	pth.heap[i].f = f;
	pth.heap[i].g = g;
	pth.heap[i].node = node;
}


static pthHeap_t PTH_Pop( void ) {
	const pthHeap_t top = pth.heap[0], last = pth.heap[--pth.heapSize];
	int i = 0;
	for ( ;; ) {
		int c = 2 * i + 1;
		if ( c >= pth.heapSize )
			break;
		if ( c + 1 < pth.heapSize && pth.heap[c + 1].f < pth.heap[c].f )
			c++;
		if ( pth.heap[c].f >= last.f )
			break;
		pth.heap[i] = pth.heap[c];
		i = c;
	}
	if ( pth.heapSize > 0 )
		pth.heap[i] = last;
	return top;
}


// path->gain from its points (see the top of the file)
static void PTH_Gain( pthPath_t *path ) {
	const float metres = MAX( path->length / PTH_UNITS_PER_METRE, 1.0f );
	int i, b;
	for ( b = 0; b < PTH_BANDS; b++ )
		path->gain[b] = 1.0f / metres;
	path->turn = 0.0f;
	for ( i = 1; i < path->numPoints - 1; i++ ) {
		vec3_t in, out;
		VectorSubtract( path->points[i], path->points[i - 1], in );
		VectorSubtract( path->points[i + 1], path->points[i], out );
		VectorNormalize( in );
		VectorNormalize( out );
		path->turn += acosf( Com_Clamp( -1.0f, 1.0f, DotProduct( in, out ) ) );
	}
	for ( b = 0; b < PTH_BANDS; b++ ) {
		const float onset = MIN( path->turn / PTH_TURN_ONSET, 1.0f );
		const float lossDb = ( PTH_LOSS_BASE + 10.0f * log10f( pth_bandCentre[b] / pth_bandCentre[0] ) ) * onset
			+ PTH_LOSS_PER_RADIAN * path->turn;
		path->gain[b] *= powf( 10.0f, -lossDb / 20.0f );
	}
}


// the path from source through the probes ending at node to listener, pulled taut; qfalse if too long
static qboolean PTH_Taut( const vec3_t listener, const vec3_t source, int node, pthPath_t *path ) {
	const float *raw[PTH_MAX_POINTS * 4];
	int numRaw = 0, numChain = 0, i, j, n;

	for ( n = node; n >= 0; n = pth.parent[n] ) {
		if ( numChain >= pth.numProbes )
			return qfalse;
		pth.chain[numChain++] = n;
	}
	if ( numChain + 2 > (int)ARRAY_LEN( raw ) )
		return qfalse;
	raw[numRaw++] = source;
	for ( i = numChain - 1; i >= 0; i-- )
		raw[numRaw++] = pth.probes[pth.chain[i]];
	raw[numRaw++] = listener;

	// VectorCopy is a macro: the index is taken before it, not inside
	VectorCopy( source, path->points[0] );
	path->numPoints = 1;
	path->length = 0.0f;
	for ( i = 0; i < numRaw - 1; i = j ) {
		j = i + 1;
		while ( j + 1 < numRaw && PTH_Sees( raw[i], raw[j + 1] ) )
			j++;
		if ( path->numPoints >= PTH_MAX_POINTS )
			return qfalse;
		VectorCopy( raw[j], path->points[path->numPoints] );
		path->numPoints++;
		path->length += Distance( raw[i], raw[j] );
	}
	VectorSubtract( path->points[path->numPoints - 2], listener, path->arrival );
	VectorNormalize( path->arrival );
	PTH_Gain( path );
	return qtrue;
}


int PTH_FindPaths( const vec3_t listener, const vec3_t source, pthPath_t *paths, int max ) {
	const float cosAlt = cosf( DEG2RAD( PTH_ALT_ANGLE ) );
	pthEnd_t fromSource[PTH_MAX_ENDS], fromListener[PTH_MAX_ENDS];
	int numSource, numListener, found = 0, i, e;
	float best = 0.0f;

	if ( !pth.ready || max <= 0 )
		return 0;
	numListener = PTH_Ends( listener, fromListener );
	numSource = numListener ? PTH_Ends( source, fromSource ) : 0;
	if ( !numSource )
		return 0;

	pth.searchStamp++;
	pth.heapSize = 0;
	for ( i = 0; i < numListener; i++ )
		pth.goal[fromListener[i].probe] = pth.searchStamp;
	for ( i = 0; i < numSource; i++ ) {
		const int n = fromSource[i].probe;
		const float g = fromSource[i].dist;
		if ( pth.stamp[n] == pth.searchStamp && pth.g[n] <= g )
			continue;
		pth.stamp[n] = pth.searchStamp;
		pth.g[n] = g;
		pth.parent[n] = -1;
		PTH_Push( g + Distance( pth.probes[n], listener ), g, n );
	}

	while ( pth.heapSize > 0 && found < max ) {
		const pthHeap_t top = PTH_Pop();
		const int n = top.node;
		if ( top.g > pth.g[n] || pth.closed[n] == pth.searchStamp )
			continue;		// a shorter way to n was found after this one
		if ( top.f > PTH_RANGE || ( found && top.f > best * PTH_ALT_RATIO ) )
			break;
		pth.closed[n] = pth.searchStamp;
		if ( pth.goal[n] == pth.searchStamp && PTH_Taut( listener, source, n, &paths[found] ) ) {
			// a new way when it arrives from another side than every one kept
			for ( i = 0; i < found; i++ ) {
				if ( DotProduct( paths[i].arrival, paths[found].arrival ) > cosAlt )
					break;
			}
			if ( i == found ) {
				if ( !found )
					best = paths[found].length;
				found++;
			}
		}
		for ( e = pth.linkStart[n]; e < pth.linkStart[n + 1]; e++ ) {
			const int m = pth.linkTo[e];
			const float g = pth.g[n] + pth.linkLen[e];
			if ( pth.closed[m] == pth.searchStamp || ( pth.stamp[m] == pth.searchStamp && pth.g[m] <= g ) )
				continue;
			if ( pth.heapSize >= pth.heapMax )
				continue;
			pth.stamp[m] = pth.searchStamp;
			pth.g[m] = g;
			pth.parent[m] = n;
			PTH_Push( g + Distance( pth.probes[m], listener ), g, m );
		}
	}
	return found;
}
