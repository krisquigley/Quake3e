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
 * - Movers (#277). A mover that blocks sound (SP_MoverBlocksSound: solid,
 *   and not a trigger such as a jump pad) has as its links those whose
 *   segment passes through the box it has been in (grown by PTH_SWEPT_MARGIN
 *   when it leaves it, and those links found again); any other has none.
 *   When any point of it has moved PTH_RETEST_MOVE since its links were
 *   last traced, or it has come to rest elsewhere, those of its links that
 *   touch its box as posed now are traced against it, in its own frame as
 *   CM_TransformedBoxTrace traces: covered, the link is closed. A link's
 *   openness then glides over PTH_LINK_FADE; the search leaves out a link at
 *   0, and a path's gains take the least open link on it (PTH_Taut). The
 *   ends and the taut segments are traced against the movers as posed now
 *   (PTH_SeesNow), so a path neither ends nor pulls taut through a shut door;
 *   but from the sound, not against a mover it comes from, such as a door
 *   whose own sound plays from inside it (SND_SoundFromMover).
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
#define PTH_COVER_PAD		4.0f		// units round a mover's box that a link passes through to be one it can cover
#define PTH_SWEPT_MARGIN	64.0f		// units the box a mover is watched in grows by past where it has been
// units any point of a mover may move before its links are traced again: half
// the radius a probe's rays start within (PTH_RADIUS), so below the graph's
// own grain. A mover that comes to rest is traced where it stopped
#define PTH_RETEST_MOVE		( PTH_RADIUS * 0.5f )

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

// a door, platform or other brush entity, by its inline model (#277)
typedef struct {
	int			state;				// 0 not seen yet, 1 blocks sound (watched), -1 doesn't: covers nothing
	float		radius;				// of its bounds round its origin
	qboolean	haveSwept;
	vec3_t		sweptMin, sweptMax;	// the box it is watched in: where it has been, and PTH_SWEPT_MARGIN
	int			*pairs;				// the links it can cover, 4 ints each: the link from the lower probe and the link back, the two probes, the lower first
	byte		*covered;			// per pair: covered at the pose last traced
	int			numPairs;
	qboolean	haveTraced;
	spPose_t	traced;				// that pose
	qboolean	haveLast;
	spPose_t	last;				// the pose the frame before
} pthMover_t;

// a mover that blocks sound, as posed now
typedef struct {
	clipHandle_t	model;
	spPose_t		pose;
	vec3_t			absmin, absmax;
} pthPosed_t;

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

	// movers (#277)
	pthMover_t	movers[SP_MAX_MODELS];
	pthPosed_t	posed[SP_MAX_POSES];
	int			numPosed;
	float		*linkOpen;			// per directed link: 1 open .. 0 closed
	byte		*linkCovered;		// per directed link: the movers covering it, posed now or not (at most SP_MAX_MODELS - 1, every inline model but the world, so a byte holds it)
	byte		*linkFading;		// per directed link: its pair is in fading
	int			*fading;			// pairs of directed links gliding open or shut
	int			numFading, maxFading;
	int			*via;				// per probe: the link the search reached it by; -1 from an end

	// the listener's ends (PTH_Ends), kept for the searches that follow with
	// the listener where it was: a frame's searches all share it (#302). The
	// movers posed again drop them, as they change what the ends see
	qboolean	listenerKept;
	vec3_t		listenerAt;
	int			numListenerEnds;
	pthEnd_t	listenerEnds[PTH_MAX_ENDS];
	pthMoverStats_t	stats;
} pth;


