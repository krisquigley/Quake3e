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
 * with the image sources (#16)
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
 * - order 3 (#344, s_reflectionFillDirection 2): the worker traces the
 *   field at order 3 over the early part, and gives each tap a direction
 *   from that band's and bin's order-3 distribution of energy, among the 24
 *   directions of a spherical 7-design (SP_FillPoints): for each design
 *   direction p its energy P(p), the field's order-3 terms there (negative
 *   lobes cut to 0), and the taps of a band and bin take directions in
 *   turn so that together their order-3 terms follow P's (herding, #363),
 *   so they share out the bin's energy as the field does. The design
 *   integrates order 3 times order 3 exactly, so 24 directions weighted by
 *   P(p) have the field's own order-3 terms. Each direction's
 *   taps are summed per band and band-limited, the 24 sums encoded at order
 *   3 for where each direction lies from the listener this block (gliding
 *   from the last block's) and added into an Ambisonic bus: hoa5's, before
 *   it is decoded (SP_FillMixBus, called by the mixer before the bus), or
 *   with the MagLS decoder the image sources' order-3 early bus. The taps
 *   are the decorrelated signals: each is the send at its own delay and
 *   sign, and no tap feeds two directions but while it glides from one to
 *   another after a new trace. Without either bus it plays as 1 (the
 *   order-3 field's order-1 terms give the mean direction).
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
#define SP_FILL_POINTS		24			// order 3's directions (#344): a spherical 7-design
#define SP_FILL_POINT_TIE	1e-3f		// SP_FillPoints: how much a tap's own direction counts, against its field's

/*
The order-3 fill's directions (#344): 24 unit vectors (world axes) on which
every spherical harmonic of degree 1 to 7 sums to 0 (to 3e-15), so the mean
over them of any product of two of order 3 is its mean over the sphere.
Found by least squares from points spread by repulsion; every start gave
this one (McLaren's improved snub cube, its nearest two 41.4 degrees apart).
Listed in bands of height (from the top); SP_FillPoints takes them in no
order (until #363 it drew strata of P's sum in this order, which left the
taps' side to chance).
*/
static const float sp_fillDesign[SP_FILL_POINTS][3] = {
	{ -0.529891114f, -0.388420155f, 0.753886723f },
	{ 0.161110514f, -0.498948693f, 0.851524283f },
	{ 0.258638676f, 0.194417237f, 0.946207151f },
	{ -0.432362952f, 0.304945775f, 0.848569592f },
	{ -0.940457493f, 0.161722479f, 0.298974152f },
	{ -0.527924119f, 0.802149078f, 0.279021471f },
	{ 0.126024150f, 0.828746885f, 0.545249039f },
	{ 0.776645976f, 0.444507988f, 0.446355998f },
	{ 0.808151997f, -0.256348918f, 0.530259919f },
	{ -0.258329646f, -0.923373324f, 0.283985032f },
	{ -0.860138926f, -0.504223123f, 0.076941986f },
	{ 0.444431168f, -0.861864213f, 0.244276512f },
	{ 0.928698306f, -0.333760128f, -0.161628072f },
	{ 0.897192285f, 0.367096778f, -0.245531994f },
	{ 0.387363829f, 0.915882347f, -0.105398242f },
	{ -0.845205355f, 0.393475263f, -0.361669911f },
	{ -0.266584440f, 0.889284540f, -0.371625810f },
	{ 0.398889936f, -0.794658102f, -0.457608261f },
	{ -0.303870879f, -0.856167212f, -0.417899741f },
	{ -0.764886789f, -0.272470339f, -0.583702077f },
	{ -0.092551135f, -0.339034558f, -0.936210369f },
	{ 0.573156322f, -0.140399103f, -0.807328881f },
	{ 0.363803573f, 0.533037476f, -0.763883505f },
	{ -0.301903884f, 0.334402020f, -0.892764993f },
};

typedef struct {
	int		delay;				// samples after the direct sound
	int		band;
	int		bin;
	float	sh[4];				// W, Y, Z, X (N3D); the sign is slotSign's, in the gain
	// order 3 (#344)
	int		point;				// the design's direction nearest its own: from all round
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
	// at order 3 (#344): each slot's taps' directions, of the design
	qboolean	order3;
	byte	points[SP_REFL_SLOTS][SP_FILL_MAX_TAPS];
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
		// at order 3 (#344): its taps' directions, of the design, as
		// SP_FillPoints gave them and as they glide there
		qboolean	order3;
		qboolean	pointMoving;	// point glides to pointTarget in the next block it plays on a bus
		byte		pointTarget[SP_FILL_MAX_TAPS];
		byte		point[SP_FILL_MAX_TAPS];
	} s[SP_REFL_SLOTS];
	pthSplit_t		split[SND_BANDS][4];
	float			acc[SND_BANDS][4][SP_MAX_BLOCK];
	float			early[SND_BANDS];	// sp_rs.earlyGain as the last block ended: the next glides from it (#275)
	// with a direction: the sums are in world axes, turned to the listener's
	// while a slot with one plays
	ambRotator_t	rotator;		// order 1
	float			R[4 * 4];		// the last block's turn
	qboolean		rPrimed;
	// order 3 on a bus (#344): each band's sums per design direction, their
	// filters, and the last block's encoding of the directions
	float			pointSH[SP_FILL_POINTS][SP_FILL_SH3];	// orthonormal, world axes: SP_FillPoints' weights
	float			pointK[SP_FILL_POINTS][SP_FILL_POINTS];	// N3D: the sum of two directions' order-3 terms' products (#363)
	pthSplit_t		split3[SND_BANDS][SP_FILL_POINTS];
	float			acc3[SND_BANDS][SP_FILL_POINTS][SP_MAX_BLOCK];
	float			M[SP_FILL_SH3 * SP_FILL_POINTS];
	qboolean		mPrimed;
	qboolean		onBus;			// the last block played on a bus: its filters hold its state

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
	int				doneOrder;		// the order done's fields were traced at
	byte			donePoints[SP_REFL_SLOTS][SP_FILL_MAX_TAPS];	// at order 3: chosen from them (SP_FillPoints)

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

	// order 3 (#344): each tap's direction from all round
	for ( j = 0; j < n; j++ ) {
		spFillTap_t *tap = &sp_fill.taps[j];
		float best = -2.0f;
		int p;
		tap->point = 0;
		for ( p = 0; p < SP_FILL_POINTS; p++ ) {
			const float d = ( sp_fillDesign[p][0] * tap->sh[3] + sp_fillDesign[p][1] * tap->sh[1] + sp_fillDesign[p][2] * tap->sh[2] ) / SP_FILL_SQRT3;
			if ( d > best ) {
				best = d;
				tap->point = p;
			}
		}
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


// an order-3 field's terms per band and bin (the tracer's, world axes)
static void SP_FillOrder3( const trField_t *f, spFillField_t *out ) {
	int b, k, c;
	for ( b = 0; b < SND_BANDS; b++ )
		for ( k = 0; k < out->bins; k++ )
			for ( c = 0; c < SP_FILL_SH3; c++ )
				out->sh3[b][k][c] = TR_FIELD( f, c, b, k );
	out->order3 = qtrue;
}


/*
Each tap's direction for a slot's order-3 field (#344), one of the design's.
In its band and bin, the energy P(p) the field's order-3 terms give each
design direction p (cut to 0 where negative), as a share pi(p) of their
sum, is what the bin's n taps share out, each carrying 1 / n of the bin's
energy (SP_FillTargets). A bin has 2 to 7 taps a band (with a 100 ms
early part), too few for independent draws from pi: until #363 each took
a stratum of pi's sum in the design's order, which runs in bands of
height, so a stratum spanned every azimuth, and over q3dm1's test places
the taps' mean direction from 10 to 100 ms strayed to a side from the
field's by 0.08 (RMS), as far as a field beside a wall leans: at one
place the fill leaned away from the wall. Instead the taps herd (kernel
herding, Chen, Welling and Smola 2010): in turn, each takes the direction
where the field's order-3 terms over the bin's taps so far most exceed
those of the directions taken, so the taps' order-3 terms (their mean
direction among them) follow the field's as closely as n of them can:
there 0.05 to a side. For the field's terms, pi's: K( p, q ) being the
sum of the products of p's and q's order-3 terms, the field's at p is
the sum over q of pi(q) K( q, p ). Ties (a field from all round gives
every direction the same) go to the direction nearest the tap's own, so
the bins' taps don't all start from one direction. Where the bin has
no energy a tap keeps its own direction: from all round.
*/
static void SP_FillPoints( const spFillField_t *f, byte points[SP_FILL_MAX_TAPS] ) {
	float want[SND_BANDS][SP_FILL_MAX_BINS][SP_FILL_POINTS];		// the field's order-3 terms at each direction, per tap
	float left[SND_BANDS][SP_FILL_MAX_BINS][SP_FILL_POINTS];		// their sum so far less the taken directions'
	qboolean have[SND_BANDS][SP_FILL_MAX_BINS];
	int b, k, p, q, c, j;
	for ( b = 0; b < SND_BANDS; b++ ) {
		for ( k = 0; k < f->bins; k++ ) {
			float pi[SP_FILL_POINTS], total = 0.0f;
			for ( p = 0; p < SP_FILL_POINTS; p++ ) {
				float e = 0.0f;
				for ( c = 0; c < SP_FILL_SH3; c++ )
					e += f->sh3[b][k][c] * sp_fill.pointSH[p][c];
				pi[p] = MAX( e, 0.0f );
				total += pi[p];
			}
			have[b][k] = total > 0.0f;
			for ( q = 0; q < SP_FILL_POINTS; q++ ) {
				float w = 0.0f;
				if ( have[b][k] ) {
					for ( p = 0; p < SP_FILL_POINTS; p++ )
						w += pi[p] * sp_fill.pointK[p][q];
					w /= total;
				}
				want[b][k][q] = w;
				left[b][k][q] = 0.0f;
			}
		}
	}
	for ( j = 0; j < sp_fill.numTaps; j++ ) {
		const spFillTap_t *tap = &sp_fill.taps[j];
		float *l, best = -1e30f;
		int take = tap->point;
		if ( tap->bin >= f->bins || !have[tap->band][tap->bin] ) {
			points[j] = tap->point;
			continue;
		}
		l = left[tap->band][tap->bin];
		for ( p = 0; p < SP_FILL_POINTS; p++ ) {
			// the tap's own direction against p: its order-1 terms over sqrt( 3 ), N3D
			const float own = ( sp_fillDesign[p][0] * tap->sh[3] + sp_fillDesign[p][1] * tap->sh[1] + sp_fillDesign[p][2] * tap->sh[2] ) / SP_FILL_SQRT3;
			float score;
			l[p] += want[tap->band][tap->bin][p];
			score = l[p] + SP_FILL_POINT_TIE * own;
			if ( score > best ) {
				best = score;
				take = p;
			}
		}
		for ( p = 0; p < SP_FILL_POINTS; p++ )
			l[p] -= sp_fill.pointK[take][p];
		points[j] = take;
	}
}


// a slot's tap gains for its field's energy, with sh (NULL: none) its
// taps' order-1 terms for a field with a direction, and with points (NULL:
// none) their directions at order 3 (#344)
static void SP_FillTargets3( int slot, const float energy[SND_BANDS][SP_FILL_MAX_BINS], const float (*sh)[3], const byte *points );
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

static void SP_FillTargets3( int slot, const float energy[SND_BANDS][SP_FILL_MAX_BINS], const float (*sh)[3], const byte *points ) {
	int j;
	SP_FillTargets( slot, energy, sh );
	if ( !points ) {
		sp_fill.s[slot].order3 = qfalse;
		return;
	}
	if ( !sp_fill.s[slot].order3 ) {
		// from all round, as it plays now: it glides to the new directions
		for ( j = 0; j < sp_fill.numTaps; j++ )
			sp_fill.s[slot].point[j] = sp_fill.taps[j].point;
	}
	Com_Memcpy( sp_fill.s[slot].pointTarget, points, sp_fill.numTaps );
	sp_fill.s[slot].order3 = qtrue;
	sp_fill.s[slot].pointMoving = qtrue;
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
	out->order3 = sp_fill.doneDirected && sp_fill.doneOrder == 3;
	if ( out->order3 )
		Com_Memcpy( out->points, sp_fill.donePoints, sizeof( out->points ) );
	SP_TriplePublish( &sp_fill.resLink );
}


// the worker's fields at order (0, 1 for a direction, 3 for its order-3
// distribution); qfalse if they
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
	if ( sp_fill.doneDirected != ( set.order > 0 ) || ( set.order > 0 && sp_fill.doneOrder != set.order ) ) {
		// the direction was turned on or off, or its order changed: every
		// slot anew, so none keeps the other's terms
		Com_Memset( sp_fill.doneIds, 0, sizeof( sp_fill.doneIds ) );
		sp_fill.doneDirected = set.order > 0;
		sp_fill.doneOrder = set.order;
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
			float e[TR_MAX_BINS];
			TR_FieldOmni( &sp_fill.fields[j], b, e );
			for ( i = 0; i < sp_fill.bins; i++ )
				sp_fill.done[s][b][i] = e[i];
		}
		if ( sp_fill.doneDirected ) {
			static spFillField_t f;		// the worker's alone
			f.bins = sp_fill.bins;
			SP_FillMeanDirections( &sp_fill.fields[j], &f );
			SP_FillAim( &f, sp_fill.doneSh[s] );
			if ( sp_fill.doneOrder == 3 ) {
				SP_FillOrder3( &sp_fill.fields[j], &f );
				SP_FillPoints( &f, sp_fill.donePoints[s] );
			}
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
	for ( i = 0; i < SP_FILL_POINTS; i++ ) {
		float y[SP_FILL_SH3];
		int c;
		SND_RealSH( 3, sp_fillDesign[i], y );
		for ( c = 0; c < SP_FILL_SH3; c++ )
			sp_fill.pointSH[i][c] = y[c] * TR_Y00;		// N3D to the tracer's orthonormal terms
	}
	for ( i = 0; i < SP_FILL_POINTS; i++ ) {
		int j, c;
		for ( j = 0; j < SP_FILL_POINTS; j++ ) {
			float k = 0.0f;
			for ( c = 0; c < SP_FILL_SH3; c++ )
				k += sp_fill.pointSH[i][c] * sp_fill.pointSH[j][c];
			sp_fill.pointK[i][j] = k / ( TR_Y00 * TR_Y00 );
		}
	}
	SP_FillMakeTaps();
	AMB_InitRotator( &sp_fill.rotator, 1 );
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		sp_fill.s[i].quiet = sp_fill.s[i].quietBefore = sp_fill.lineLen;		// calloc'd: silent
	for ( i = 0; i < SND_BANDS * 4; i++ )
		PTH_InitSplit( &sp_fill.split[0][0] + i, (float)rate );
	for ( i = 0; i < SND_BANDS * SP_FILL_POINTS; i++ )
		PTH_InitSplit( &sp_fill.split3[0][0] + i, (float)rate );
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


void SP_FillSetSettings( int rays, int bounces, int specularFrom, int direction ) {
	if ( !sp_fill.active )
		return;
	Snd_Lock( &sp_fill.lock );
	sp_fill.settings.rays = MAX( rays, 1 );
	sp_fill.settings.bounces = MAX( bounces, 1 );
	sp_fill.settings.specularFrom = specularFrom;
	sp_fill.settings.order = direction == 2 ? 3 : direction ? 1 : 0;		// order 1 carries the direction (#253), order 3 its distribution (#344)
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
	if ( set.order == 3 )
		Com_Printf( "early fill: each tap from a direction chosen from the field's order-3 distribution (s_reflectionFillDirection 2), "
			"at order 3 on hoa5's bus or the order-3 early bus (as 1 without either), turned to the listener every block\n" );
	else if ( set.order > 0 )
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
	float e[TR_MAX_BINS];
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
	out->order3 = qfalse;
	if ( set.order == 3 ) {
		// order 3 (#344): the terms, and for the test their sum over the
		// bins, per band
		SP_FillOrder3( &field, out );
		for ( b = 0; b < SND_BANDS; b++ ) {
			char line[512];
			int c, len = 0;
			line[0] = '\0';
			for ( c = 0; c < SP_FILL_SH3; c++ ) {
				float sum = 0.0f;
				for ( i = 0; i < out->bins; i++ )
					sum += out->sh3[b][i][c];
				len += Com_sprintf( line + len, sizeof( line ) - len, " %.4g", sum / TR_Y00 );
			}
			Com_Printf( "reflectiontest: early fill order 3 band %i:%s (world axes, over the omni's)\n", b, line );
		}
	}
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
			// and per bin, for a test that measures part of the early part (#363)
			for ( i = 0; i < out->bins; i++ )
				Com_Printf( "reflectiontest: early fill direction band %i bin %i: %.4g %.3f %.3f %.3f (energy; x, y, z)\n",
					b, i, out->energy[b][i], out->dir[b][i][0], out->dir[b][i][1], out->dir[b][i][2] );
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
		for ( i = 0; i < SND_BANDS * SP_FILL_POINTS; i++ )
			( &sp_fill.split3[0][0] )[i].lp1 = ( &sp_fill.split3[0][0] )[i].lp2 = 0.0f;
		sp_fill.mPrimed = qfalse;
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


// order 3 on a bus (#344): one tap of a slot into its band's sum for design
// direction p1, its gain gliding from g0 to g1; from p0 it glides there over
// the block, as #291's taps glide their terms
static void SP_FillTap3( const spFillTap_t *tap, int p0, int p1, const float *in, float g0, float g1, int n ) {
	float *a = sp_fill.acc3[tap->band][p1];
	const float dg = ( g1 - g0 ) / n;
	int i;
	if ( p0 == p1 ) {
		for ( i = 0; i < n; i++ )
			a[i] += in[i] * ( g0 + dg * (float)( i + 1 ) );
	} else {
		float *b = sp_fill.acc3[tap->band][p0];
		const float step = 1.0f / n;
		for ( i = 0; i < n; i++ ) {
			const float x = in[i] * ( g0 + dg * (float)( i + 1 ) ), t = step * (float)( i + 1 );
			a[i] += x * t;
			b[i] += x - x * t;
		}
	}
}


// order 3 on a bus (#344): each design direction's bands band-limited, at
// the early part's tone and strength, then encoded at order 3 where the
// direction lies from the listener (axis; NULL: world axes), the encoding
// gliding from the last block's, into bus's first SP_FILL_SH3 channels times gain
static void SP_FillOut3( float *const *bus, float gain, vec3_t axis[3] ) {
	float M[SP_FILL_SH3 * SP_FILL_POINTS], y[SP_FILL_SH3];
	static float dirSum[SP_FILL_POINTS][SP_MAX_BLOCK];		// the render side's alone
	const float step = 1.0f / sp_block;
	int p, b, c, i;

	for ( p = 0; p < SP_FILL_POINTS; p++ ) {
		const float *d = sp_fillDesign[p];
		vec3_t local;
		if ( axis ) {
			local[0] = DotProduct( d, axis[0] );
			local[1] = DotProduct( d, axis[1] );
			local[2] = DotProduct( d, axis[2] );
		} else {
			VectorCopy( d, local );
		}
		SND_RealSH( 3, local, y );
		for ( c = 0; c < SP_FILL_SH3; c++ )
			M[c * SP_FILL_POINTS + p] = y[c] * gain;
	}
	if ( !sp_fill.mPrimed ) {
		Com_Memcpy( sp_fill.M, M, sizeof( M ) );
		sp_fill.mPrimed = qtrue;
	}
	for ( p = 0; p < SP_FILL_POINTS; p++ ) {
		float *out = dirSum[p];
		Com_Memset( out, 0, sp_block * sizeof( float ) );
		for ( b = 0; b < SND_BANDS; b++ ) {
			pthSplit_t *sp = &sp_fill.split3[b][p];
			const float *x = sp_fill.acc3[b][p];
			const float a1 = sp->a1, a2 = sp->a2;
			const float g0 = sp_fill.early[b], dg = ( sp_rs.earlyGain[b] - g0 ) / sp_block;
			float lp1 = sp->lp1, lp2 = sp->lp2;
			if ( lp1 == 0.0f && lp2 == 0.0f ) {
				for ( i = 0; i < sp_block && x[i] == 0.0f; i++ )
					;
				if ( i == sp_block )
					continue;		// silent, and nothing ringing
			}
			for ( i = 0; i < sp_block; i++ ) {
				float rest;
				lp1 += a1 * ( x[i] - lp1 );
				rest = x[i] - lp1;
				lp2 += a2 * ( rest - lp2 );
				out[i] += ( g0 + dg * i ) * ( b == 0 ? lp1 : b == 1 ? lp2 : rest - lp2 );
			}
			sp->lp1 = fabsf( lp1 ) < 1e-20f ? 0.0f : lp1;
			sp->lp2 = fabsf( lp2 ) < 1e-20f ? 0.0f : lp2;
		}
	}
	for ( c = 0; c < SP_FILL_SH3; c++ ) {
		float *__restrict o = bus[c];
		for ( p = 0; p < SP_FILL_POINTS; p++ ) {
			const float a = sp_fill.M[c * SP_FILL_POINTS + p], d = ( M[c * SP_FILL_POINTS + p] - a ) * step;
			const float *x = dirSum[p];
			if ( a == 0.0f && d == 0.0f )
				continue;
			for ( i = 0; i < sp_block; i++ )
				o[i] += x[i] * ( a + d * (float)( i + 1 ) );
		}
	}
	Com_Memcpy( sp_fill.M, M, sizeof( M ) );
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
static void SP_FillRender( float *const *field, float *const *bus, float gain, vec3_t axis[3] ) {
	const int64_t t0 = Sys_Microseconds();
	const spFillResult_t *res;
	spFillRequest_t *req;
	const int interval = MAX( sp_rs.reflInterval * sp_fill.rate / 1000, 1 );		// samples
	int order[SP_REFL_SLOTS], numOrder = 0, budget, want = 0, room, taps = 0, slots = 0;
	qboolean wanted[SP_REFL_SLOTS], ask, turn = qfalse;
	int i, j, b, c, s;

	if ( !sp_fill.active || !sp_fill.running )
		return;
	res = SP_TripleTake( &sp_fill.resLink );
	if ( res ) {
		for ( s = 0; s < SP_REFL_SLOTS; s++ ) {
			if ( sp_fill.s[s].id <= 0 || res->ids[s] != sp_fill.s[s].id )		// -1: s_reflectionTest's own field
				continue;
			SP_FillTargets3( s, res->energy[s], res->directed ? (const float (*)[3])res->sh[s] : NULL, res->order3 ? res->points[s] : NULL );
			if ( !sp_fill.s[s].have ) {
				Com_Memcpy( sp_fill.s[s].gain, sp_fill.s[s].target, sp_fill.numTaps * sizeof( float ) );
				if ( sp_fill.s[s].directed )
					Com_Memcpy( sp_fill.s[s].sh, sp_fill.s[s].shTarget, sizeof( sp_fill.s[s].sh ) );
				if ( sp_fill.s[s].order3 )
					Com_Memcpy( sp_fill.s[s].point, sp_fill.s[s].pointTarget, sizeof( sp_fill.s[s].point ) );
			}
			sp_fill.s[s].have = qtrue;
		}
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

	if ( ( bus != NULL ) != sp_fill.onBus ) {
		// to or from a bus (#344): the filters of the one taken up start
		// silent, as at the fill's start, and its turn afresh
		if ( bus )
			Com_Memset( sp_fill.acc3, 0, sizeof( sp_fill.acc3 ) );
		for ( i = 0; i < SND_BANDS * SP_FILL_POINTS; i++ )
			( &sp_fill.split3[0][0] )[i].lp1 = ( &sp_fill.split3[0][0] )[i].lp2 = 0.0f;
		for ( i = 0; i < SND_BANDS * 4; i++ )
			( &sp_fill.split[0][0] )[i].lp1 = ( &sp_fill.split[0][0] )[i].lp2 = 0.0f;
		sp_fill.rPrimed = sp_fill.mPrimed = qfalse;
		sp_fill.ring = 0;
		sp_fill.onBus = bus != NULL;
	}
	if ( bus )
		Com_Memset( sp_fill.acc3, 0, sizeof( sp_fill.acc3 ) );
	else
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
			if ( bus ) {
				// order 3 (#344): into its direction's sums, gliding there after a new trace
				const int p1 = sp_fill.s[slot].order3 ? sp_fill.s[slot].pointTarget[j] : sp_fill.taps[j].point;
				const int p0 = sp_fill.s[slot].order3 && sp_fill.s[slot].pointMoving ? sp_fill.s[slot].point[j] : p1;
				SP_FillTap3( &sp_fill.taps[j], p0, p1, SP_FillRead( slot, sp_fill.taps[j].delay ), g[j], to, sp_block );
			} else if ( sp_fill.s[slot].directed && sp_fill.s[slot].shMoving ) {
				SP_FillTapDir( &sp_fill.taps[j], SP_FillRead( slot, sp_fill.taps[j].delay ), g[j], to,
					sp_fill.s[slot].sh[j], sp_fill.s[slot].shTarget[j], sp_block );
				VectorCopy( sp_fill.s[slot].shTarget[j], sp_fill.s[slot].sh[j] );
			} else {
				SP_FillTap( &sp_fill.taps[j], sp_fill.s[slot].directed ? sp_fill.s[slot].sh[j] : sp_fill.taps[j].sh + 1,
					SP_FillRead( slot, sp_fill.taps[j].delay ), g[j], to, sp_block );
			}
			g[j] = to;
		}
		if ( sp_fill.s[slot].directed && sp_fill.s[slot].shMoving )
			Com_Memcpy( sp_fill.s[slot].sh, sp_fill.s[slot].shTarget, sizeof( sp_fill.s[slot].sh ) );		// on a bus: there too
		if ( sp_fill.s[slot].order3 )
			Com_Memcpy( sp_fill.s[slot].point, sp_fill.s[slot].pointTarget, sizeof( sp_fill.s[slot].point ) );
		sp_fill.s[slot].shMoving = qfalse;		// there now
		sp_fill.s[slot].pointMoving = qfalse;
		sp_fill.s[slot].on = wanted[i];
		turn |= sp_fill.s[slot].directed;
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
	if ( bus && ( slots || sp_fill.ring > 0 ) ) {
		SP_FillOut3( bus, gain, axis );
	} else if ( bus ) {
		sp_fill.mPrimed = qfalse;		// the next encoding starts from where the listener faces then
	} else if ( slots || sp_fill.ring > 0 ) {
		// turned while a slot with a direction plays: s_reflectionTest's
		// slot has one whatever the worker's fields have (#344)
		if ( turn || ( !slots && sp_fill.rPrimed ) )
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

void SP_FillMix( float *const *field ) {
	if ( !sp_fill.active || !sp_fill.running )
		return;
	SP_FillRender( field, NULL, 0.0f, NULL );
	SP_FillAdvance();
}

void SP_FillMixBus( float *const *bus, float gain, vec3_t axis[3] ) {
	if ( !sp_fill.active || !sp_fill.running )
		return;
	SP_FillRender( NULL, bus, gain, axis );
}

// the lines on a block, after the tails have read them
void SP_FillAdvance( void ) {
	if ( sp_fill.active && sp_fill.running )
		sp_fill.pos = ( sp_fill.pos + sp_block ) & ( sp_fill.lineLen - 1 );
}


// the fill is off this block: its lines are let go
void SP_FillIdle( void ) {
	sp_fill.running = qfalse;
}


void SP_FillTestSet( int slot, const spFillField_t *field ) {
	static float sh[SP_FILL_MAX_TAPS][3];
	static byte points[SP_FILL_MAX_TAPS];
	int s;
	if ( !sp_fill.active )
		return;
	sp_fill.running = qfalse;
	SP_FillSend( slot, qfalse, NULL );		// clears every line
	for ( s = 0; s < SP_REFL_SLOTS; s++ )
		sp_fill.s[s].have = sp_fill.s[s].on = sp_fill.s[s].directed = sp_fill.s[s].order3 = qfalse;
	sp_fill.s[slot].used = qtrue;
	sp_fill.s[slot].id = -1;		// no worker's field replaces it
	if ( field->directed )
		SP_FillAim( field, sh );
	if ( field->directed && field->order3 )
		SP_FillPoints( field, points );
	SP_FillTargets3( slot, field->energy, field->directed ? (const float (*)[3])sh : NULL, field->directed && field->order3 ? points : NULL );
	Com_Memcpy( sp_fill.s[slot].gain, sp_fill.s[slot].target, sp_fill.numTaps * sizeof( float ) );
	if ( field->directed )
		Com_Memcpy( sp_fill.s[slot].sh, sp_fill.s[slot].shTarget, sizeof( sp_fill.s[slot].sh ) );
	if ( sp_fill.s[slot].order3 )
		Com_Memcpy( sp_fill.s[slot].point, sp_fill.s[slot].pointTarget, sizeof( sp_fill.s[slot].point ) );
	sp_fill.mPrimed = qfalse;
	sp_fill.rPrimed = qfalse;
	sp_fill.s[slot].have = qtrue;
	sp_fill.s[slot].quiet = sp_fill.s[slot].quietBefore = sp_fill.lineLen;
	sp_fill.s[slot].level = 1.0f;
}


qboolean SP_FillTailPending( int slot ) {
	const int d = (int)( SP_FillTailDelay() * sp_fill.rate );
	return d > 0 && sp_fill.running && sp_fill.s[slot].quiet < d + sp_block;
}
