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
 * snd_sp_fill.c -- the diffuse early fill (#212), over the engine's tail
 * (s_reflectionEngine engine) with the image sources (#16)
 *
 * The image sources play the specular paths off one or two faces. Steam
 * Audio's response, and the tracer's field that matches it (#188), carry
 * much more in the first tens of ms: specular paths of higher order and
 * the diffuse share of every hit. The fill plays that energy, so the early
 * part comes up to Steam Audio's level, and the engine's tail starts at
 * the end of the early part (item 6).
 *
 * Three parts, joined as the image sources' are:
 * - worker: a kept job on the sound worker (snd_sp_worker.c, #253), which
 *   the render side asks for every s_reflectionInterval of sound and in the
 *   block a slot opens. It traces the tracer's field, order 0, over the
 *   early part (s_reflectionEarlyTime), from the listener to every
 *   reflection slot (to the new ones alone when only they are asked for),
 *   on the level's triangles, leaving out the specular lobe at the hits the
 *   image sources play (trSettings_t.specularFrom). It publishes each
 *   slot's energy per band in 10 ms bins.
 * - render side: each slot keeps a delay line of its send. Its fill is a
 *   sparse noise (velvet noise, Karjalainen and Jarvelainen 2007): about
 *   SP_FILL_TAPS taps at fixed random delays over the early part, denser as
 *   t squared rises (as a room's echoes do) up to SP_FILL_DENSE. Each tap
 *   belongs to one band, has a random sign and is a plane wave from a
 *   random direction at order 1, so the taps add up to an isotropic diffuse
 *   field like the tail's. A tap's gain is the square root of its bin's
 *   energy over the taps sharing that band and bin. The taps of each band
 *   are summed, then band-limited once for all slots (PTH_Split's filters,
 *   Steam Audio's bands), into the tail's field. No convolution, no added
 *   latency. At most s_reflectionFillMaxTaps taps play in a block: the
 *   loudest slots'.
 * - the tail: with the fill on, a slot's send reaches its tail
 *   SP_FillTailDelay later, so the tail's first echo (its shortest line,
 *   SP_FILL_TAIL_ONSET) comes at the end of the early part, and its level
 *   per band is lowered by its own decay over that delay
 *   (SP_FillTailLevel), so that from then on it is what it was before.
 * - a direction (#253 step 2, s_reflectionFillDirection, off by default):
 *   the worker traces the field at order 1, whose terms give the energy's
 *   mean direction m per band and bin, in world axes (SP_FillMeanDirections).
 *   It leans each tap of a slot toward that (SP_FillAim), so the taps'
 *   energy comes on average from m, as the field's does: from all round
 *   where |m| is 0, more from a near wall's side as |m| grows. The render
 *   side glides each tap to its new direction over a block, and turns the
 *   fill's sums from world axes to the listener's every block (the paths'
 *   rotation, AMB_Rotate). Off, every line of the isotropic fill is as it was.
 */

#include "snd_sp_fill.h"
#include "snd_sp_image.h"
#include "snd_sp_worker.h"
#include "snd_tracer.h"
#include "snd_pathing.h"

#define SP_FILL_TAPS		128			// a slot's taps over the early part, aimed for
#define SP_FILL_MAX_TAPS	256			// with the floor below
#define SP_FILL_MIN_BIN		6			// taps a bin, at least (two a band)
#define SP_FILL_FIRST		0.001f		// s: the first tap, after the direct sound
#define SP_FILL_DENSE		0.05f		// s: the taps' density rises as t squared to here, then stays
#define SP_FILL_TAIL_ONSET	0.02f		// s: the tail's shortest line (rvb_lineMs[0], snd_reverb.c)
// the fill's energy over the field's, per band: calibrated against Steam
// Audio's render through the same decoder, as the median over #204's six
// places of the bins only the fill plays (10 to 100 ms), #212. It takes in
// the decoder's level, the tail's field's normalisation and the band
// filters' shapes (one-pole pairs, wider than Steam Audio's bands)
static const float sp_fillLevel[SND_BANDS] = { 319.9f, 272.3f, 1584.9f };	// +25.0, +24.3, +32.0 dB
#define SP_FILL_SPECULAR	1			// the specular lobe counts from this hit on: the first-order paths are the image sources'
#define SP_FILL_THREADS		4			// the tracer's workers, at most
#define SP_FILL_SEED		0xf111u
#define SP_FILL_SQRT3		1.7320508f	// a plane wave's order-1 terms over its W, N3D
#define SP_FILL_MAX_LEAN	0.99f		// |m| at most: past it every tap would point the same way

typedef struct {
	int		delay;				// samples after the direct sound
	int		band;
	int		bin;
	float	sh[4];				// W, Y, Z, X (N3D), the sign included
} spFillTap_t;

typedef struct {
	vec3_t	listener;
	int		ids[SP_REFL_SLOTS];		// 0: none
	vec3_t	origins[SP_REFL_SLOTS];
	int		ticks;					// the render side's s_reflectionInterval ticks: a new one has every slot traced
	spPoseSet_t	poses;				// the movers' (#229); its first SP_POSESET_BYTES are written
} spFillRequest_t;

typedef struct {
	int		ids[SP_REFL_SLOTS];
	float	energy[SP_REFL_SLOTS][SND_BANDS][SP_FILL_MAX_BINS];
	// with a direction (#253): each slot's taps' order-1 terms (Y, Z, X), world axes
	qboolean	directed;
	float	sh[SP_REFL_SLOTS][SP_FILL_MAX_TAPS][3];
} spFillResult_t;

typedef struct {
	int		traces;
	int		quick;				// of them, for new slots alone
	int64_t	us;
	int		usMax;
	int64_t	sources;
	int		moved;				// traces with the movers placed anew (#229)
	int64_t	placeUs;
	int		movers, moverTris;	// the latest placed
} spFillWorkStats_t;

static struct {
	qboolean		active;
	int				rate;
	float			window;			// s
	int				bins;
	int				lineLen;
	int				windowSamples;
	float			*lines;			// [SP_REFL_SLOTS][2 * lineLen]: each sample twice
	int				numTaps;
	spFillTap_t		taps[SP_FILL_MAX_TAPS];		// the same delays for every slot; signs and directions differ below
	float			slotSign[SP_REFL_SLOTS][SP_FILL_MAX_TAPS];
	int				binTaps[SND_BANDS][SP_FILL_MAX_BINS];

	// render side
	qboolean		running;		// the lines hold the sends of the blocks before
	int				ring;			// samples the band filters still run on after the last slot
	int				pos;
	int				nextId;
	qboolean		opened;			// a slot opened this block: the worker is asked for its field
	int				sinceTick;		// samples since the last s_reflectionInterval tick
	int				ticks;
	struct {
		int			id;
		qboolean	used;
		qboolean	have;			// a field to play
		qboolean	on;				// rendering
		int			quiet;			// samples since the last send
		int			quietBefore;	// the same before this block's
		float		level;			// the send's mean square, smoothed, for the limit
		float		target[SP_FILL_MAX_TAPS];
		float		gain[SP_FILL_MAX_TAPS];
		// with a direction (#253): its taps' order-1 terms, world axes, as
		// SP_FillAim gave them and as they glide there
		qboolean	directed;
		qboolean	shMoving;		// sh glides to shTarget in the next block it plays
		float		shTarget[SP_FILL_MAX_TAPS][3];
		float		sh[SP_FILL_MAX_TAPS][3];
	} s[SP_REFL_SLOTS];
	pthSplit_t		split[SND_BANDS][4];
	float			acc[SND_BANDS][4][SP_MAX_BLOCK];
	float			early[SND_BANDS];	// sp_rs.earlyGain as the last block ended: the next glides from it (#275)
	// with a direction: the sums are in world axes, turned to the listener's
	qboolean		directed;		// the worker's latest fields had a direction
	ambRotator_t	rotator;		// order 1
	float			R[4 * 4];		// the last block's turn
	qboolean		rPrimed;

	// the link
	spFillRequest_t	reqBufs[3];
	spTriple_t		reqLink;
	spFillResult_t	resBufs[3];
	spTriple_t		resLink;

	// worker: the kept job's (or without the sound worker, or under video
	// capture, the game side's)
	spJob_t			job;
	qboolean		capture;		// video capture: the job is let go by the worker, and runs on the game side (#347)
	trScene_t		*scene;
	// the movers (#229): their triangles in their frames, and a scene of
	// them where the poses below put them
	spGeometry_t	*models;
	trScene_t		*over;
	spPoseSet_t		overPoses;
	qboolean		overValid;		// over is of overPoses
	vec3_t			*placedVerts;
	int				(*placedTris)[3];
	int				*placedMats;
	trField_t		fields[SP_REFL_SLOTS];
	spFillRequest_t	req;
	qboolean		haveReq;
	qboolean		due;			// every slot to be traced: a new level, or a tick
	int				ticksDone;		// the request's ticks last seen
	int				doneIds[SP_REFL_SLOTS];
	float			done[SP_REFL_SLOTS][SND_BANDS][SP_FILL_MAX_BINS];
	qboolean		doneDirected;	// done's fields were traced with a direction, and doneSh aimed by it
	float			doneSh[SP_REFL_SLOTS][SP_FILL_MAX_TAPS][3];

	// game side and worker, under lock
	sndMutex_t		lock;
	trScene_t		*pendingScene;
	spGeometry_t	*pendingModels;
	qboolean		scenePending;
	trSettings_t	settings;
	spFillWorkStats_t	stats;
	char			levelDesc[128];
} sp_fill;

static void SP_FillPlaceMovers( void );
static void SP_FillSetModels( spGeometry_t *models );


// =======================================================================
// The taps
// =======================================================================

static unsigned SP_FillRand( unsigned *r ) {
	*r ^= *r << 13;
	*r ^= *r >> 17;
	*r ^= *r << 5;
	return *r;
}

static float SP_FillUnit( unsigned *r ) {
	return ( SP_FillRand( r ) >> 8 ) * ( 1.0f / 16777216.0f );
}

/*
The taps' delays, bands and directions: per 10 ms bin a share of
SP_FILL_TAPS that rises as t squared to SP_FILL_DENSE, at least
SP_FILL_MIN_BIN, at random times within the bin, the bands in turn. Each
slot has signs of its own, so the slots' fills don't add coherently.
*/
static void SP_FillMakeTaps( void ) {
	float w[SP_FILL_MAX_BINS], sum = 0.0f;
	unsigned r = SP_FILL_SEED;
	int k, j, s, n = 0;

	for ( k = 0; k < sp_fill.bins; k++ ) {
		const float t = MIN( ( k + 0.5f ) * TR_BIN_SECONDS, SP_FILL_DENSE );
		w[k] = t * t;
		sum += w[k];
	}
	Com_Memset( sp_fill.binTaps, 0, sizeof( sp_fill.binTaps ) );
	for ( k = 0; k < sp_fill.bins; k++ ) {
		const float t0 = k ? k * TR_BIN_SECONDS : SP_FILL_FIRST, t1 = MIN( ( k + 1 ) * TR_BIN_SECONDS, sp_fill.window );
		int count = MAX( SP_FILL_MIN_BIN, (int)( SP_FILL_TAPS * w[k] / sum + 0.5f ) );
		count = MIN( count, SP_FILL_MAX_TAPS - n );
		for ( j = 0; j < count; j++, n++ ) {
			spFillTap_t *tap = &sp_fill.taps[n];
			const float t = t0 + ( t1 - t0 ) * SP_FillUnit( &r );
			const float z = 2.0f * SP_FillUnit( &r ) - 1.0f, phi = 2.0f * M_PI * SP_FillUnit( &r );
			const float rad = sqrtf( MAX( 0.0f, 1.0f - z * z ) );
			tap->delay = (int)( t * sp_fill.rate );
			tap->band = j % SND_BANDS;
			tap->bin = k;
			tap->sh[0] = 1.0f;
			tap->sh[1] = 1.7320508f * rad * sinf( phi );	// Y
			tap->sh[2] = 1.7320508f * z;					// Z
			tap->sh[3] = 1.7320508f * rad * cosf( phi );	// X
			sp_fill.binTaps[tap->band][k]++;
		}
	}
	sp_fill.numTaps = n;
	for ( s = 0; s < SP_REFL_SLOTS; s++ ) {
		for ( j = 0; j < n; j++ )
			sp_fill.slotSign[s][j] = ( SP_FillRand( &r ) & 1 ) ? 1.0f : -1.0f;
	}
}


/*
The energy's mean direction per band and bin from an order-1 field, world
axes: the order-1 terms over √3 times the order-0 term (the tracer's
orthonormal harmonics, TR_Harmonics: Y, Z, X). Its length is 0 for energy
from all round and 1 for energy from one way.
*/
static void SP_FillMeanDirections( const trField_t *f, spFillField_t *out ) {
	int b, k;
	for ( b = 0; b < SND_BANDS; b++ ) {
		for ( k = 0; k < out->bins; k++ ) {
			const float w = TR_FIELD( f, 0, b, k ) * SP_FILL_SQRT3;
			float *m = out->dir[b][k];
			float len;
			if ( w <= 0.0f ) {
				VectorClear( m );
				continue;
			}
			m[0] = TR_FIELD( f, 3, b, k ) / w;
			m[1] = TR_FIELD( f, 1, b, k ) / w;
			m[2] = TR_FIELD( f, 2, b, k ) / w;
			len = VectorLength( m );
			if ( len > 1.0f )
				VectorScale( m, 1.0f / len, m );		// rounding only: a mean of unit vectors
		}
	}
	out->directed = qtrue;
}


/*
Each tap's direction for a slot's field, as order-1 terms (Y, Z, X), world
axes: the tap's own random direction u leaned toward its band's and bin's
mean direction m, d = normalize( u + k m / |m| ). For u from all round the
mean of d is ( 2 k / 3 ) m / |m| while k <= 1, and ( 1 - 1 / ( 3 k k ) ) m / |m|
beyond, so k is chosen for that mean to be m: the taps' energy then comes
on average from where the field's does. Where |m| is 0, d is u: the fill
as it was.
*/
static void SP_FillAim( const spFillField_t *f, float sh[SP_FILL_MAX_TAPS][3] ) {
	int j;
	for ( j = 0; j < sp_fill.numTaps; j++ ) {
		const spFillTap_t *tap = &sp_fill.taps[j];
		const float *m = f->dir[tap->band][tap->bin];
		const float lean = MIN( VectorLength( m ), SP_FILL_MAX_LEAN );
		vec3_t d;
		d[0] = tap->sh[3] / SP_FILL_SQRT3;		// u, from the tap's terms
		d[1] = tap->sh[1] / SP_FILL_SQRT3;
		d[2] = tap->sh[2] / SP_FILL_SQRT3;
		if ( lean > 1e-4f ) {
			const float k = lean <= 2.0f / 3.0f ? 1.5f * lean : 1.0f / sqrtf( 3.0f * ( 1.0f - lean ) );
			const float len = VectorLength( m );
			VectorMA( d, k / len, m, d );
			if ( VectorNormalize( d ) < 1e-6f )
				VectorScale( m, 1.0f / len, d );		// u opposite m with k 1, so no way at all: m's
		}
		sh[j][0] = SP_FILL_SQRT3 * d[1];		// Y
		sh[j][1] = SP_FILL_SQRT3 * d[2];		// Z
		sh[j][2] = SP_FILL_SQRT3 * d[0];		// X
	}
}


// a slot's tap gains for its field's energy, and with sh (NULL: none) its
// taps' order-1 terms for a field with a direction
static void SP_FillTargets( int slot, const float energy[SND_BANDS][SP_FILL_MAX_BINS], const float (*sh)[3] ) {
	int j;
	for ( j = 0; j < sp_fill.numTaps; j++ ) {
		const spFillTap_t *tap = &sp_fill.taps[j];
		const float e = energy[tap->band][tap->bin];
		sp_fill.s[slot].target[j] = e > 0.0f ? sp_fill.slotSign[slot][j] * sqrtf( sp_fillLevel[tap->band] * e / sp_fill.binTaps[tap->band][tap->bin] ) : 0.0f;
	}
	if ( !sh ) {
		sp_fill.s[slot].directed = qfalse;
		return;
	}
	if ( !sp_fill.s[slot].directed ) {
		// from the isotropic terms it plays now: it glides to the new ones
		for ( j = 0; j < sp_fill.numTaps; j++ ) {
			sp_fill.s[slot].sh[j][0] = sp_fill.taps[j].sh[1];
			sp_fill.s[slot].sh[j][1] = sp_fill.taps[j].sh[2];
			sp_fill.s[slot].sh[j][2] = sp_fill.taps[j].sh[3];
		}
	}
	Com_Memcpy( sp_fill.s[slot].shTarget, sh, sp_fill.numTaps * sizeof( sh[0] ) );
	sp_fill.s[slot].directed = qtrue;
	sp_fill.s[slot].shMoving = qtrue;
}


// =======================================================================
// Worker
// =======================================================================

// the slots' energies from the fields (traced for ids[0..n-1] as listed in slots[])
static void SP_FillPublish( void ) {
	spFillResult_t *out = SP_TripleBack( &sp_fill.resLink );
	Com_Memcpy( out->ids, sp_fill.doneIds, sizeof( out->ids ) );
	Com_Memcpy( out->energy, sp_fill.done, sizeof( out->energy ) );
	out->directed = sp_fill.doneDirected;
	if ( sp_fill.doneDirected )
		Com_Memcpy( out->sh, sp_fill.doneSh, sizeof( out->sh ) );
	SP_TriplePublish( &sp_fill.resLink );
}


// the worker's fields at order (0, or 1 for a direction); qfalse if they
// couldn't be made, and then none are
static qboolean SP_FillFieldsAt( int order ) {
	int i;
	if ( sp_fill.fields[0].data && sp_fill.fields[0].order == order )
		return qtrue;
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		TR_FieldFree( &sp_fill.fields[i] );
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		if ( !TR_FieldAlloc( &sp_fill.fields[i], order, sp_fill.window ) ) {
			while ( --i >= 0 )
				TR_FieldFree( &sp_fill.fields[i] );
			return qfalse;
		}
	}
	return qtrue;
}


static void SP_FillTrace( qboolean onlyNew ) {
	vec3_t sources[SP_REFL_SLOTS];
	int slots[SP_REFL_SLOTS], n = 0, i, j, b;
	trSettings_t set;
	trStats_t st;
	int64_t start;
	int us;

	Snd_Lock( &sp_fill.lock );
	set = sp_fill.settings;
	Snd_Unlock( &sp_fill.lock );
	if ( sp_fill.capture )
		set.threads = 1;		// the tracer on this thread alone, as the rooms' under capture (SP_RoomUpdate)
	if ( !SP_FillFieldsAt( set.order ) ) {
		Com_Memset( sp_fill.doneIds, 0, sizeof( sp_fill.doneIds ) );
		SP_FillPublish();		// no fields: no fill
		return;
	}
	if ( sp_fill.doneDirected != ( set.order > 0 ) ) {
		// the direction was turned on or off: every slot anew, so none keeps the other's terms
		Com_Memset( sp_fill.doneIds, 0, sizeof( sp_fill.doneIds ) );
		sp_fill.doneDirected = set.order > 0;
		onlyNew = qfalse;
	}
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		if ( !sp_fill.req.ids[i] ) {
			sp_fill.doneIds[i] = 0;
			continue;
		}
		if ( onlyNew && sp_fill.doneIds[i] == sp_fill.req.ids[i] )
			continue;
		slots[n] = i;
		VectorCopy( sp_fill.req.origins[i], sources[n] );
		n++;
	}
	if ( !n ) {
		SP_FillPublish();
		return;
	}
	SP_FillPlaceMovers();
	start = Sys_Microseconds();
	Com_Memset( &st, 0, sizeof( st ) );
	TR_TraceOver( sp_fill.scene, sp_fill.over, &set, sp_fill.req.listener, (const vec3_t *)sources, n, sp_fill.fields, &st );
	for ( j = 0; j < n; j++ ) {
		const int s = slots[j];
		for ( b = 0; b < SND_BANDS; b++ ) {
			float e[SPH_ENERGY_BINS];
			TR_FieldOmni( &sp_fill.fields[j], b, e );
			for ( i = 0; i < sp_fill.bins; i++ )
				sp_fill.done[s][b][i] = e[i];
		}
		if ( sp_fill.doneDirected ) {
			spFillField_t f;
			f.bins = sp_fill.bins;
			SP_FillMeanDirections( &sp_fill.fields[j], &f );
			SP_FillAim( &f, sp_fill.doneSh[s] );
		}
		sp_fill.doneIds[s] = sp_fill.req.ids[s];
	}
	SP_FillPublish();
	us = (int)( Sys_Microseconds() - start );
	Snd_Lock( &sp_fill.lock );
	sp_fill.stats.traces++;
	sp_fill.stats.quick += onlyNew;
	sp_fill.stats.us += us;
	sp_fill.stats.usMax = MAX( sp_fill.stats.usMax, us );
	sp_fill.stats.sources += n;
	Snd_Unlock( &sp_fill.lock );
}


static qboolean SP_FillNewSlot( void ) {
	int i;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		if ( sp_fill.req.ids[i] && sp_fill.doneIds[i] != sp_fill.req.ids[i] )
			return qtrue;
	}
	return qfalse;
}


/*
================
SP_FillRun

The kept job's run (#253): the level's scene if a new one waits, the
render side's latest request, then a trace of every slot if one is due (a
new level, or a tick of s_reflectionInterval since the last), else of the
slots that are new. On the sound worker, or without it on the game side.
================
*/
static void SP_FillRun( spJob_t *job ) {
	const spFillRequest_t *req;
	trScene_t *old = NULL;
	spGeometry_t *models = NULL;
	qboolean swapped = qfalse;

	(void)job;
	Snd_Lock( &sp_fill.lock );
	if ( sp_fill.scenePending ) {
		old = sp_fill.scene;
		sp_fill.scene = sp_fill.pendingScene;
		sp_fill.pendingScene = NULL;
		models = sp_fill.pendingModels;
		sp_fill.pendingModels = NULL;
		swapped = qtrue;
		sp_fill.scenePending = qfalse;
		Com_Memset( sp_fill.doneIds, 0, sizeof( sp_fill.doneIds ) );
		Com_Memset( sp_fill.done, 0, sizeof( sp_fill.done ) );
		sp_fill.due = qtrue;
	}
	Snd_Unlock( &sp_fill.lock );
	TR_FreeScene( &old );
	if ( swapped )
		SP_FillSetModels( models );		// the job's own: freed and allocated outside the lock

	req = SP_TripleTake( &sp_fill.reqLink );
	if ( req ) {
		sp_fill.req = *req;
		sp_fill.haveReq = qtrue;
	}
	if ( !sp_fill.haveReq )
		return;
	if ( sp_fill.req.ticks != sp_fill.ticksDone ) {
		sp_fill.ticksDone = sp_fill.req.ticks;
		sp_fill.due = qtrue;
	}
	if ( sp_fill.due || ( sp_fill.scene && SP_FillNewSlot() ) ) {
		if ( sp_fill.scene ) {
			SP_FillTrace( !sp_fill.due );
		} else {
			Com_Memset( sp_fill.doneIds, 0, sizeof( sp_fill.doneIds ) );
			SP_FillPublish();		// no level: no fill
		}
		sp_fill.due = qfalse;
	}
}


// =======================================================================
// Game side
// =======================================================================

qboolean SP_FillInit( int rate, float window ) {
	int i;

	SP_FillShutdown();
	window = Com_Clamp( TR_BIN_SECONDS, SP_FILL_MAX_WINDOW, window );
	Com_Memset( &sp_fill, 0, sizeof( sp_fill ) );
	sp_fill.rate = rate;
	sp_fill.window = window;
	sp_fill.windowSamples = (int)ceilf( window * rate );
	for ( sp_fill.lineLen = 1024; sp_fill.lineLen < sp_fill.windowSamples + SP_MAX_BLOCK + 4; sp_fill.lineLen *= 2 )
		;
	sp_fill.lines = calloc( SP_REFL_SLOTS * 2 * sp_fill.lineLen, sizeof( float ) );
	if ( !sp_fill.lines )
		return qfalse;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		if ( !TR_FieldAlloc( &sp_fill.fields[i], 0, window ) ) {
			while ( --i >= 0 )
				TR_FieldFree( &sp_fill.fields[i] );
			free( sp_fill.lines );
			sp_fill.lines = NULL;
			return qfalse;
		}
	}
	// the field's own count of bins, so the energies copied from it are all set
	sp_fill.bins = MIN( sp_fill.fields[0].bins, SP_FILL_MAX_BINS );
	SP_FillMakeTaps();
	AMB_InitRotator( &sp_fill.rotator, 1 );
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		sp_fill.s[i].quiet = sp_fill.s[i].quietBefore = sp_fill.lineLen;		// calloc'd: silent
	for ( i = 0; i < SND_BANDS * 4; i++ )
		PTH_InitSplit( &sp_fill.split[0][0] + i, (float)rate );
	SP_TripleInit( &sp_fill.reqLink, &sp_fill.reqBufs[0], &sp_fill.reqBufs[1], &sp_fill.reqBufs[2] );
	SP_TripleInit( &sp_fill.resLink, &sp_fill.resBufs[0], &sp_fill.resBufs[1], &sp_fill.resBufs[2] );
	sp_fill.settings.rays = 2048;
	sp_fill.settings.bounces = 8;
	sp_fill.settings.duration = window;
	sp_fill.settings.order = 0;
	sp_fill.settings.minDistance = 1.0f;		// Steam Audio's, as #188
	sp_fill.settings.air[0] = TR_AIR_LOW;
	sp_fill.settings.air[1] = TR_AIR_MID;
	sp_fill.settings.air[2] = TR_AIR_HIGH;
	sp_fill.settings.seed = SP_FILL_SEED;
	sp_fill.settings.threads = MIN( TR_DefaultThreads(), SP_FILL_THREADS );
	sp_fill.settings.specularFrom = SP_FILL_SPECULAR;
	sp_fill.due = qtrue;
	Q_strncpyz( sp_fill.levelDesc, "no level", sizeof( sp_fill.levelDesc ) );

	Snd_MutexInit( &sp_fill.lock );
	sp_fill.job.run = SP_FillRun;
	SP_WorkerKeep( &sp_fill.job );		// the sound worker started first (SP_RoomInit)
	sp_fill.active = qtrue;
	Com_Printf( "early fill: %.0f ms in %i bins, %i taps a slot\n", window * 1000.0f, sp_fill.bins, sp_fill.numTaps );
	return qtrue;
}


void SP_FillShutdown( void ) {
	int i;
	if ( !sp_fill.active )
		return;
	SP_WorkerRelease( &sp_fill.job );		// its run in progress finished: nothing below is in use
	Snd_MutexDestroy( &sp_fill.lock );
	TR_FreeScene( &sp_fill.scene );
	TR_FreeScene( &sp_fill.pendingScene );
	SP_FreeGeometry( sp_fill.pendingModels );
	sp_fill.pendingModels = NULL;
	SP_FillSetModels( NULL );
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		TR_FieldFree( &sp_fill.fields[i] );
	free( sp_fill.lines );
	sp_fill.lines = NULL;
	sp_fill.active = qfalse;
}


qboolean SP_FillActive( void ) {
	return sp_fill.active;
}


static trScene_t *SP_FillSceneOf( const vec3_t *verts, const int (*tris)[3], const int *materials, int numTris ) {
	float absorption[SP_NUM_MATERIALS][SND_BANDS], scattering[SP_NUM_MATERIALS];
	int i, b;
	for ( i = 0; i < SP_NUM_MATERIALS; i++ ) {
		for ( b = 0; b < SND_BANDS; b++ )
			absorption[i][b] = spg_acoustics[i].absorption[b];
		scattering[i] = spg_acoustics[i].scattering;
	}
	return TR_BuildScene( verts, tris, materials, numTris, (const float (*)[SND_BANDS])absorption, scattering, SP_NUM_MATERIALS );
}

static trScene_t *SP_FillScene( const spGeometry_t *geom ) {
	return SP_FillSceneOf( (const vec3_t *)geom->verts, (const int (*)[3])geom->tris, geom->materials, geom->numTris );
}


// a scene of geom's inline models where poses put them (#229); NULL for none
static trScene_t *SP_FillMoverScene( const spGeometry_t *models, const spPoseSet_t *poses, vec3_t *verts, int (*tris)[3], int *mats ) {
	const int n = SP_PlaceModels( models, poses, verts, tris, mats );
	return n ? SP_FillSceneOf( (const vec3_t *)verts, (const int (*)[3])tris, mats, n ) : NULL;
}


// the worker's scene of the movers, placed anew when the request's poses differ
static void SP_FillPlaceMovers( void ) {
	const spPoseSet_t *poses = &sp_fill.req.poses;
	int64_t start;
	if ( !sp_fill.models ) {
		TR_FreeScene( &sp_fill.over );
		return;
	}
	if ( sp_fill.overValid && !memcmp( poses, &sp_fill.overPoses, SP_POSESET_BYTES( poses ) ) )
		return;
	start = Sys_Microseconds();
	TR_FreeScene( &sp_fill.over );
	sp_fill.over = SP_FillMoverScene( sp_fill.models, poses, sp_fill.placedVerts, sp_fill.placedTris, sp_fill.placedMats );
	Com_Memcpy( &sp_fill.overPoses, poses, SP_POSESET_BYTES( poses ) );
	sp_fill.overValid = qtrue;
	Snd_Lock( &sp_fill.lock );
	sp_fill.stats.moved++;
	sp_fill.stats.placeUs += Sys_Microseconds() - start;
	sp_fill.stats.movers = poses->num;
	sp_fill.stats.moverTris = TR_SceneTris( sp_fill.over );
	Snd_Unlock( &sp_fill.lock );
}


// the worker's copy of the movers and its scratch for placing them
static void SP_FillSetModels( spGeometry_t *models ) {
	int numVerts = 0, numTris;
	SP_FreeGeometry( sp_fill.models );
	free( sp_fill.placedVerts );
	free( sp_fill.placedTris );
	free( sp_fill.placedMats );
	sp_fill.placedVerts = NULL;
	sp_fill.placedTris = NULL;
	sp_fill.placedMats = NULL;
	TR_FreeScene( &sp_fill.over );
	sp_fill.overValid = qfalse;
	sp_fill.models = models;
	numTris = SP_ModelTris( models, &numVerts );
	if ( numTris ) {
		sp_fill.placedVerts = malloc( numVerts * sizeof( *sp_fill.placedVerts ) );
		sp_fill.placedTris = malloc( numTris * sizeof( *sp_fill.placedTris ) );
		sp_fill.placedMats = malloc( numTris * sizeof( *sp_fill.placedMats ) );
	}
}


void SP_FillSetLevel( const spGeometry_t *geom ) {
	const int64_t t0 = Sys_Microseconds();
	trScene_t *scene;
	spGeometry_t *models;
	if ( !sp_fill.active )
		return;
	scene = geom ? SP_FillScene( geom ) : NULL;
	models = scene ? SP_CopyModels( geom ) : NULL;
	Snd_Lock( &sp_fill.lock );
	TR_FreeScene( &sp_fill.pendingScene );
	SP_FreeGeometry( sp_fill.pendingModels );
	sp_fill.pendingScene = scene;
	sp_fill.pendingModels = models;
	sp_fill.scenePending = qtrue;
	Q_strncpyz( sp_fill.levelDesc, scene ? va( "%s: %i triangles, %.0f kB, built in %.1f ms", geom->name, TR_SceneTris( scene ),
		TR_SceneBytes( scene ) / 1024.0, ( Sys_Microseconds() - t0 ) / 1000.0 ) : "no level", sizeof( sp_fill.levelDesc ) );
	Snd_Unlock( &sp_fill.lock );
	SP_WorkerAsk( &sp_fill.job );		// the job takes the scene, and traces every slot
}


/*
Video capture starts or stops (#347). While it runs, the job isn't the
sound worker's: the game side runs it when the render side has asked
(SP_FillUpdate), in step with the capture's frames, on one thread. The
capture starts the job's state afresh, so it doesn't depend on when live
play's runs fell: no request, every slot new, a trace of every slot due,
the ticks counted from the first block, and no request or answer left in
the links. Game side, with the render side stopped (SP_StopThread).
*/
void SP_FillSetCapture( qboolean capture ) {
	if ( !sp_fill.active || sp_fill.capture == capture )
		return;
	if ( capture ) {
		SP_WorkerRelease( &sp_fill.job );		// waits for a run under way
		SP_TripleTake( &sp_fill.reqLink );
		SP_TripleTake( &sp_fill.resLink );
		sp_fill.haveReq = qfalse;
		Com_Memset( sp_fill.doneIds, 0, sizeof( sp_fill.doneIds ) );
		sp_fill.due = qtrue;
		sp_fill.sinceTick = 0;
		sp_fill.ticksDone = sp_fill.ticks;
		sp_fill.capture = qtrue;
	} else {
		sp_fill.capture = qfalse;		// before the worker can run it again
		SP_WorkerKeep( &sp_fill.job );		// drops an ask the game side hadn't run
		SP_WorkerAsk( &sp_fill.job );		// so the worker runs it now
	}
}


// without the sound worker, or under video capture, the job here when the
// render side has asked for it
void SP_FillUpdate( void ) {
	if ( sp_fill.active )
		SP_WorkerRunAsked( &sp_fill.job );
}


void SP_FillSetSettings( int rays, int bounces, int specularFrom, qboolean direction ) {
	if ( !sp_fill.active )
		return;
	Snd_Lock( &sp_fill.lock );
	sp_fill.settings.rays = MAX( rays, 1 );
	sp_fill.settings.bounces = MAX( bounces, 1 );
	sp_fill.settings.specularFrom = specularFrom;
	sp_fill.settings.order = direction ? 1 : 0;		// order 1 carries the direction (#253)
	Snd_Unlock( &sp_fill.lock );
}


void SP_FillDescribe( const spStats_t *st ) {
	spFillWorkStats_t ws;
	trSettings_t set;
	char desc[sizeof( sp_fill.levelDesc )];
	if ( !sp_fill.active )
		return;
	Snd_Lock( &sp_fill.lock );
	ws = sp_fill.stats;
	Com_Memset( &sp_fill.stats, 0, sizeof( sp_fill.stats ) );
	set = sp_fill.settings;
	Q_strncpyz( desc, sp_fill.levelDesc, sizeof( desc ) );
	Snd_Unlock( &sp_fill.lock );
	Com_Printf( "early fill: %s\n", desc );
	Com_Printf( "early fill: %.0f ms, %i taps a slot, traced %s every %i ms with %i rays, %i bounces, on %i threads, the specular lobe from hit %i\n",
		sp_fill.window * 1000.0f, sp_fill.numTaps, sp_fill.job.kept ? "on the sound worker" : "on the main thread",
		MAX( sp_rs.reflInterval, 1 ), set.rays, set.bounces, set.threads, set.specularFrom + 1 );
	if ( set.order > 0 )
		Com_Printf( "early fill: the taps lean toward the field's direction (s_reflectionFillDirection 1), turned to the listener every block\n" );
	if ( ws.traces )
		Com_Printf( "early fill: since the last s_info, %i traces (%i for new slots alone), mean %.2f ms (longest %.2f ms), %.1f slots a trace\n",
			ws.traces, ws.quick, (double)ws.us / ws.traces / 1000.0, ws.usMax / 1000.0, (double)ws.sources / ws.traces );
	if ( ws.moved )
		Com_Printf( "early fill: movers placed anew for %i traces, mean %.0f us; the latest %i movers, %i triangles\n",
			ws.moved, (double)ws.placeUs / ws.moved, ws.movers, ws.moverTris );
	if ( st->fillBlocks )
		Com_Printf( "early fill: render %.2f us per block, longest %i us (%i blocks), %.1f slots and %.0f taps a block, at most %i taps (s_reflectionFillMaxTaps %i)\n",
			(double)st->fillUs / st->fillBlocks, st->fillUsMax, st->fillBlocks, (double)st->fillSlots / st->fillBlocks,
			(double)st->fillTaps / st->fillBlocks, st->fillTapsMax, sp_rs.fillMaxTaps );
}


qboolean SP_FillTestField( const char *map, const vec3_t listener, const vec3_t source, const spPoseSet_t *poses,
		spFillField_t *out ) {
	spGeometry_t *geom;
	trScene_t *scene, *over = NULL;
	trField_t field;
	trSettings_t set;
	trStats_t st;
	float e[SPH_ENERGY_BINS];
	int b, i;

	if ( !sp_fill.active || !map[0] )
		return qfalse;
	geom = SP_LoadMapGeometry( map );
	scene = geom ? SP_FillScene( geom ) : NULL;
	if ( scene && poses ) {
		// the movers where they are now (#229)
		int numVerts = 0;
		const int numTris = SP_ModelTris( geom, &numVerts );
		vec3_t *verts = malloc( MAX( numVerts, 1 ) * sizeof( *verts ) );
		int (*tris)[3] = malloc( MAX( numTris, 1 ) * sizeof( *tris ) );
		int *mats = malloc( MAX( numTris, 1 ) * sizeof( *mats ) );
		over = SP_FillMoverScene( geom, poses, verts, tris, mats );
		free( verts );
		free( tris );
		free( mats );
	}
	SP_FreeGeometry( geom );
	if ( !scene )
		return qfalse;
	Snd_Lock( &sp_fill.lock );
	set = sp_fill.settings;
	Snd_Unlock( &sp_fill.lock );
	Com_Memset( &field, 0, sizeof( field ) );
	if ( !TR_FieldAlloc( &field, set.order, sp_fill.window ) ) {
		TR_FreeScene( &scene );
		return qfalse;
	}
	Com_Memset( &st, 0, sizeof( st ) );
	TR_TraceOver( scene, over, &set, listener, (const vec3_t *)source, 1, &field, &st );
	for ( b = 0; b < SND_BANDS; b++ ) {
		TR_FieldOmni( &field, b, e );
		for ( i = 0; i < sp_fill.bins; i++ )
			out->energy[b][i] = e[i];
	}
	out->bins = sp_fill.bins;
	out->directed = qfalse;
	if ( set.order > 0 ) {
		// the direction, and for the test its mean over the bins weighted by
		// their energy, per band (world axes: the test's listener faces +x)
		SP_FillMeanDirections( &field, out );
		for ( b = 0; b < SND_BANDS; b++ ) {
			vec3_t m = { 0.0f, 0.0f, 0.0f };
			float sum = 0.0f;
			for ( i = 0; i < out->bins; i++ ) {
				VectorMA( m, out->energy[b][i], out->dir[b][i], m );
				sum += out->energy[b][i];
			}
			if ( sum > 0.0f )
				VectorScale( m, 1.0f / sum, m );
			Com_Printf( "reflectiontest: early fill direction band %i: %.3f %.3f %.3f (x, y, z: the energy's mean)\n", b, m[0], m[1], m[2] );
		}
	}
	TR_FieldFree( &field );
	TR_FreeScene( &scene );
	TR_FreeScene( &over );
	return qtrue;
}


// =======================================================================
// Render side
// =======================================================================

float SP_FillTailDelay( void ) {
	return sp_fill.active && sp_rs.fill ? MAX( sp_fill.window - SP_FILL_TAIL_ONSET, 0.0f ) : 0.0f;
}

float SP_FillTailLevel( float decay ) {
	const float d = SP_FillTailDelay();
	return d > 0.0f ? expf( -13.815511f * d / MAX( decay, 0.01f ) ) : 1.0f;		// ln( 10^6 ): 60 dB of energy
}


static float *SP_FillLine( int slot ) {
	return sp_fill.lines + slot * 2 * sp_fill.lineLen;
}

// what a slot's line holds, delay samples before this block, for the block
static const float *SP_FillRead( int slot, int delay ) {
	return SP_FillLine( slot ) + ( ( sp_fill.pos - delay ) & ( sp_fill.lineLen - 1 ) );
}


void SP_FillSend( int slot, qboolean used, const float *in ) {
	float *line;
	float ms = 0.0f;
	int i;

	if ( !sp_fill.active || slot < 0 || slot >= SP_REFL_SLOTS )
		return;
	if ( !sp_fill.running ) {
		// it was off (or a test ran): what the lines hold is old, and every
		// slot in use takes a new id, its place's field to come from the
		// worker. Only the lines that may hold sound are cleared
		for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
			if ( sp_fill.s[i].quiet < sp_fill.lineLen )
				Com_Memset( SP_FillLine( i ), 0, 2 * sp_fill.lineLen * sizeof( float ) );
			sp_fill.s[i].quiet = sp_fill.s[i].quietBefore = sp_fill.lineLen;
			sp_fill.s[i].on = sp_fill.s[i].have = sp_fill.s[i].used = qfalse;
			sp_fill.s[i].id = 0;
		}
		for ( i = 0; i < SND_BANDS * 4; i++ )
			( &sp_fill.split[0][0] )[i].lp1 = ( &sp_fill.split[0][0] )[i].lp2 = 0.0f;
		// the bands start silent, so at the early part's tone and strength
		// as they are now, with nothing to glide from (#275)
		Com_Memcpy( sp_fill.early, sp_rs.earlyGain, sizeof( sp_fill.early ) );
		sp_fill.ring = 0;
		sp_fill.sinceTick = 0;
		sp_fill.running = qtrue;
	}
	if ( used && !sp_fill.s[slot].used ) {
		// a slot opening: a new place, whose field comes with its own id
		if ( ++sp_fill.nextId <= 0 )
			sp_fill.nextId = 1;
		sp_fill.s[slot].id = sp_fill.nextId;
		sp_fill.s[slot].have = qfalse;
		sp_fill.opened = qtrue;
	}
	sp_fill.s[slot].used = used;
	if ( !used )
		sp_fill.s[slot].id = 0;
	line = SP_FillLine( slot );
	sp_fill.s[slot].quietBefore = sp_fill.s[slot].quiet;
	for ( i = 0; i < sp_block; i++ ) {
		const int k = ( sp_fill.pos + i ) & ( sp_fill.lineLen - 1 );
		const float x = in ? in[i] : 0.0f;
		line[k] = line[k + sp_fill.lineLen] = x;
		ms += x * x;
	}
	if ( ms > 0.0f )
		sp_fill.s[slot].quiet = 0;
	else
		sp_fill.s[slot].quiet = MIN( sp_fill.s[slot].quiet + sp_block, sp_fill.lineLen );
	sp_fill.s[slot].level += 0.1f * ( ms / sp_block - sp_fill.s[slot].level );
}


const float *SP_FillTailIn( int slot, const float *in ) {
	const int d = (int)( SP_FillTailDelay() * sp_fill.rate );
	if ( d <= 0 || !sp_fill.running )
		return in;
	if ( sp_fill.s[slot].quiet >= d + sp_block )
		return NULL;		// all of the delayed block is silence
	return SP_FillRead( slot, d );
}


// one tap of a slot into its band's sums, its gain gliding from g0 to g1;
// yzx: its order-1 terms (Y, Z, X), the tap's own (sh + 1) or, with a
// direction, the slot's while they hold
static void SP_FillTap( const spFillTap_t *tap, const float *yzx, const float *in, float g0, float g1, int n ) {
	float x[SP_MAX_BLOCK];
	const float dg = ( g1 - g0 ) / n;
	float *a0 = sp_fill.acc[tap->band][0], *a1 = sp_fill.acc[tap->band][1], *a2 = sp_fill.acc[tap->band][2], *a3 = sp_fill.acc[tap->band][3];
	const float w = tap->sh[0], y = yzx[0], z = yzx[1], xx = yzx[2];
	int i;
	for ( i = 0; i < n; i++ )
		x[i] = in[i] * ( g0 + dg * (float)( i + 1 ) );
	for ( i = 0; i < n; i++ ) {
		a0[i] += x[i] * w;
		a1[i] += x[i] * y;
		a2[i] += x[i] * z;
		a3[i] += x[i] * xx;
	}
}


// the same for a tap with a direction (#253) in the block after a new
// trace: its order-1 terms (Y, Z, X, world axes) glide from sh0 to sh1 over
// the block with its gain
static void SP_FillTapDir( const spFillTap_t *tap, const float *in, float g0, float g1, const float *sh0, const float *sh1, int n ) {
	float x[SP_MAX_BLOCK];
	const float dg = ( g1 - g0 ) / n;
	const float dy = ( sh1[0] - sh0[0] ) / n, dz = ( sh1[1] - sh0[1] ) / n, dx = ( sh1[2] - sh0[2] ) / n;
	float *a0 = sp_fill.acc[tap->band][0], *a1 = sp_fill.acc[tap->band][1], *a2 = sp_fill.acc[tap->band][2], *a3 = sp_fill.acc[tap->band][3];
	int i;
	for ( i = 0; i < n; i++ )
		x[i] = in[i] * ( g0 + dg * (float)( i + 1 ) );
	for ( i = 0; i < n; i++ ) {
		const float k = (float)( i + 1 );
		a0[i] += x[i] * tap->sh[0];
		a1[i] += x[i] * ( sh0[0] + dy * k );
		a2[i] += x[i] * ( sh0[1] + dz * k );
		a3[i] += x[i] * ( sh0[2] + dx * k );
	}
}


// with a direction, the sums from world axes to the listener's, the turn
// gliding from the last block's to this one's
static void SP_FillTurn( void ) {
	float R[4 * 4], turned[4][SP_MAX_BLOCK], m[3][3];
	float *in[4], *out[4];
	int b, c;
	for ( c = 0; c < 3; c++ )
		VectorCopy( sp_listener.axis[c], m[c] );
	AMB_Rotation( &sp_fill.rotator, (const float (*)[3])m, R );
	if ( !sp_fill.rPrimed ) {
		Com_Memcpy( sp_fill.R, R, sizeof( R ) );
		sp_fill.rPrimed = qtrue;
	}
	for ( b = 0; b < SND_BANDS; b++ ) {
		for ( c = 0; c < 4; c++ ) {
			in[c] = sp_fill.acc[b][c];
			out[c] = turned[c];
		}
		AMB_Rotate( 4, sp_fill.R, R, (const float *const *)in, out, sp_block );
		for ( c = 0; c < 4; c++ )
			Com_Memcpy( sp_fill.acc[b][c], turned[c], sp_block * sizeof( float ) );
	}
	Com_Memcpy( sp_fill.R, R, sizeof( R ) );
}


/*
================
SP_FillMix

The worker's latest fields, every slot's fill into its bands' sums, the
sums band-limited into field (the tail's W, Y, Z, X), then the slots'
places out to the worker, which is asked for a trace at each tick of
s_reflectionInterval and when a slot has opened, and the lines on a block.
Render side.
================
*/
void SP_FillMix( float *const *field ) {
	const int64_t t0 = Sys_Microseconds();
	const spFillResult_t *res;
	spFillRequest_t *req;
	const int interval = MAX( sp_rs.reflInterval * sp_fill.rate / 1000, 1 );		// samples
	int order[SP_REFL_SLOTS], numOrder = 0, budget, want = 0, room, taps = 0, slots = 0;
	qboolean wanted[SP_REFL_SLOTS], ask;
	int i, j, b, c, s;

	if ( !sp_fill.active || !sp_fill.running )
		return;
	res = SP_TripleTake( &sp_fill.resLink );
	if ( res ) {
		for ( s = 0; s < SP_REFL_SLOTS; s++ ) {
			if ( sp_fill.s[s].id <= 0 || res->ids[s] != sp_fill.s[s].id )		// -1: s_reflectionTest's own field
				continue;
			SP_FillTargets( s, res->energy[s], res->directed ? (const float (*)[3])res->sh[s] : NULL );
			if ( !sp_fill.s[s].have ) {
				Com_Memcpy( sp_fill.s[s].gain, sp_fill.s[s].target, sp_fill.numTaps * sizeof( float ) );
				if ( sp_fill.s[s].directed )
					Com_Memcpy( sp_fill.s[s].sh, sp_fill.s[s].shTarget, sizeof( sp_fill.s[s].sh ) );
			}
			sp_fill.s[s].have = qtrue;
		}
		sp_fill.directed = res->directed;
	}

	// the slots that can be heard, loudest first, as many as the limit takes
	for ( s = 0; s < SP_REFL_SLOTS; s++ ) {
		if ( sp_fill.s[s].have && sp_fill.s[s].quiet < sp_fill.windowSamples + sp_block ) {
			for ( i = numOrder; i > 0 && sp_fill.s[order[i - 1]].level < sp_fill.s[s].level; i-- )
				order[i] = order[i - 1];
			order[i] = s;
			numOrder++;
		} else {
			sp_fill.s[s].on = qfalse;
		}
	}
	// as the image sources' taps (#190): the loudest are wanted; one playing
	// and not wanted fades out over the block, and one not playing starts
	// only where the slots playing leave room, so no block renders more
	budget = sp_rs.fillMaxTaps > 0 ? sp_rs.fillMaxTaps : SP_REFL_SLOTS * SP_FILL_MAX_TAPS;
	room = budget;
	for ( i = 0; i < numOrder; i++ ) {
		wanted[i] = want + sp_fill.numTaps <= budget;
		want += wanted[i] ? sp_fill.numTaps : 0;
		if ( sp_fill.s[order[i]].on )
			room -= sp_fill.numTaps;
	}

	Com_Memset( sp_fill.acc, 0, sizeof( sp_fill.acc ) );
	for ( i = 0; i < numOrder; i++ ) {
		const int slot = order[i];
		float *g = sp_fill.s[slot].gain;
		const float *tg = sp_fill.s[slot].target;
		if ( !sp_fill.s[slot].on ) {
			if ( !wanted[i] || room < sp_fill.numTaps )
				continue;
			room -= sp_fill.numTaps;
		}
		if ( !sp_fill.s[slot].on && sp_fill.s[slot].quietBefore >= sp_fill.windowSamples ) {
			// starting on silence: whole at once, the sound brings it in
			Com_Memcpy( g, tg, sp_fill.numTaps * sizeof( float ) );
		} else if ( !sp_fill.s[slot].on ) {
			Com_Memset( g, 0, sp_fill.numTaps * sizeof( float ) );		// fades in over the block
		}
		for ( j = 0; j < sp_fill.numTaps; j++ ) {
			const float to = wanted[i] ? tg[j] : 0.0f;
			if ( sp_fill.s[slot].directed && sp_fill.s[slot].shMoving ) {
				SP_FillTapDir( &sp_fill.taps[j], SP_FillRead( slot, sp_fill.taps[j].delay ), g[j], to,
					sp_fill.s[slot].sh[j], sp_fill.s[slot].shTarget[j], sp_block );
				VectorCopy( sp_fill.s[slot].shTarget[j], sp_fill.s[slot].sh[j] );
			} else {
				SP_FillTap( &sp_fill.taps[j], sp_fill.s[slot].directed ? sp_fill.s[slot].sh[j] : sp_fill.taps[j].sh + 1,
					SP_FillRead( slot, sp_fill.taps[j].delay ), g[j], to, sp_block );
			}
			g[j] = to;
		}
		sp_fill.s[slot].shMoving = qfalse;		// there now
		sp_fill.s[slot].on = wanted[i];
		taps += sp_fill.numTaps;
		slots++;
	}

	// each band's sums band-limited, into the field
	// they run on after the last slot until their state has rung out
	if ( slots )
		sp_fill.ring = sp_fill.rate / 10;
	else if ( sp_fill.ring > 0 )
		sp_fill.ring -= sp_block;
	// each band at the early part's tone and strength (#275), gliding over
	// the block, as the image sources' taps do, from the setting the last
	// block ended with. That is kept in silent blocks too, so a change made
	// while the bands are silent applies at once when they next play: coming
	// from silence, they have nothing to click
	if ( slots || sp_fill.ring > 0 ) {
		if ( sp_fill.directed )
			SP_FillTurn();
		else
			sp_fill.rPrimed = qfalse;
		for ( c = 0; c < 4; c++ ) {
			for ( b = 0; b < SND_BANDS; b++ ) {
				pthSplit_t *sp = &sp_fill.split[b][c];
				const float *x = sp_fill.acc[b][c];
				float *out = field[c];
				const float a1 = sp->a1, a2 = sp->a2;
				const float g0 = sp_fill.early[b], dg = ( sp_rs.earlyGain[b] - g0 ) / sp_block;
				float lp1 = sp->lp1, lp2 = sp->lp2;
				for ( i = 0; i < sp_block; i++ ) {
					float rest;
					lp1 += a1 * ( x[i] - lp1 );
					rest = x[i] - lp1;
					lp2 += a2 * ( rest - lp2 );
					out[i] += ( g0 + dg * i ) * ( b == 0 ? lp1 : b == 1 ? lp2 : rest - lp2 );
				}
				// flush below any sound, as SP_ImageSplit does
				sp->lp1 = fabsf( lp1 ) < 1e-20f ? 0.0f : lp1;
				sp->lp2 = fabsf( lp2 ) < 1e-20f ? 0.0f : lp2;
			}
		}
	} else {
		sp_fill.rPrimed = qfalse;		// the next turn starts from where the listener faces then
	}
	Com_Memcpy( sp_fill.early, sp_rs.earlyGain, sizeof( sp_fill.early ) );

	// every slot traced at each tick, phase kept so they come every
	// s_reflectionInterval of sound on average; a slot that opened, at once
	ask = sp_fill.opened;
	sp_fill.opened = qfalse;
	sp_fill.sinceTick += sp_block;
	if ( sp_fill.sinceTick >= interval ) {
		sp_fill.sinceTick %= interval;
		sp_fill.ticks = ( sp_fill.ticks + 1 ) & 0x7fffffff;
		ask = qtrue;
	}
	req = SP_TripleBack( &sp_fill.reqLink );
	VectorCopy( sp_listener.origin, req->listener );
	for ( s = 0; s < SP_REFL_SLOTS; s++ ) {
		req->ids[s] = MAX( sp_fill.s[s].id, 0 );		// the test's slot is not traced
		VectorCopy( sp_refl[s].origin, req->origins[s] );
	}
	req->ticks = sp_fill.ticks;
	Com_Memcpy( &req->poses, &sp_moverPoses, SP_POSESET_BYTES( &sp_moverPoses ) );
	SP_TriplePublish( &sp_fill.reqLink );
	if ( ask )
		SP_WorkerAsk( &sp_fill.job );		// after the publish, so the job finds this request: no lock, no allocation
	sp_fill.pos = ( sp_fill.pos + sp_block ) & ( sp_fill.lineLen - 1 );

	{
		const int us = (int)( Sys_Microseconds() - t0 );
		sp_stats.fillUs += us;
		sp_stats.fillUsMax = MAX( sp_stats.fillUsMax, us );
	}
	sp_stats.fillBlocks++;
	sp_stats.fillSlots += slots;
	sp_stats.fillTaps += taps;
	sp_stats.fillTapsMax = MAX( sp_stats.fillTapsMax, taps );
}


// the fill is off this block: its lines are let go
void SP_FillIdle( void ) {
	sp_fill.running = qfalse;
}


void SP_FillTestSet( int slot, const spFillField_t *field ) {
	static float sh[SP_FILL_MAX_TAPS][3];
	int s;
	if ( !sp_fill.active )
		return;
	sp_fill.running = qfalse;
	SP_FillSend( slot, qfalse, NULL );		// clears every line
	for ( s = 0; s < SP_REFL_SLOTS; s++ )
		sp_fill.s[s].have = sp_fill.s[s].on = sp_fill.s[s].directed = qfalse;
	sp_fill.s[slot].used = qtrue;
	sp_fill.s[slot].id = -1;		// no worker's field replaces it
	if ( field->directed )
		SP_FillAim( field, sh );
	SP_FillTargets( slot, field->energy, field->directed ? (const float (*)[3])sh : NULL );
	Com_Memcpy( sp_fill.s[slot].gain, sp_fill.s[slot].target, sp_fill.numTaps * sizeof( float ) );
	if ( field->directed )
		Com_Memcpy( sp_fill.s[slot].sh, sp_fill.s[slot].shTarget, sizeof( sp_fill.s[slot].sh ) );
	sp_fill.directed = field->directed;
	sp_fill.rPrimed = qfalse;
	sp_fill.s[slot].have = qtrue;
	sp_fill.s[slot].quiet = sp_fill.s[slot].quietBefore = sp_fill.lineLen;
	sp_fill.s[slot].level = 1.0f;
}


qboolean SP_FillTailPending( int slot ) {
	const int d = (int)( SP_FillTailDelay() * sp_fill.rate );
	return d > 0 && sp_fill.running && sp_fill.s[slot].quiet < d + sp_block;
}