static qboolean PTH_Sees( const vec3_t a, const vec3_t b ) {
	trace_t tr;
	CM_BoxTrace( &tr, a, b, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
	return tr.fraction >= 1.0f && !tr.startsolid;
}


// does model, posed at pose, cover the segment a-b? Traced in the model's own
// frame, as CM_TransformedBoxTrace traces
static qboolean PTH_CoversAt( clipHandle_t model, const spPose_t *pose, const vec3_t a, const vec3_t b ) {
	trace_t tr;
	vec3_t la, lb;
	SP_PoseLocal( pose, a, la );
	SP_PoseLocal( pose, b, lb );
	CM_BoxTrace( &tr, la, lb, vec3_origin, vec3_origin, model, CONTENTS_SOLID, qfalse );
	return tr.fraction < 1.0f || tr.startsolid;
}


// PTH_Sees, with the movers as posed now (#277). From the sound (fromSound:
// a is the sound's point), a mover the sound comes from doesn't count: a
// door's own sound plays from inside it, where every trace starts solid
static qboolean PTH_SeesNow( const vec3_t a, const vec3_t b, qboolean fromSound ) {
	int i;
	if ( !PTH_Sees( a, b ) )
		return qfalse;
	for ( i = 0; i < pth.numPosed; i++ ) {
		const pthPosed_t *m = &pth.posed[i];
		if ( fromSound && SND_SoundFromMover( a, m->absmin, m->absmax ) )
			continue;
		if ( SND_SegmentTouchesBox( a, b, 0.0f, m->absmin, m->absmax ) && PTH_CoversAt( m->model, &m->pose, a, b ) )
			return qfalse;
	}
	return qtrue;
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
	int i;
	for ( i = 0; i < SP_MAX_MODELS; i++ ) {
		free( pth.movers[i].pairs );
		free( pth.movers[i].covered );
	}
	free( pth.linkOpen );
	free( pth.linkCovered );
	free( pth.linkFading );
	free( pth.fading );
	free( pth.via );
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
	pth.linkLen = malloc( MAX( pth.numLinks, 1 ) * sizeof( float ) );
	pth.linkOpen = malloc( MAX( pth.numLinks, 1 ) * sizeof( float ) );
	pth.linkCovered = calloc( MAX( pth.numLinks, 1 ), 1 );
	pth.linkFading = calloc( MAX( pth.numLinks, 1 ), 1 );
	pth.via = malloc( pth.numProbes * sizeof( int ) );
	for ( e = 0; e < pth.numLinks; e++ )
		pth.linkOpen[e] = 1.0f;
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

// up to PTH_MAX_ENDS probes in sight of p, the nearest first; sound: p is the sound's point (PTH_SeesNow)
static int PTH_Ends( const vec3_t p, pthEnd_t *ends, qboolean sound ) {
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
		if ( PTH_SeesNow( p, pth.probes[near[i].probe], sound ) )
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
	int numRaw = 0, numChain = 0, i, j, n, b;
	float open = 1.0f;

	for ( n = node; n >= 0; n = pth.parent[n] ) {
		if ( numChain >= pth.numProbes )
			return qfalse;
		pth.chain[numChain++] = n;
		if ( pth.via[n] >= 0 )
			open = MIN( open, pth.linkOpen[pth.via[n]] );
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
		while ( j + 1 < numRaw && PTH_SeesNow( raw[i], raw[j + 1], i == 0 ) )		// raw[0] is the source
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
	path->open = open;
	for ( b = 0; b < PTH_BANDS; b++ )
		path->gain[b] *= open;
	return qtrue;
}


int PTH_FindPaths( const vec3_t listener, const vec3_t source, pthPath_t *paths, int max ) {
	const float cosAlt = cosf( DEG2RAD( PTH_ALT_ANGLE ) );
	pthEnd_t fromSource[PTH_MAX_ENDS];
	const pthEnd_t *fromListener = pth.listenerEnds;
	int numSource, numListener, found = 0, i, e;
	float best = 0.0f;

	if ( !pth.ready || max <= 0 )
		return 0;
	if ( !pth.listenerKept || !VectorCompare( listener, pth.listenerAt ) ) {
		pth.numListenerEnds = PTH_Ends( listener, pth.listenerEnds, qfalse );
		VectorCopy( listener, pth.listenerAt );
		pth.listenerKept = qtrue;
	}
	numListener = pth.numListenerEnds;
	numSource = numListener ? PTH_Ends( source, fromSource, qtrue ) : 0;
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
		pth.via[n] = -1;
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
			if ( pth.linkOpen[e] <= 0.0f )
				continue;		// a mover has shut it (#277)
			if ( pth.closed[m] == pth.searchStamp || ( pth.stamp[m] == pth.searchStamp && pth.g[m] <= g ) )
				continue;
			if ( pth.heapSize >= pth.heapMax )
				continue;
			pth.stamp[m] = pth.searchStamp;
			pth.g[m] = g;
			pth.parent[m] = n;
			pth.via[m] = e;
			PTH_Push( g + Distance( pth.probes[m], listener ), g, m );
		}
	}
	return found;
}


// =======================================================================
// Movers (#277)
// =======================================================================

// the box round model posed at pose, in the world
static void PTH_PosedBounds( clipHandle_t model, const spPose_t *pose, vec3_t absmin, vec3_t absmax ) {
	vec3_t mins, maxs, corner, w;
	int i;
	CM_ModelBounds( model, mins, maxs );
	ClearBounds( absmin, absmax );
	for ( i = 0; i < 8; i++ ) {
		corner[0] = ( i & 1 ) ? maxs[0] : mins[0];
		corner[1] = ( i & 2 ) ? maxs[1] : mins[1];
		corner[2] = ( i & 4 ) ? maxs[2] : mins[2];
		SP_PosePoint( pose, corner, w );
		AddPointToBounds( w, absmin, absmax );
	}
}


// the square of p's distance from the box
static float PTH_BoxDistSq( const vec3_t p, const vec3_t mins, const vec3_t maxs ) {
	float d2 = 0.0f;
	int k;
	for ( k = 0; k < 3; k++ ) {
		const float d = p[k] < mins[k] ? mins[k] - p[k] : p[k] > maxs[k] ? p[k] - maxs[k] : 0.0f;
		d2 += d * d;
	}
	return d2;
}


// the link from probe from to probe to; -1 for none
static int PTH_LinkIndex( int from, int to ) {
	int e;
	for ( e = pth.linkStart[from]; e < pth.linkStart[from + 1]; e++ ) {
		if ( pth.linkTo[e] == to )
			return e;
	}
	return -1;
}


// a link pair covered or uncovered by one mover; it then glides open or shut
static void PTH_SetCovered( pthMover_t *mv, int k, qboolean covered ) {
	const int a = mv->pairs[4 * k], b = mv->pairs[4 * k + 1];
	if ( mv->covered[k] == covered )
		return;
	mv->covered[k] = covered;
	if ( covered ) {
		if ( pth.linkCovered[a]++ == 0 )
			pth.stats.closed++;
		pth.linkCovered[b]++;
	} else {
		if ( --pth.linkCovered[a] == 0 )
			pth.stats.closed--;
		pth.linkCovered[b]--;
	}
	if ( !pth.linkFading[a] ) {
		if ( pth.numFading == pth.maxFading ) {
			pth.maxFading = pth.maxFading ? 2 * pth.maxFading : 256;
			pth.fading = realloc( pth.fading, pth.maxFading * 2 * sizeof( int ) );
		}
		pth.fading[2 * pth.numFading] = a;
		pth.fading[2 * pth.numFading + 1] = b;
		pth.numFading++;
		pth.linkFading[a] = 1;
	}
}


// the links that pass through mv's box, each pair once
static void PTH_FindLinks( pthMover_t *mv ) {
	const float reach = PTH_VISRANGE * PTH_VISRANGE;
	int i, e, max = 0;

	for ( i = 0; i < mv->numPairs; i++ )
		PTH_SetCovered( mv, i, qfalse );
	pth.stats.candidates -= mv->numPairs;
	free( mv->pairs );
	free( mv->covered );
	mv->pairs = NULL;
	mv->covered = NULL;
	mv->numPairs = 0;
	for ( i = 0; i < pth.numProbes; i++ ) {
		if ( PTH_BoxDistSq( pth.probes[i], mv->sweptMin, mv->sweptMax ) > reach )
			continue;
		for ( e = pth.linkStart[i]; e < pth.linkStart[i + 1]; e++ ) {
			const int j = pth.linkTo[e];
			int r;
			// each pair once: from the lower probe, unless the other is out of reach
			if ( j < i && PTH_BoxDistSq( pth.probes[j], mv->sweptMin, mv->sweptMax ) <= reach )
				continue;
			if ( !SND_SegmentTouchesBox( pth.probes[i], pth.probes[j], PTH_COVER_PAD, mv->sweptMin, mv->sweptMax ) )
				continue;
			if ( ( r = PTH_LinkIndex( j, i ) ) < 0 )
				continue;
			if ( mv->numPairs == max ) {
				max = max ? 2 * max : 64;
				mv->pairs = realloc( mv->pairs, max * 4 * sizeof( int ) );
			}
			// the pair the same way round whichever end found it: the fade and
			// the count of closed links go by its first link, and two movers
			// can find one pair from opposite ends
			mv->pairs[4 * mv->numPairs] = i < j ? e : r;
			mv->pairs[4 * mv->numPairs + 1] = i < j ? r : e;
			mv->pairs[4 * mv->numPairs + 2] = MIN( i, j );
			mv->pairs[4 * mv->numPairs + 3] = MAX( i, j );
			mv->numPairs++;
		}
	}
	mv->covered = calloc( MAX( mv->numPairs, 1 ), 1 );
	pth.stats.candidates += mv->numPairs;
}


// the most any point within radius of a mover's origin moved from pose a to b:
// the origin's move, and radius times the axes' (Cauchy-Schwarz)
static float PTH_PoseMove( float radius, const spPose_t *a, const spPose_t *b ) {
	float turn = 0.0f;
	int k;
	for ( k = 0; k < 3; k++ ) {
		vec3_t d;
		VectorSubtract( a->axis[k], b->axis[k], d );
		turn += DotProduct( d, d );
	}
	return Distance( a->origin, b->origin ) + radius * sqrtf( turn );
}


// one mover as posed now: its links traced again when it has moved
// PTH_RETEST_MOVE since they were, or come to rest elsewhere
static void PTH_Watch( const spPose_t *pose ) {
	pthMover_t *mv = &pth.movers[pose->model];
	const clipHandle_t model = CM_InlineModel( pose->model );
	vec3_t absmin, absmax;
	qboolean still;
	int64_t t0;
	int k, traced = 0;

	if ( !mv->state ) {
		vec3_t mins, maxs;
		mv->state = SP_MoverBlocksSound( pose->model ) ? 1 : -1;
		if ( mv->state > 0 )
			pth.stats.movers++;
		CM_ModelBounds( model, mins, maxs );
		mv->radius = RadiusFromBounds( mins, maxs );
	}
	if ( mv->state < 0 )
		return;
	PTH_PosedBounds( model, pose, absmin, absmax );
	if ( pth.numPosed < SP_MAX_POSES ) {
		pthPosed_t *now = &pth.posed[pth.numPosed++];
		now->model = model;
		now->pose = *pose;
		VectorCopy( absmin, now->absmin );
		VectorCopy( absmax, now->absmax );
	}
	// a bobbing platform, a pendulum or a train never stops: traced every
	// frame, each of its links would cost a trace a frame
	still = mv->haveLast && !memcmp( &mv->last, pose, sizeof( *pose ) );
	mv->last = *pose;
	mv->haveLast = qtrue;
	if ( mv->haveTraced && ( !memcmp( &mv->traced, pose, sizeof( *pose ) )
		|| ( !still && PTH_PoseMove( mv->radius, &mv->traced, pose ) < PTH_RETEST_MOVE ) ) )
		return;

	t0 = Sys_Microseconds();
	if ( !mv->haveSwept || absmin[0] < mv->sweptMin[0] || absmin[1] < mv->sweptMin[1] || absmin[2] < mv->sweptMin[2]
		|| absmax[0] > mv->sweptMax[0] || absmax[1] > mv->sweptMax[1] || absmax[2] > mv->sweptMax[2] ) {
		// where it has been, and a margin, so that it is seldom found again
		if ( !mv->haveSwept ) {
			VectorCopy( absmin, mv->sweptMin );
			VectorCopy( absmax, mv->sweptMax );
		}
		for ( k = 0; k < 3; k++ ) {
			mv->sweptMin[k] = MIN( mv->sweptMin[k], absmin[k] - PTH_SWEPT_MARGIN );
			mv->sweptMax[k] = MAX( mv->sweptMax[k], absmax[k] + PTH_SWEPT_MARGIN );
		}
		mv->haveSwept = qtrue;
		PTH_FindLinks( mv );
	}
	// a link clear of its box as posed now can't be covered: only the others are traced
	for ( k = 0; k < mv->numPairs; k++ ) {
		const float *a = pth.probes[mv->pairs[4 * k + 2]], *b = pth.probes[mv->pairs[4 * k + 3]];
		const qboolean near = SND_SegmentTouchesBox( a, b, PTH_COVER_PAD, absmin, absmax );
		PTH_SetCovered( mv, k, near && PTH_CoversAt( model, pose, a, b ) );
		traced += near;
	}
	mv->traced = *pose;
	mv->haveTraced = qtrue;
	pth.stats.updates++;
	pth.stats.tests += traced;
	pth.stats.updateUs += Sys_Microseconds() - t0;
}


// the links gliding open or shut, seconds on
static void PTH_Fade( float seconds ) {
	const float step = seconds / PTH_LINK_FADE;
	int i = 0;
	while ( i < pth.numFading ) {
		const int a = pth.fading[2 * i], b = pth.fading[2 * i + 1];
		const float target = pth.linkCovered[a] ? 0.0f : 1.0f;
		const float v = target > pth.linkOpen[a] ? MIN( pth.linkOpen[a] + step, target ) : MAX( pth.linkOpen[a] - step, target );
		pth.linkOpen[a] = pth.linkOpen[b] = v;
		if ( v == target ) {
			pth.linkFading[a] = 0;
			pth.numFading--;
			pth.fading[2 * i] = pth.fading[2 * pth.numFading];
			pth.fading[2 * i + 1] = pth.fading[2 * pth.numFading + 1];
			continue;
		}
		i++;
	}
}


void PTH_UpdateMovers( const spPoseSet_t *poses, float seconds ) {
	const int64_t t0 = Sys_Microseconds();
	int64_t us;
	int i;

	pth.numPosed = 0;
	pth.listenerKept = qfalse;		// the ends saw the movers as they were
	if ( !pth.ready )
		return;
	if ( !poses || poses->numModels != CM_NumInlineModels() ) {
		// none count: every link they covered opens again
		for ( i = 1; i < SP_MAX_MODELS; i++ ) {
			pthMover_t *mv = &pth.movers[i];
			int k;
			for ( k = 0; k < mv->numPairs; k++ )
				PTH_SetCovered( mv, k, qfalse );
			mv->haveTraced = qfalse;
		}
	} else {
		for ( i = 0; i < poses->num; i++ ) {
			if ( poses->pose[i].model > 0 && poses->pose[i].model < SP_MAX_MODELS )
				PTH_Watch( &poses->pose[i] );
		}
	}
	PTH_Fade( seconds );
	us = Sys_Microseconds() - t0;
	pth.stats.calls++;
	pth.stats.us += us;
	if ( us > pth.stats.maxUs )
		pth.stats.maxUs = us;
}


const pthMoverStats_t *PTH_MoverStats( void ) {
	return &pth.stats;
}


// s_pathingDoorTest's lines (PTH_MoverTest)
static void PTH_MoverReport( const char *what, const vec3_t listener, const vec3_t source ) {
	pthPath_t paths[PTH_MAX_PATHS];
	const int n = PTH_FindPaths( listener, source, paths, PTH_MAX_PATHS );
	const pthMoverStats_t *st = PTH_MoverStats();
	float open = 0.0f;
	int k;
	for ( k = 0; k < pth.numFading; k++ )
		open += pth.linkOpen[pth.fading[2 * k]];
	open = pth.numFading ? open / pth.numFading : 0.0f;
	if ( n )
		Com_Printf( "pathingdoortest: %s: %i paths, the shortest %.0f units, its least open link %.2f; %i links closed; %i fading, %.2f open on average\n",
			what, n, paths[0].length, paths[0].open, st->closed, pth.numFading, open );
	else
		Com_Printf( "pathingdoortest: %s: 0 paths; %i links closed; %i fading, %.2f open on average\n", what, st->closed, pth.numFading, open );
}

static void PTH_MoverUpdate( const spPoseSet_t *poses, float seconds, const char *what ) {
	const pthMoverStats_t *st = PTH_MoverStats();
	const int updates = st->updates, tests = st->tests;
	const int64_t us = st->updateUs, t0 = Sys_Microseconds();
	PTH_UpdateMovers( poses, seconds );
	if ( st->updates > updates )
		Com_Printf( "pathingdoortest: %s: %i movers updated, %.1f us each on average, %i link traces; the call %i us\n", what,
			st->updates - updates, (double)( st->updateUs - us ) / ( st->updates - updates ), st->tests - tests, (int)( Sys_Microseconds() - t0 ) );
}


void PTH_MoverTest( const spPoseSet_t *standing, const vec3_t listener, const vec3_t source ) {
	static spPoseSet_t raised;
	const pthMoverStats_t *st = &pth.stats;
	int i;

	raised = *standing;
	for ( i = 0; i < raised.num; i++ ) {
		vec3_t mins, maxs;
		CM_ModelBounds( CM_InlineModel( raised.pose[i].model ), mins, maxs );
		raised.pose[i].origin[2] += maxs[2] - mins[2] + 8.0f;
	}
	PTH_MoverUpdate( NULL, 10.0f, "without the movers" );
	PTH_MoverReport( "without the movers", listener, source );
	PTH_MoverUpdate( standing, 10.0f, "as they stand" );
	PTH_MoverReport( "as they stand", listener, source );
	PTH_MoverUpdate( &raised, PTH_LINK_FADE * 0.5f, "raised" );
	PTH_MoverReport( "raised, halfway through the fade", listener, source );
	PTH_MoverUpdate( &raised, 10.0f, "raised" );
	PTH_MoverReport( "raised", listener, source );
	PTH_MoverUpdate( standing, 10.0f, "back as they stand" );
	PTH_MoverReport( "back as they stand", listener, source );
	Com_Printf( "pathingdoortest: %i poses, %i blocking movers, %i links they can cover; the movers' calls %i us at most\n",
		standing->num, st->movers, st->candidates, (int)st->maxUs );
}
