/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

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
 * snd_sp_mixer.c -- the spatial backend's render side: voices, spatialization, reflections, limiter
 * (see snd_sp_local.h for how the files divide)
 */

#include "snd_sp_mixer.h"
#include "snd_sp_fill.h"
#include "snd_sp_image.h"
#include "snd_sp_lane.h"
#include "snd_noise.h"
#include "snd_sh.h"
#include "snd_sinc.h"
#include "snd_nearfield.h"

// ---- render side ----

spChannel_t	sp_channels[MAX_CHANNELS];
spEntity_t	sp_entities[MAX_GENTITIES];
spListener_t	sp_listener;
int			sp_glideSpan;			// frames over which SP_Spatialize's targets are reached (0: one block)
int			sp_updateSpan;			// frames of game time between the last two updates; 0: none (one-shot Doppler, #15)
const float	*sp_fdKernel;			// SND_FracDelayKernel, for one-shots read between samples (#15); set at init
spSettings_t	sp_rs;					// settings as last received
int			sp_respatApplied;		// the last snapshot whose respatialize part was applied
int			sp_mixtime;				// next frame to be mixed
int			sp_clickLeft;
int			sp_loopEpoch;			// loops start on a cycle counted from here (reset when capture starts)
// one binaural state per channel slot, kept across sounds so tails can finish
spSpatial_t	sp_chanTail[MAX_CHANNELS];
void			*sp_chanHRTF[MAX_CHANNELS];
// mixed but not yet delivered output (one partial block at most)
static float		sp_stage[SP_MAX_BLOCK * 2];
int			sp_stageStart;		// first undelivered frame in sp_stage
int			sp_stageEnd;		// frames valid in sp_stage
spStats_t	sp_stats;			// the render side's and the drive's, published with SP_PublishStats
int			sp_statsResetsSeen;
// s_spatialProfile (#148): this block's microseconds per stage. A test command
// that mixes on the main thread while it is on (s_spatialTest and the others)
// adds its laps here too, and the next real block reports them
static int64_t	sp_stageNow[SPS_COUNT];


// =======================================================================
// Spatialization
//
// Everything that decides how a positioned sound reaches the two ears lives
// here. With Steam Audio loaded (and s_spatialHRTF 1) every positioned voice
// goes through its own HRTF filter, which carries height and front/back.
// Otherwise the classic pan law is used (left/right only).
// =======================================================================

/*
================
SP_Occlude

Applies occlusion to one block of a voice (a, and b when stereo): moves
each band's loss towards its target (gliding, in dB), then splits the
signal into low/mid/high (complementary one-pole pairs at 500 Hz and 2 kHz,
which add back to the input exactly) and weights the bands, ramping
across the block. Unoccluded voices are left untouched.
================
*/
static void SP_Occlude( spSpatial_t *sp, float *a, float *b ) {
	const float maxStep = 60.0f * sp_block / ( SP_OCCL_GLIDE * dma.speed );
	float g0[SP_OCCL_BANDS], dg[SP_OCCL_BANDS];
	float c1, c2;
	float *chans[2];
	qboolean any = qfalse;
	int c, i, k;

	for ( k = 0; k < SP_OCCL_BANDS; k++ ) {
		float from = sp->occlCurrent[k], to, d;
		d = sp->occlTarget[k] - from;
		if ( d > maxStep ) d = maxStep;
		else if ( d < -maxStep ) d = -maxStep;
		to = from + d;
		if ( to < 0.01f ) to = 0.0f;
		sp->occlCurrent[k] = to;
		if ( from > 0.0f || to > 0.0f )
			any = qtrue;
		g0[k] = powf( 10.0f, -from / 20.0f );
		dg[k] = ( powf( 10.0f, -to / 20.0f ) - g0[k] ) / sp_block;
	}
	if ( !any ) {
		sp->occlEngaged = qfalse;
		return;
	}

	c1 = 1.0f - expf( -2.0f * (float)M_PI * 500.0f / dma.speed );
	c2 = 1.0f - expf( -2.0f * (float)M_PI * 2000.0f / dma.speed );

	chans[0] = a;
	chans[1] = b;
	for ( c = 0; c < 2 && chans[c]; c++ ) {
		float *x = chans[c];
		float *st = sp->occlState[c];
		if ( !sp->occlEngaged ) {
			// start settled on the signal to avoid a click
			st[0] = st[1] = x[0];
			st[2] = st[3] = 0.0f;
		}
		for ( i = 0; i < sp_block; i++ ) {
			float low, rest, mid;
			st[0] += c1 * ( x[i] - st[0] );
			st[1] += c1 * ( st[0] - st[1] );
			low = st[1];
			rest = x[i] - low;
			st[2] += c2 * ( rest - st[2] );
			st[3] += c2 * ( st[2] - st[3] );
			mid = st[3];
			x[i] = low * ( g0[0] + dg[0] * i ) + mid * ( g0[1] + dg[1] * i ) + ( rest - mid ) * ( g0[2] + dg[2] * i );
		}
	}
	sp->occlEngaged = qtrue;
}


/*
================
SP_AirAbsorb

Air absorption (#15, s_airAbsorption): one block of a voice (a, and b when
stereo) through the filters of snd_air.c for its distance, their pole
moving from the last block's to the target across the block.
Voices without it are left untouched.
================
*/
static void SP_AirAbsorb( spSpatial_t *sp, float *a, float *b ) {
	if ( sp->airCurrent == 0.0f && sp->airTarget == 0.0f ) {
		sp->airEngaged = qfalse;
		return;
	}
	AIR_Process( sp->airState[0], !sp->airEngaged, sp->airCurrent, sp->airTarget, a, sp_block );
	if ( b )
		AIR_Process( sp->airState[1], !sp->airEngaged, sp->airCurrent, sp->airTarget, b, sp_block );
	sp->airCurrent = sp->airTarget;
	sp->airEngaged = qtrue;
}


/*
================
Reflection slots

Each slot is one sound position in the reflection simulation and the
pathing. Sounds close together reflect almost the same way, so voices within
SP_REFL_GROUP of a slot are summed into it, and the slot sits at their
level-weighted centre. Slots run with Steam Audio's reflections, or with the
engine's own pathing (#87) alone.
At most s_reflectionSources slots run; beyond that, sounds join the nearest
one. A slot keeps running after its last input until its reverb has rung
out.
================
*/
spReflSlot_t	sp_refl[SP_REFL_SLOTS];		// render side


/*
A slot opening at a new place (#17): its tail plays the room of whichever is
nearer, its own last estimate or the nearest slot's, until the game side's
estimate for the place arrives (SP_RoomUpdate, SPC_ROOM); none, silent.
*/
static void SP_TailOpen( spReflSlot_t *slot, const spReflSlot_t *nearest ) {
	if ( RVB_Ringing( slot->tail ) )
		RVB_Reset( slot->tail );
	if ( nearest && nearest->roomKnown && ( !slot->roomKnown
			|| DistanceSquared( nearest->roomAt, slot->origin ) < DistanceSquared( slot->roomAt, slot->origin ) ) ) {
		slot->room = nearest->room;
		VectorCopy( nearest->roomAt, slot->roomAt );
		slot->coupling = nearest->coupling;
		slot->roomKnown = qtrue;
	}
	slot->couplingNow = slot->coupling;
	if ( slot->roomKnown ) {
		rvbParams_t p;
		SP_TailRoom( &slot->room, &p );
		RVB_Set( slot->tail, &p );		// at once: the tail isn't ringing
	}
}


static spReflSlot_t *SP_ReflSlot( const vec3_t origin ) {
	const int limit = MIN( sp_rs.reflSources, SP_REFL_SLOTS );
	spReflSlot_t *slot, *nearest = NULL, *free = NULL;
	float best = 0.0f;
	int i, used = 0;

	for ( i = 0, slot = sp_refl; i < SP_REFL_SLOTS; i++, slot++ ) {
		float d;
		if ( !slot->used ) {
			if ( !free )
				free = slot;
			continue;
		}
		used++;
		d = DistanceSquared( slot->origin, origin );
		if ( !nearest || d < best ) {
			nearest = slot;
			best = d;
		}
	}
	if ( nearest && ( best < SP_REFL_GROUP * SP_REFL_GROUP || used >= limit || !free ) )
		return nearest;
	if ( !free )
		return NULL;

	free->used = qtrue;
	free->opens++;
	free->fed = qfalse;
	free->sumWeight = 0.0f;
	free->lastFed = sp_mixtime;
	free->havePathFed = qfalse;		// a new sound's: the last one's pathing input isn't its (#318)
	VectorCopy( origin, free->origin );
	if ( sp_lane )
		SP_LaneReset( sp_lane, free - sp_refl, SPH_PathsReset( free - sp_refl ) );		// the lane resets its effects (#14)
	else
		SPH_ReflectionsReset( free - sp_refl );
	if ( free->tail )
		SP_TailOpen( free, nearest );
	return free;
}


static void SP_ReflSend( spSpatial_t *sp, const float *src ) {
	// to the block's end values (SP_GlideBlock)
	const float g0 = sp->reflCurrent, dg = ( sp->end[3] - sp->reflCurrent ) / sp_block;
	const float p0 = sp->pathCurrent, dp = ( sp->end[4] - sp->pathCurrent ) / sp_block;
	spReflSlot_t *slot;
	int i;

	if ( !sp_rs.slotsActive || !sp->reflKey || ( g0 == 0.0f && sp->end[3] == 0.0f && p0 == 0.0f && sp->end[4] == 0.0f ) )
		return;
	slot = SP_ReflSlot( sp->origin );
	if ( !slot )
		return;
	if ( sp_reflActive || sp_rs.reflTail ) {
		if ( !slot->fed ) {
			Com_Memset( slot->in, 0, sizeof( slot->in ) );
			slot->fed = qtrue;
		}
		for ( i = 0; i < sp_block; i++ )
			slot->in[i] += src[i] * ( g0 + dg * i );
	}
	if ( p0 != 0.0f || sp->end[4] != 0.0f ) {
		if ( !slot->pathFed ) {
			Com_Memset( slot->pathIn, 0, sizeof( slot->pathIn ) );
			slot->pathFed = qtrue;
		}
		for ( i = 0; i < sp_block; i++ )
			slot->pathIn[i] += src[i] * ( p0 + dp * i );
		slot->lastPathFed = sp_mixtime;
		slot->havePathFed = qtrue;
	}
	VectorMA( slot->sumPos, sp->reflTarget + 1e-6f, sp->origin, slot->sumPos );
	slot->sumWeight += sp->reflTarget + 1e-6f;
	slot->lastFed = sp_mixtime;
}


/*
Runs every live slot through its reflections and adds the decoded result
to out (interleaved stereo), then tells the simulation where everything is.
*/
// =======================================================================
// The engine's own decoder of the reflections (s_reflectionDecoder magls, #11)
//
// Steam Audio's reflections come as Ambisonics in the game's world frame
// (SPH_ReflectionsBus). Each block they are rotated into the listener's
// frame, the rotation moving from the last block's orientation to this
// block's, and decoded by the tables' MagLS decoder of the bus's order
// (s_hrtfData, snd_ambisonics.c). The level follows the HRTF's, as the
// renderers' does: the tables' highest-order decoder (DEC5, within 0.1 dB of
// the HRTF at the front for SADIE II D1) plays pink noise from straight
// ahead at SP_HRTF_FRONT_LEVEL (AMB_FrontResponse), as hoa5's direct sound
// does. A low-order decoder's own front response is lower (order 1: 0.7 dB
// for D1), and would lift every reflection by the difference. The sends
// carry Steam Audio's normalisation (sp_saGain), so the decoded sound is
// scaled by the ratio of the two.
//
// At s_reflectionOrder 3 with s_reflectionEarlyTime (#12), the early part
// comes on a bus of its own at order 3 and is decoded by the tables'
// order-3 decoder, and the rest at order 1 by the order-1 decoder.
// =======================================================================

ambDecoder_t		sp_reflDecoder;		// loaded when there are reflections and tables
ambDecoder_t		sp_reflEarlyDecoder;	// and when there's an early part
static ambRotator_t		sp_reflRotator;
static ambRotator_t		sp_reflEarlyRotator;
static ambRotator_t		sp_reflPathRotator;		// order 1, for Steam Audio's paths with the lane (#14)
static float			sp_reflDecodeGain;
spReflDecode_t	sp_reflDecode;		// the main mix's

#define SP_REFL_WORK_CHANNELS	( 2 * AMB_MAX_CHANNELS + 4 )	// SP_ReflectionsOutN: world, early, pl, pr, el, er

// a decode state of its own, for a mix apart from the main one (the tests),
// at the render block, or at the lane's (#14)
void SP_NewReflDecodeFrames( spReflDecode_t *d, int frames ) {
	Com_Memset( d, 0, sizeof( *d ) );
	d->frames = frames;
	d->work = calloc( (size_t)SP_REFL_WORK_CHANNELS * frames, sizeof( float ) );
	if ( !d->work )
		return;
	if ( sp_reflDecoder.h )
		d->bus = AMB_CreateBus( &sp_reflDecoder, frames );
	if ( sp_reflEarlyDecoder.h )
		d->earlyBus = AMB_CreateBus( &sp_reflEarlyDecoder, frames );
}

void SP_NewReflDecode( spReflDecode_t *d ) {
	SP_NewReflDecodeFrames( d, sp_block );
}

void SP_FreeReflDecode( spReflDecode_t *d ) {
	AMB_FreeBus( &d->bus );
	AMB_FreeBus( &d->earlyBus );
	free( d->work );
	d->work = NULL;
}

// tail: for the engine's late tail (#17), at order 1, and with sends that
// don't carry Steam Audio's normalisation
void SP_ReflDecodeInit( qboolean tail ) {
	const int order = tail ? 1 : SPH_ReflectionsOrder();
	// the engine's tail takes the image sources' early part (#16) at order 3
	const int earlyOrder = tail ? 3 : SPH_ReflectionsEarlyOrder();
	const float norm = tail ? 1.0f : sp_saGain;
	const char *path = HD_Path();
	const char *error;
	ambDecoder_t reference;
	float response;

	if ( order < 0 || !path[0] )
		return;
	error = AMB_LoadDecoder( &sp_reflDecoder, path, dma.speed, order );
	if ( error ) {
		Com_Printf( S_COLOR_YELLOW "reflections: no MagLS decoder (%s: %s); s_reflectionDecoder magls plays Steam Audio's\n", path, error );
		return;
	}
	if ( earlyOrder > 0 ) {
		error = AMB_LoadDecoder( &sp_reflEarlyDecoder, path, dma.speed, earlyOrder );
		if ( error && tail ) {
			Com_Printf( S_COLOR_YELLOW "reflections: no order-%i MagLS decoder (%s: %s); no image sources with the engine's tail\n",
				earlyOrder, path, error );
		} else if ( error ) {
			Com_Printf( S_COLOR_YELLOW "reflections: no order-%i MagLS decoder (%s: %s); s_reflectionDecoder magls plays Steam Audio's\n",
				earlyOrder, path, error );
			AMB_FreeDecoder( &sp_reflDecoder );
			return;
		} else {
			AMB_InitRotator( &sp_reflEarlyRotator, earlyOrder );
		}
	}
	AMB_InitRotator( &sp_reflRotator, order );
	AMB_InitRotator( &sp_reflPathRotator, 1 );
	// the level reference: the tables' highest-order decoder, else this one
	if ( !AMB_LoadDecoder( &reference, path, dma.speed, SND_SH_MAX_ORDER ) ) {
		response = AMB_FrontResponse( &reference, sp_block );
		AMB_FreeDecoder( &reference );
	} else {
		response = AMB_FrontResponse( &sp_reflDecoder, sp_block );
	}
	sp_reflDecodeGain = ( response > 1e-6f && norm > 0.0f ) ? SP_HRTF_FRONT_LEVEL / response / norm : 0.0f;
	SP_NewReflDecode( &sp_reflDecode );
	Com_Printf( "reflections: MagLS decoder of %s, order %i%s, %i taps, level from a front response of %.3f\n",
		COM_SkipPath( (char *)path ), order, sp_reflEarlyDecoder.h ? va( " (the early part at order %i)", earlyOrder ) : "",
		sp_reflDecoder.taps, response );
}

void SP_ReflDecodeShutdown( void ) {
	SP_FreeReflDecode( &sp_reflDecode );
	AMB_FreeDecoder( &sp_reflDecoder );
	AMB_FreeDecoder( &sp_reflEarlyDecoder );
}

// from the settings
static qboolean SP_ReflDecodeMagLS( const spReflDecode_t *d, qboolean hrtf, qboolean magls ) {
	return d->bus && d->work && ( d->earlyBus || !sp_reflEarlyDecoder.h ) && hrtf && magls;
}

/*
================
SP_ReflectionsOut

This block's reflections and paths into l and r, through the decoder that
s_reflectionDecoder picks; axis is the listener's (forward, left, up).
SP_ReflectionsOutN works in d's block (the lane's, #14) with the settings
given, as the lane's thread can't read the render side's.
================
*/
void SP_ReflectionsOut( spReflDecode_t *d, vec3_t axis[3], float *l, float *r, qboolean images ) {
	SP_ReflectionsOutN( d, axis, l, r, images, sp_rs.hrtf, sp_rs.reflMagLS );
}

void SP_ReflectionsOutN( spReflDecode_t *d, vec3_t axis[3], float *l, float *r, qboolean images, qboolean hrtf, qboolean magls ) {
	const int n = d->frames;
	float *w[AMB_MAX_CHANNELS], *we[AMB_MAX_CHANNELS], *in[AMB_MAX_CHANNELS];
	float *pl, *pr, *el, *er;
	float R[AMB_MAX_CHANNELS * AMB_MAX_CHANNELS], Re[AMB_MAX_CHANNELS * AMB_MAX_CHANNELS], m[3][3];
	const int channels = sp_reflDecoder.channels;
	const int earlyChannels = d->earlyBus ? sp_reflEarlyDecoder.channels : 0;
	int c, i;

	if ( !SP_ReflDecodeMagLS( d, hrtf, magls ) ) {
		SPH_ReflectionsOutput( l, r, hrtf );
		return;
	}
	for ( c = 0; c < channels; c++ )
		w[c] = d->work + c * n;
	for ( c = 0; c < earlyChannels; c++ )
		we[c] = d->work + ( AMB_MAX_CHANNELS + c ) * n;
	pl = d->work + 2 * AMB_MAX_CHANNELS * n;
	pr = pl + n;
	el = pr + n;
	er = el + n;
	if ( SPH_ReflectionsBus( w, we, pl, pr ) < 0 ) {
		Com_Memset( l, 0, n * sizeof( float ) );
		Com_Memset( r, 0, n * sizeof( float ) );
		return;
	}
	if ( images && sp_imageEarlyFed && earlyChannels && n == sp_block ) {
		// the image sources' taps (#16), with Steam Audio's early part left out (SPH_ReflectionsSetImageSources)
		for ( c = 0; c < earlyChannels && c < SND_SH_CHANNELS( 3 ); c++ )
			for ( i = 0; i < n; i++ )
				we[c][i] += sp_imageEarly[c][i];
	}
	for ( i = 0; i < 3; i++ )
		VectorCopy( axis[i], m[i] );
	AMB_Rotation( &sp_reflRotator, (const float (*)[3])m, R );
	if ( earlyChannels )
		AMB_Rotation( &sp_reflEarlyRotator, (const float (*)[3])m, Re );
	if ( !d->primed ) {
		Com_Memcpy( d->R, R, sizeof( float ) * channels * channels );
		if ( earlyChannels )
			Com_Memcpy( d->earlyR, Re, sizeof( float ) * earlyChannels * earlyChannels );
		d->primed = qtrue;
	}
	for ( c = 0; c < channels; c++ )
		in[c] = AMB_BusInput( d->bus, c );
	AMB_Rotate( channels, d->R, R, (const float *const *)w, in, n );
	Com_Memcpy( d->R, R, sizeof( float ) * channels * channels );
	AMB_Decode( d->bus, l, r );
	if ( earlyChannels ) {
		for ( c = 0; c < earlyChannels; c++ )
			in[c] = AMB_BusInput( d->earlyBus, c );
		AMB_Rotate( earlyChannels, d->earlyR, Re, (const float *const *)we, in, n );
		Com_Memcpy( d->earlyR, Re, sizeof( float ) * earlyChannels * earlyChannels );
		AMB_Decode( d->earlyBus, el, er );
		for ( i = 0; i < n; i++ ) {
			l[i] += el[i];
			r[i] += er[i];
		}
	}
	for ( i = 0; i < n; i++ ) {
		l[i] = l[i] * sp_reflDecodeGain + pl[i];
		r[i] = r[i] * sp_reflDecodeGain + pr[i];
	}
}


/*
================
SP_PathsOut

With the lane (#14), Steam Audio's paths stay on the render side: the
block's ambisonic paths, rotated to the listener and decoded by d's bus (at
the reflections' level, as SP_ReflectionsOut decodes them without the
lane), or by Steam Audio's decoder, and the paths played as point sources,
added into l and r. d is at the render block.
================
*/
void SP_PathsOut( spReflDecode_t *d, vec3_t axis[3], float *l, float *r ) {
	const int n = d->frames, low = SND_SH_CHANNELS( 1 );
	float *w[SND_SH_CHANNELS( 1 )], *in[SND_SH_CHANNELS( 1 )], *pl, *pr, *el, *er;
	float R[SND_SH_CHANNELS( 1 ) * SND_SH_CHANNELS( 1 )], m[3][3];
	int c, i;

	if ( !SP_ReflDecodeMagLS( d, sp_rs.hrtf, sp_rs.reflMagLS ) ) {
		SPH_PathsOutput( l, r, sp_rs.hrtf );
		return;
	}
	for ( c = 0; c < low; c++ )
		w[c] = d->work + c * n;
	pl = d->work + 2 * AMB_MAX_CHANNELS * n;
	pr = pl + n;
	el = pr + n;
	er = el + n;
	if ( !SPH_PathsBus( w, pl, pr ) )
		return;		// none for a while
	for ( i = 0; i < 3; i++ )
		VectorCopy( axis[i], m[i] );
	AMB_Rotation( &sp_reflPathRotator, (const float (*)[3])m, R );
	if ( !d->pathPrimed ) {
		Com_Memcpy( d->pathR, R, sizeof( R ) );
		d->pathPrimed = qtrue;
	}
	for ( c = 0; c < low; c++ )
		in[c] = AMB_BusInput( d->bus, c );
	AMB_Rotate( low, d->pathR, R, (const float *const *)w, in, n );
	Com_Memcpy( d->pathR, R, sizeof( R ) );
	AMB_Decode( d->bus, el, er );
	for ( i = 0; i < n; i++ ) {
		l[i] += el[i] * sp_reflDecodeGain + pl[i];
		r[i] += er[i] * sp_reflDecodeGain + pr[i];
	}
}

/*
================
The engine's late tail (#17, s_reflectionEngine engine)

Each slot has a tail (snd_reverb.c), made at init, fed by the slot's send
and playing the slot's room (SPC_ROOM). The tails' outputs add up to one
isotropic order-1 field, which needs no rotation: it is decoded by the
order-1 MagLS decoder (DEC1 of s_hrtfData), whose diffuse-field constraint
gives the ears the HRTF's diffuse coherence, at the level of the
reflections' decoder (SP_ReflDecodeInit). Without the tables or an HRTF, W
and Y play as wide stereo, at the level of a sound panned ahead.
================
*/
#define SP_TAIL_STEREO		0.35355339f		// 0.5 / sqrt(2): W + Y at a centred pan's power per ear
#define SP_TAIL_GLIDE		0.1f			// s for a slot's coupling to move most of the way to a new value
#define SP_TAIL_NEAR		64.0f			// game units: past this, the send falls 3 dB each doubling of distance

/*
A tone over the engine's bands, as each band's energy factor: high for the
band above 8 kHz, 1 below 800 Hz, and the band between their geometric mean
(the square root of high), a straight line in dB across the bands
*/
float SP_BandTilt( float high, int band ) {
	return powf( MAX( high, 0.05f ), (float)band / ( SND_BANDS - 1 ) );
}

/*
The tail's tone (s_reflectionTailHighDecay, #261): band b's decay time over
the room's, as air and soft surfaces take more of the highs than the lows.
The highest band's is the setting, the lowest band's 1, and the bands
between lie on SP_BandTilt's line, so the middle band's is the setting's
square root.
*/
static float SP_TailTone( int band ) {
	return SP_BandTilt( sp_rs.tailHighDecay, band );
}

/*
The tail's parameters for a slot's room. The room comes with its model's
calibration (spRoomParams_t, snd_sp_room.c; #216). Where the model says so
(the estimate), the decay times are scaled by s_reflectionDecayScale and
the level by the scale's inverse, so the reverb keeps its energy: a shorter
one starts louder. Then the level is scaled by the model's own factor.
Last, for every model, the listener's tone and strength (#261): each band's
decay by SP_TailTone, with its level by the same factor, so the tail starts
as loud and dies sooner (duller, with the highs' setting below 1); and the
level by s_reflectionTailLevel dB, apart from the length.
*/
void SP_TailRoom( const spRoomParams_t *room, rvbParams_t *tail ) {
	const float scale = room->decayScaled ? MAX( sp_rs.tailDecay, 0.05f ) : 1.0f;
	const float strength = powf( 10.0f, 0.1f * sp_rs.tailLevel );
	int b;
	for ( b = 0; b < SND_BANDS; b++ ) {
		const float tone = SP_TailTone( b );
		tail->decay[b] = room->room.decay[b] * scale;
		tail->level[b] = room->room.level[b] * room->levelScale / scale;
		// with the early fill the tail starts later, by what it would have
		// decayed meanwhile, so that from the end of the early part on it is
		// as it was (#212): a factor of its own, after the room's level
		tail->level[b] *= SP_FillTailLevel( tail->decay[b] );
		// the tone from where the tail starts: it joins the early part as
		// before, whose own tone is s_reflectionEarlyTone's (#275)
		tail->decay[b] *= tone;
		tail->level[b] *= tone * strength;
	}
}

// the tail's gain for the share of its room's surfaces the listener sees:
// the share of the reverb's energy that reaches it
float SP_TailHeard( float share ) {
	return sqrtf( Com_Clamp( 0.0f, 1.0f, share ) );
}

/*
The early part's gain per band, image sources and fill alike (#275): the
tone (SP_BandTilt of tone, as amplitudes) and the strength in dB. Worked
out on the game side when the settings change, so the render side only
multiplies. 1 in each band at tone 1 and 0 dB, which change no sample.
*/
void SP_EarlyGains( float tone, float levelDb, float gain[SND_BANDS] ) {
	const float strength = powf( 10.0f, levelDb / 20.0f );
	int b;
	for ( b = 0; b < SND_BANDS; b++ )
		gain[b] = sqrtf( SP_BandTilt( tone, b ) ) * strength;
}

// the slots' tails to s_reflectionDecayScale, the tone and the strength, after a change
void SP_TailsRetune( void ) {
	int i;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		rvbParams_t p;
		if ( !sp_refl[i].tail || !sp_refl[i].roomKnown )
			continue;
		SP_TailRoom( &sp_refl[i].room, &p );
		RVB_Set( sp_refl[i].tail, &p );
	}
}

void SP_TailsInit( void ) {
	int i;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		sp_refl[i].tail = RVB_Create( (float)dma.speed );
		sp_refl[i].roomKnown = qfalse;
	}
}

void SP_TailsFree( void ) {
	int i;
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		RVB_Free( &sp_refl[i].tail );
}

// field: the tails' W, X, Y, Z (any order: they are alike) for this block
void SP_TailsOut( spReflDecode_t *d, float *const *field, float *l, float *r ) {
	int c, i;
	if ( d->bus && sp_rs.hrtf && sp_reflDecoder.channels == RVB_OUTPUTS ) {
		for ( c = 0; c < RVB_OUTPUTS; c++ )
			Com_Memcpy( AMB_BusInput( d->bus, c ), field[c], sp_block * sizeof( float ) );
		AMB_Decode( d->bus, l, r );
		for ( i = 0; i < sp_block; i++ ) {
			l[i] *= sp_reflDecodeGain;
			r[i] *= sp_reflDecodeGain;
		}
		return;
	}
	for ( i = 0; i < sp_block; i++ ) {
		l[i] = SP_TAIL_STEREO * ( field[0][i] + field[1][i] );
		r[i] = SP_TAIL_STEREO * ( field[0][i] - field[1][i] );
	}
}

// the image sources' early part (#16) over the engine's tail, or over Steam
// Audio's reflections with the lane (#14), which has their early part:
// rotated to the listener and added to l and r at the reflections' level
void SP_TailImagesOut( spReflDecode_t *d, vec3_t axis[3], float *l, float *r ) {
	float el[SP_MAX_BLOCK], er[SP_MAX_BLOCK], Re[AMB_MAX_CHANNELS * AMB_MAX_CHANNELS], m[3][3];
	float *we[AMB_MAX_CHANNELS], *in[AMB_MAX_CHANNELS];
	const int channels = sp_reflEarlyDecoder.channels;
	int c, i;
	if ( !sp_imageEarlyFed || !d->earlyBus || !sp_rs.hrtf || channels != SND_SH_CHANNELS( 3 ) )
		return;
	for ( i = 0; i < 3; i++ )
		VectorCopy( axis[i], m[i] );
	AMB_Rotation( &sp_reflEarlyRotator, (const float (*)[3])m, Re );
	if ( !d->primed ) {
		Com_Memcpy( d->earlyR, Re, sizeof( float ) * channels * channels );
		d->primed = qtrue;
	}
	for ( c = 0; c < channels; c++ ) {
		we[c] = sp_imageEarly[c];
		in[c] = AMB_BusInput( d->earlyBus, c );
	}
	AMB_Rotate( channels, d->earlyR, Re, (const float *const *)we, in, sp_block );
	Com_Memcpy( d->earlyR, Re, sizeof( float ) * channels * channels );
	AMB_Decode( d->earlyBus, el, er );
	for ( i = 0; i < sp_block; i++ ) {
		l[i] += el[i] * sp_reflDecodeGain;
		r[i] += er[i] * sp_reflDecodeGain;
	}
}

// a slot's tail into the field, at its coupling, gliding there over SP_TAIL_GLIDE
static void SP_TailMix( spReflSlot_t *slot, float *const *field ) {
	float own[RVB_OUTPUTS][SP_MAX_BLOCK], *ownp[RVB_OUTPUTS];
	const float g0 = slot->couplingNow;
	const float g1 = g0 + ( slot->coupling - g0 ) * MIN( 1.0f, sp_block / ( SP_TAIL_GLIDE * dma.speed ) );
	const float dg = ( g1 - g0 ) / sp_block;
	int c, i;
	for ( c = 0; c < RVB_OUTPUTS; c++ ) {
		Com_Memset( own[c], 0, sp_block * sizeof( float ) );
		ownp[c] = own[c];
	}
	// with the early fill, the send reaches the tail at the early part's end (#212)
	RVB_Process( slot->tail, SP_FillTailIn( slot - sp_refl, slot->fed ? slot->in : NULL ), sp_block, ownp );
	for ( c = 0; c < RVB_OUTPUTS; c++ ) {
		for ( i = 0; i < sp_block; i++ )
			field[c][i] += own[c][i] * ( g0 + dg * i );
	}
	slot->couplingNow = g1;
}

// a slot's room from the game side (SP_RoomUpdate); a playing tail glides to it
static void SP_ApplyRoom( const spRoomCmd_t *c ) {
	spReflSlot_t *slot;
	if ( c->slot < 0 || c->slot >= SP_REFL_SLOTS )
		return;
	slot = &sp_refl[c->slot];
	slot->coupling = SP_TailHeard( c->coupling );
	if ( slot->tail && !RVB_Ringing( slot->tail ) )
		slot->couplingNow = slot->coupling;
	if ( c->room ) {
		rvbParams_t p;
		slot->room = c->params;
		VectorCopy( c->at, slot->roomAt );
		slot->roomKnown = qtrue;
		SP_TailRoom( &slot->room, &p );
		if ( slot->tail )
			RVB_Set( slot->tail, &p );
	}
}


/*
With the lane (#14): each slot's send goes to the lane, which plays them
back delayed, and Steam Audio's paths and the image sources stay here. A
slot is free once its input has stopped, its paths have rung out and the
lane has found its reflections rung out since its last send.
*/
static void SP_MixLane( float *out ) {
	const int hold = (int)( SP_REFL_HOLD * dma.speed );
	const qboolean saPaths = !sp_rs.enginePathing;
	spLaneState_t st;
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	spReflSlot_t *slot;
	int i;

	SPH_PathsSetListener( sp_listener.axis );
	SPH_PathingSetRender( sp_rs.pathSource ? 1 : 0 );
	for ( i = 0, slot = sp_refl; i < SP_REFL_SLOTS; i++, slot++ ) {
		if ( slot->used && !slot->fed && sp_mixtime - slot->lastFed > hold )
			slot->used = qfalse;
		if ( slot->sumWeight > 0.0f ) {
			VectorScale( slot->sumPos, 1.0f / slot->sumWeight, slot->origin );
			VectorClear( slot->sumPos );
			slot->sumWeight = 0.0f;
		}
		if ( slot->used ) {
			const qboolean paths = saPaths && SPH_PathsProcess( i, slot->pathFed ? slot->pathIn : NULL );
			SP_LaneSend( sp_lane, i, slot->fed ? slot->in : NULL );
			if ( !slot->fed && !slot->pathFed && !paths && SP_LaneQuiet( sp_lane, i ) )
				slot->used = qfalse;		// rung out
		}
		st.active[i] = slot->used;
		VectorCopy( slot->origin, st.origins[i] );
		slot->fed = qfalse;
		slot->pathFed = qfalse;
	}
	VectorCopy( sp_listener.origin, st.origin );
	for ( i = 0; i < 3; i++ )
		VectorCopy( sp_listener.axis[i], st.axis[i] );
	st.bounces = sp_rs.reflBounces;
	st.intervalMs = sp_rs.reflInterval;
	st.imageMode = sp_rs.imageDest ? sp_rs.imageHandOver : SPH_IMAGES_OFF;
	st.hrtf = sp_rs.hrtf;
	st.magls = sp_rs.reflMagLS;
	SP_LaneEnd( sp_lane, &st );

	SP_LaneOut( sp_lane, l, r );
	if ( saPaths )
		SP_PathsOut( &sp_reflDecode, sp_listener.axis, l, r );
	if ( sp_rs.imageDest == SP_IMAGE_EARLY3 )
		SP_TailImagesOut( &sp_reflDecode, sp_listener.axis, l, r );
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}
}


/*
The early fill at order 3 (#344) goes into hoa5's bus, so it runs before the
bus is decoded: every slot's send into its line, then its taps onto the bus.
The tails read the lines in SP_MixReflections, which then moves them on a
block (SP_FillAdvance). Whether it ran this block: sp_fillOnBus.
*/
static qboolean sp_fillOnBus;

static void SP_MixFillBus( void ) {
	float *bus[SND_SH_CHANNELS( 3 )];
	spReflSlot_t *slot;
	int i;

	sp_fillOnBus = sp_rs.slotsActive && !( sp_reflActive && sp_lane ) && sp_rs.reflTail && sp_rs.fill && sp_rs.fillOrder3
		&& sp_rs.imageDest == SP_IMAGE_HOA5 && sp_renderer == &sr_hoa5 && sp_bus;
	if ( !sp_fillOnBus )
		return;
	for ( i = 0, slot = sp_refl; i < SP_REFL_SLOTS; i++, slot++ ) {
		// the slot's place now, as SP_MixReflections takes it, for the worker
		if ( slot->sumWeight > 0.0f ) {
			VectorScale( slot->sumPos, 1.0f / slot->sumWeight, slot->origin );
			VectorClear( slot->sumPos );
			slot->sumWeight = 0.0f;
		}
		SP_FillSend( i, slot->used, slot->fed ? slot->in : NULL );
	}
	for ( i = 0; i < SND_SH_CHANNELS( 3 ); i++ )
		bus[i] = AMB_BusInput( HOA_FarBus( sp_bus ), i );
	SP_FillMixBus( bus, sp_hrtfGain, sp_listener.axis );
}


static void SP_MixReflections( float *out ) {
	const int hold = (int)( SP_REFL_HOLD * dma.speed );
	vec3_t origins[SP_REFL_SLOTS];
	qboolean active[SP_REFL_SLOTS];
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	float field[RVB_OUTPUTS][SP_MAX_BLOCK], *fieldp[RVB_OUTPUTS];
	qboolean tails = qfalse;
	spReflSlot_t *slot;
	int i;

	int64_t t;

	if ( !sp_rs.slotsActive )
		return;
	if ( sp_reflActive && sp_lane ) {
		t = sp_rs.profile ? Sys_Microseconds() : 0;
		SP_MixLane( out );
		if ( t )
			SP_Lap( &sp_stageNow[SPS_LANE], t );
		return;
	}

	t = sp_rs.profile ? Sys_Microseconds() : 0;
	if ( sp_rs.reflTail ) {
		for ( i = 0; i < RVB_OUTPUTS; i++ ) {
			Com_Memset( field[i], 0, sp_block * sizeof( float ) );
			fieldp[i] = field[i];
		}
	}

	if ( sp_reflActive ) {
		SPH_ReflectionsSetLive( sp_rs.reflBounces, sp_rs.reflInterval );
		SPH_ReflectionsSetImageSources( sp_rs.imageDest ? sp_rs.imageHandOver : SPH_IMAGES_OFF );
		SPH_PathingSetRender( sp_rs.pathSource ? 1 : 0 );
	}
	for ( i = 0, slot = sp_refl; i < SP_REFL_SLOTS; i++, slot++ ) {
		// rung out (the engine's tail rings out first, if longer)
		if ( slot->used && !slot->fed && sp_mixtime - slot->lastFed > hold
			&& !( sp_rs.reflTail && slot->tail && ( RVB_Ringing( slot->tail ) || SP_FillTailPending( i ) ) ) )
			slot->used = qfalse;
		if ( slot->sumWeight > 0.0f ) {
			VectorScale( slot->sumPos, 1.0f / slot->sumWeight, slot->origin );
			VectorClear( slot->sumPos );
			slot->sumWeight = 0.0f;
		}
		active[i] = slot->used;
		VectorCopy( slot->origin, origins[i] );
		if ( sp_rs.reflTail && sp_rs.fill && !sp_fillOnBus )
			SP_FillSend( i, slot->used, slot->fed ? slot->in : NULL );		// the early fill's line (#212)
		if ( slot->used && sp_reflActive
			&& !SPH_ReflectionsProcess( i, slot->fed ? slot->in : NULL, slot->pathFed && !sp_rs.enginePathing ? slot->pathIn : NULL ) )
			slot->used = qfalse;		// rung out
		if ( slot->used && sp_rs.reflTail && slot->tail ) {
			tails = qtrue;
			if ( slot->fed || RVB_Ringing( slot->tail ) || SP_FillTailPending( i ) )
				SP_TailMix( slot, fieldp );
		}
		slot->fed = qfalse;
		slot->pathFed = qfalse;
	}
	if ( t ) t = SP_Lap( &sp_stageNow[SPS_REFL_SLOTS], t );
	if ( sp_rs.reflTail ) {
		// the early fill into the tail's field (#212); at order 3 onto hoa5's
		// bus, done before it (SP_MixFillBus), or onto the image sources'
		// order-3 early bus, in world axes, which SP_TailImagesOut turns (#344)
		if ( sp_fillOnBus ) {
			SP_FillAdvance();
		} else if ( sp_rs.fill && sp_rs.fillOrder3 && sp_rs.imageDest == SP_IMAGE_EARLY3 && sp_imageEarlyFed ) {
			float *early[SND_SH_CHANNELS( 3 )];
			for ( i = 0; i < SND_SH_CHANNELS( 3 ); i++ )
				early[i] = sp_imageEarly[i];
			SP_FillMixBus( early, 1.0f, NULL );
			SP_FillAdvance();
		} else if ( sp_rs.fill ) {
			SP_FillMix( fieldp );
		} else {
			SP_FillIdle();
		}
		// decoded while any slot runs, so the decoder's own filters ring out
		// too; the image sources' early part on top
		if ( tails || sp_imageEarlyFed ) {
			SP_TailsOut( &sp_reflDecode, fieldp, l, r );
			SP_TailImagesOut( &sp_reflDecode, sp_listener.axis, l, r );
			for ( i = 0; i < sp_block; i++ ) {
				out[i * 2] += l[i];
				out[i * 2 + 1] += r[i];
			}
		}
		if ( t )
			SP_Lap( &sp_stageNow[SPS_REFL_OUT], t );
		return;
	}
	if ( !sp_reflActive )
		return;		// the engine's pathing alone: the slots' paths are played by SP_MixPaths

	SP_ReflectionsOut( &sp_reflDecode, sp_listener.axis, l, r, qtrue );
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}

	SPH_ReflectionsUpdate( sp_listener.origin, sp_listener.axis, (const vec3_t *)origins, active );
	if ( t )
		SP_Lap( &sp_stageNow[SPS_REFL_OUT], t );
}


// the slots' paths into out (interleaved stereo); before the bus is mixed
static void SP_MixPaths( float *out ) {
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	qboolean any = qfalse;
	int i;

	if ( !sp_rs.slotsActive )
		return;
	Com_Memset( l, 0, sizeof( l ) );
	Com_Memset( r, 0, sizeof( r ) );
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		spReflSlot_t *slot = &sp_refl[i];
		if ( !PTHV_Playing( &slot->paths ) )
			continue;
		PTHV_Render( &slot->paths, slot->pathFed ? slot->pathIn : NULL, sp_listener.axis, sp_block, l, r );
		any = qtrue;
	}
	if ( !any )
		return;
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}
}




/*
================
SP_Spatialize

Sets the targets for the next block of a voice of volume masterVol (0..255)
at origin. Head-locked voices (the listener's own sounds) are centred at
full volume, as in the classic mixer.
================
*/
// the glided gains, in one order: left, right, mono (HRTF), reflection send, path send
static void SP_GainCurrents( const spSpatial_t *sp, float g[SP_GAINS] ) {
	g[0] = sp->current[0];
	g[1] = sp->current[1];
	g[2] = sp->monoCurrent;
	g[3] = sp->reflCurrent;
	g[4] = sp->pathCurrent;
}

static void SP_GainTargets( const spSpatial_t *sp, float g[SP_GAINS] ) {
	g[0] = sp->target[0];
	g[1] = sp->target[1];
	g[2] = sp->monoTarget;
	g[3] = sp->reflTarget;
	g[4] = sp->pathTarget;
}

static void SP_SetCurrents( spSpatial_t *sp, const float g[SP_GAINS] ) {
	sp->current[0] = g[0];
	sp->current[1] = g[1];
	sp->monoCurrent = g[2];
	sp->reflCurrent = g[3];
	sp->pathCurrent = g[4];
}


/*
================
SP_GlideBlock

Sets the gains and the direction for the end of the next block: the share
of the glide that block completes, from the values at the last update to
its targets. The gains ramp per sample within the block, from the end of
the previous block to these. Targets changed without an update (a loop
fading out) are followed as well.
================
*/
static void SP_GlideBlock( spSpatial_t *sp ) {
	float to[SP_GAINS], f = 1.0f;
	int i;

	if ( sp->glideLen > sp_block && sp->glidePos + sp_block < sp->glideLen )
		f = (float)( sp->glidePos + sp_block ) / sp->glideLen;
	SP_GainTargets( sp, to );
	for ( i = 0; i < SP_GAINS; i++ )	// at f = 1 the targets themselves, not from + (to - from)
		sp->end[i] = f >= 1.0f ? to[i] : sp->from[i] + ( to[i] - sp->from[i] ) * f;
	if ( f >= 1.0f ) {
		sp->endPose = sp->toPose;
	} else {
		vec3_t d;
		for ( i = 0; i < 3; i++ )
			d[i] = sp->fromPose.dir[i] + ( sp->toPose.dir[i] - sp->fromPose.dir[i] ) * f;
		// opposite directions blend through zero: keep the target there
		if ( VectorNormalize( d ) > 1e-3f )
			VectorCopy( d, sp->endPose.dir );
		else
			VectorCopy( sp->toPose.dir, sp->endPose.dir );
		sp->endPose.width = sp->fromPose.width + ( sp->toPose.width - sp->fromPose.width ) * f;
		// 0 is none, not nearest: from or to none, the target (the shelves glide per block)
		sp->endPose.distance = ( sp->fromPose.distance > 0.0f && sp->toPose.distance > 0.0f )
			? sp->fromPose.distance + ( sp->toPose.distance - sp->fromPose.distance ) * f : sp->toPose.distance;
	}
}


/*
================
SP_DistanceCues

The distance cues of #15, from an update's distance in game units: air
absorption's pole, and for one-shot Doppler the speed at which the
distance changes, over the game time since the previous update. The speed
comes from the updates after a voice's START, from the second on: the
START's position can be from the same frame as the first update's. A
distance changing faster than SP_DOPPLER_MAX of the speed of sound has
jumped (a teleport): the speed is kept.
================
*/
static void SP_DistanceCues( spSpatial_t *sp, float dist ) {
	sp->airTarget = sp_rs.airAbsorption ? AIR_Pole( dist / SP_UNITS_PER_METRE, dma.speed ) : 0.0f;
	if ( !sp->primed ) {
		sp->airCurrent = sp->airTarget;
		sp->airEngaged = qfalse;
		sp->dopplerDist = -1.0f;
		sp->dopplerSpeed = sp->dopplerNow = 0.0f;
		return;
	}
	if ( !sp->doppler )
		return;
	if ( sp->dopplerDist >= 0.0f && sp_updateSpan > 0 ) {
		const float speed = ( dist - sp->dopplerDist ) * dma.speed / sp_updateSpan;
		if ( fabsf( speed ) <= SP_DOPPLER_MAX * SP_SOUND_SPEED )
			sp->dopplerSpeed = speed;
	}
	sp->dopplerDist = dist;
}


// one-shot Doppler (#15): the read rate of the next block, its speed glided on
static double SP_DopplerRate( spSpatial_t *sp ) {
	const float k = 1.0f - expf( -(float)sp_block / ( SP_DOPPLER_GLIDE * dma.speed ) );
	sp->dopplerNow += k * ( sp->dopplerSpeed - sp->dopplerNow );
	return 1.0 - (double)sp->dopplerNow / SP_SOUND_SPEED;
}


/*
================
SP_Width

The half-angle of the cone that a sphere of the given radius fills, seen
from dist away (#88): asin(radius / dist) outside the sphere; inside it,
from 90 degrees at the surface to 180 at the centre, so the width has no
step when the listener walks in. 0 for a point source (radius 0).
================
*/
float SP_Width( float radius, float dist ) {
	if ( radius <= 0.0f )
		return 0.0f;
	if ( dist > radius )
		return asinf( radius / dist );
	return (float)M_PI - asinf( dist / radius );
}


/*
================
SP_Spatialize

Sets a voice's targets for a source at origin. radius: the size of the
source, in game units (0 for a point source), which gives it a width.
occl: the game side's occlusion for the voice (SP_OcclUpdate).
================
*/
void SP_Spatialize( spSpatial_t *sp, const spListener_t *listener, const vec3_t origin, float masterVol, float radius,
	qboolean headLocked, const spOccl_t *occl ) {
	vec3_t dir;
	float dist, atten = 1.0f, lscale, rscale, dot, straight = 0.0f;

	sp->headLocked = headLocked;
	sp->width = 0.0f;
	sp->distance = 0.0f;
	VectorCopy( headLocked ? listener->origin : origin, sp->origin );
	// Steam Audio's reflections handle their own distance falloff and carry
	// its normalisation; the engine's tail's send is set below
	sp->reflTarget = masterVol * sp_rs.reflGain * sp_saGain / 256.0f;
	// the image sources (#16) apply their own distance law and normalisation
	sp->imageTarget = masterVol * sp_rs.reflGain / 256.0f;

	if ( headLocked ) {
		sp->target[0] = sp->target[1] = masterVol / 256.0f;
		sp->monoTarget = 0.0f;
		VectorSet( sp->dir, 1.0f, 0.0f, 0.0f );
	} else {
		VectorSubtract( origin, listener->origin, dir );
		dist = VectorNormalize( dir );
		straight = dist;
		sp->width = SP_Width( radius, dist );
		if ( sp_rs.nearField ) {
			// on top of the listener counts as nearest, not as none. A wide
			// source's shelf fades with its width (#13 review): its distance
			// moves out as the cone grows, twice as far at a half-angle of
			// 90 degrees and past any set's distance as the cone closes round
			// the listener, so a point keeps its whole shelf, a source all
			// round the listener has none, and nothing steps in between
			const float point = 1.0f - sp->width / (float)M_PI;
			if ( point > 1e-3f )
				sp->distance = MAX( dist, 1.0f ) / SP_UNITS_PER_METRE / point;
		}

		if ( dist < 1.0f ) {
			// on top of the listener: no meaningful direction
			VectorSet( sp->dir, 1.0f, 0.0f, 0.0f );
		} else {
			VectorRotate( dir, listener->axis, sp->dir );
		}

		dist -= SP_FULLVOLUME;
		if ( dist < 0.0f )
			dist = 0.0f;
		atten = 1.0f - dist * SP_ATTENUATE;
		if ( atten < 0.0f )
			atten = 0.0f;

		dot = -sp->dir[1];	// +1 = fully right, -1 = fully left
		if ( sp->width > 0.0f ) {
			// a wide source pans by its mean direction, which is shorter (SND_CapGains)
			float g[2];
			SND_CapGains( 1, sp->width, g );
			dot *= g[1];
		}
		if ( dma.channels == 1 ) {
			lscale = rscale = 1.0f;
		} else {
			rscale = 0.5f * ( 1.0f + dot );
			lscale = 0.5f * ( 1.0f - dot );
			if ( rscale < 0.0f ) rscale = 0.0f;
			if ( lscale < 0.0f ) lscale = 0.0f;
		}

		sp->target[0] = masterVol * atten * lscale / 256.0f;
		sp->target[1] = masterVol * atten * rscale / 256.0f;
		sp->monoTarget = masterVol * atten * sp_hrtfGain / 256.0f;
	}

	sp->occlAmount = occl->amount;
	VectorCopy( occl->loss, sp->occlTarget );
	SP_DistanceCues( sp, straight );

	// the engine's tail (#17) plays the room round the sound at the room's
	// level against the sound 1 m away. Its send falls 3 dB each doubling of
	// distance past SP_TAIL_NEAR, as Steam Audio's late reverb does on q3dm1;
	// the slot's coupling takes care of rooms the listener isn't in
	if ( sp_rs.reflTail )
		sp->reflTarget = masterVol * sp_rs.reflGain / 256.0f * ( straight > SP_TAIL_NEAR ? sqrtf( SP_TAIL_NEAR / straight ) : 1.0f );

	// pathing carries what occlusion takes off the direct sound (judged by
	// the mid band) round the obstacles, so a sound behind a wall is heard
	// from the doorway it would come through. Steam Audio scales each path
	// by 1/length (in metres) and filters it for the bends; the send undoes
	// that 1/r for the straight-line distance and applies the game's own
	// falloff instead, so an unobstructed path would match the direct sound
	// and a detour costs straight/path length on top of the bends.
	if ( sp_rs.pathing && !headLocked && sp->occlTarget[1] > 0.0f ) {
		// the engine's paths play through the direct sound's renderer, Steam Audio's through its HRTF
		const float norm = sp_rs.enginePathing ? sp_hrtfGain : sp_saGain;
		const float lost = 1.0f - powf( 10.0f, -sp->occlTarget[1] / 20.0f );
		const float metres = MAX( straight / SP_UNITS_PER_METRE, 1.0f );
		sp->pathTarget = masterVol * atten * metres * sp_rs.pathingGain * norm * lost / 256.0f;
	} else {
		sp->pathTarget = 0.0f;
	}

	if ( !sp->primed ) {
		sp->current[0] = sp->target[0];
		sp->current[1] = sp->target[1];
		sp->monoCurrent = sp->monoTarget;
		sp->reflCurrent = sp->reflTarget;
		sp->pathCurrent = sp->pathTarget;
		VectorCopy( sp->occlTarget, sp->occlCurrent );
		sp->occlEngaged = qfalse;
		sp->primed = qtrue;
		Com_Memset( &sp->split, 0, sizeof( sp->split ) );
		VectorCopy( sp->dir, sp->toPose.dir );
		sp->toPose.width = sp->width;
		sp->toPose.distance = sp->distance;
		sp->fromPose = sp->endPose = sp->toPose;
		VectorCopy( sp->dir, sp->prevDir );
	} else {
		// an update to a playing voice: glide on from where it is now
		sp->fromPose = sp->endPose;
		VectorCopy( sp->dir, sp->toPose.dir );
		sp->toPose.width = sp->width;
		sp->toPose.distance = sp->distance;
		if ( sp_rs.glide == 2 && sp_glideSpan > 0 ) {
			// reach where the direction will be by the next update, if it keeps turning as it did
			vec3_t ahead;
			int i;
			for ( i = 0; i < 3; i++ )
				ahead[i] = 2.0f * sp->dir[i] - sp->prevDir[i];
			if ( VectorNormalize( ahead ) > 1e-3f )
				VectorCopy( ahead, sp->toPose.dir );
		}
		VectorCopy( sp->dir, sp->prevDir );
	}
	SP_GainCurrents( sp, sp->from );
	sp->glideLen = MAX( sp_glideSpan, sp_block );
	sp->glidePos = 0;
}


// voices of sp_renderer; without one there is no HRTF and sounds are panned.
// bus: the voice's mix's bus (sp_bus, or a test's own from SP_NewBus)
void *SP_NewVoice( srBus_t *bus ) {
	return sp_renderer ? sp_renderer->CreateVoice( bus ) : NULL;
}

// a bus for a mix of its own; NULL for a renderer without buses
srBus_t *SP_NewBus( void ) {
	return ( sp_renderer && sp_renderer->CreateBus ) ? sp_renderer->CreateBus() : NULL;
}

void SP_FreeBus( srBus_t **bus ) {
	if ( *bus && sp_renderer )
		sp_renderer->ReleaseBus( bus );
	*bus = NULL;
}

// adds a block of the bus's sound to out (interleaved stereo), after its voices
void SP_MixBus( srBus_t *bus, float *out ) {
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	int64_t t0;
	int i;
	if ( !bus )
		return;
	t0 = Sys_Microseconds();
	sp_renderer->MixBus( bus, l, r );
	sp_stats.busUs += Sys_Microseconds() - t0;
	sp_stats.busBlocks++;
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}
}

// adds a block of the spread bus's sound to out (interleaved stereo), after its voices
void SP_MixSpread( sprBus_t *spread, float *out ) {
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	int64_t t0;
	int i;
	if ( !spread )
		return;
	t0 = Sys_Microseconds();
	SPR_Mix( spread, l, r );
	sp_stats.busUs += Sys_Microseconds() - t0;
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}
}

void SP_FreeVoice( void **voice ) {
	if ( *voice && sp_renderer )
		sp_renderer->ReleaseVoice( voice );
	*voice = NULL;
}

void SP_ClearVoice( void *voice ) {
	if ( voice && sp_renderer )
		sp_renderer->ResetVoice( voice );
}


static qboolean SP_UseHRTF( const spSpatial_t *sp ) {
	return sp->hrtf && !sp->headLocked && sp_rs.hrtf && dma.channels == 2;
}


/*
================
SP_ReadBetween

SP_Read for a one-shot read between its samples (one-shot Doppler, #15):
frame i is at *phase + rate i, from the fractional-delay kernel over the
samples round it (none before the sound's start or past its end).
================
*/
static int SP_ReadBetween( const spSfx_t *sfx, double *phase, double rate, float *left, float *right ) {
	const short *data = sfx->data;
	const int taps = SND_FD_HALF * 2, frames = sfx->frames;
	const float scale = 1.0f / 32768.0f;
	int i, j, n = 0;

	for ( i = 0; i < sp_block; i++ ) {
		const double pos = *phase + rate * i;
		const float *k;
		float l = 0.0f, r = 0.0f;
		int c, first, j0, j1;

		if ( pos >= frames )
			break;
		k = SND_KernelRow( sp_fdKernel, SND_FD_PHASES, SND_FD_HALF, pos, &c );
		first = c - SND_FD_HALF + 1;		// the sample that tap 0 weights
		j0 = MAX( 0, -first );
		j1 = MIN( taps, frames - first );
		if ( sfx->channels == 2 ) {
			for ( j = j0; j < j1; j++ ) {
				l += k[j] * data[( first + j ) * 2];
				r += k[j] * data[( first + j ) * 2 + 1];
			}
		} else {
			for ( j = j0; j < j1; j++ )
				l += k[j] * data[first + j];
			r = l;
		}
		if ( right ) {
			left[i] = l * scale;
			right[i] = r * scale;
		} else {
			left[i] = 0.5f * ( l + r ) * scale;
		}
		n++;
	}
	for ( i = n; i < sp_block; i++ ) {
		left[i] = 0.0f;
		if ( right )
			right[i] = 0.0f;
	}
	*phase += rate * sp_block;
	return n;
}


/*
================
SP_Read

Reads up to sp_block frames of a voice from *phase, advancing by rate per
frame, into left/right (or mono when right is NULL, stereo sounds are
averaged). Unread frames are zeroed. Returns the frames read (less than
sp_block only for a one-shot that ended). A one-shot off its samples (one-
shot Doppler) is read with the fractional-delay kernel (SP_ReadBetween);
loops resampled for the game's Doppler interpolate linearly, as the
classic mixer does.
================
*/
int SP_Read( const spSfx_t *sfx, double *phase, double rate, qboolean loop, float *left, float *right ) {
	const short *data = sfx->data;
	const int frames = sfx->frames;
	const float scale = 1.0f / 32768.0f;
	int i, n = 0;

	if ( data && frames > 0 && !loop && ( rate != 1.0 || *phase != floor( *phase ) ) )
		return SP_ReadBetween( sfx, phase, rate, left, right );
	if ( data && frames > 0 && rate == 1.0 && !loop ) {
		// one-shot at native rate: integer stepping
		const int p = (int)*phase;
		n = frames - p;
		if ( n > sp_block ) n = sp_block;
		if ( n < 0 ) n = 0;
		for ( i = 0; i < n; i++ ) {
			float l, r;
			if ( sfx->channels == 2 ) {
				l = data[( p + i ) * 2] * scale;
				r = data[( p + i ) * 2 + 1] * scale;
			} else {
				l = r = data[p + i] * scale;
			}
			if ( right ) {
				left[i] = l;
				right[i] = r;
			} else {
				left[i] = 0.5f * ( l + r );
			}
		}
		*phase = p + n;
	} else if ( data && frames > 0 ) {
		// looping and/or resampled (doppler): linear interpolation
		for ( i = 0; i < sp_block; i++ ) {
			double ph = *phase;
			int a, b;
			float f, l, r;

			if ( ph >= frames ) {
				if ( !loop )
					break;
				ph = fmod( ph, frames );
			}
			a = (int)ph;
			b = a + 1;
			if ( b >= frames )
				b = loop ? 0 : a;
			f = (float)( ph - a );

			if ( sfx->channels == 2 ) {
				l = ( data[a * 2] + f * ( data[b * 2] - data[a * 2] ) ) * scale;
				r = ( data[a * 2 + 1] + f * ( data[b * 2 + 1] - data[a * 2 + 1] ) ) * scale;
			} else {
				l = r = ( data[a] + f * ( data[b] - data[a] ) ) * scale;
			}
			if ( right ) {
				left[i] = l;
				right[i] = r;
			} else {
				left[i] = 0.5f * ( l + r );
			}
			*phase = ph + rate;
			n++;
		}
	}

	for ( i = n; i < sp_block; i++ ) {
		left[i] = 0.0f;
		if ( right )
			right[i] = 0.0f;
	}
	return n;
}


/*
================
SP_MixVoice

Mixes one block of a voice into out (interleaved stereo), ramping gains
from the previous block's values to the targets. spread: the mix's spread
bus, for the diffuse share of a wide source (#88); NULL plays it through
the renderer alone. Returns the frames read.
================
*/
int SP_MixVoice( const spSfx_t *sfx, double *phase, double rate, qboolean loop, spSpatial_t *sp, sprBus_t *spread, float *out ) {
	float a[SP_MAX_BLOCK], b[SP_MAX_BLOCK];
	const float step = 1.0f / sp_block;
	int i, n;

	const srPose_t start = sp->endPose;
	int64_t t = sp_rs.profile ? Sys_Microseconds() : 0;

	SP_GlideBlock( sp );
	if ( sp->doppler )
		rate *= SP_DopplerRate( sp );

	if ( SP_UseHRTF( sp ) ) {
		float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
		const float g0 = sp->monoCurrent, dg = ( sp->end[2] - sp->monoCurrent ) * step;
		const qboolean fresh = *phase == 0.0;		// the sound's first block, from its start
		n = SP_Read( sfx, phase, rate, loop, a, NULL );
		if ( t ) t = SP_Lap( &sp_stageNow[SPS_READ], t );
		SP_ReflSend( sp, a );
		SP_ImageSendBlock( sp, a, sp->imageTarget, fresh );
		if ( t ) t = SP_Lap( &sp_stageNow[SPS_SEND], t );
		SP_Occlude( sp, a, NULL );
		SP_AirAbsorb( sp, a, NULL );
		if ( t ) t = SP_Lap( &sp_stageNow[SPS_FILTER], t );
		for ( i = 0; i < sp_block; i++ )
			a[i] *= g0 + dg * i;
		{
			srPose_t from = start, to = sp->endPose;
			int64_t t0;
			// a wide source: the diffuse share into the mix's spread bus, the direct share through the renderer
			if ( spread )
				SPR_Split( spread, &sp->split, a, &start, &sp->endPose, a, &from, &to );
			t0 = Sys_Microseconds();
			sp_renderer->Process( sp->hrtf, a, &from, &to, l, r );
			sp_stats.hrtfUs += Sys_Microseconds() - t0;
			sp_stats.hrtfBlocks++;
		}
		for ( i = 0; i < sp_block; i++ ) {
			out[i * 2] += l[i];
			out[i * 2 + 1] += r[i];
		}
		sp->tail = qtrue;
	} else {
		const float l0 = sp->current[0], dl = ( sp->end[0] - sp->current[0] ) * step;
		const float r0 = sp->current[1], dr = ( sp->end[1] - sp->current[1] ) * step;
		n = SP_Read( sfx, phase, rate, loop, a, b );
		if ( t ) t = SP_Lap( &sp_stageNow[SPS_READ], t );
		if ( sp_rs.slotsActive && sp->reflKey ) {
			float m[SP_MAX_BLOCK];
			m[0] = 0.0f;		// for gcc, which can't see sp_block > 0 and calls m maybe uninitialised
			for ( i = 0; i < sp_block; i++ )
				m[i] = 0.5f * ( a[i] + b[i] );
			SP_ReflSend( sp, m );
		}
		if ( t ) t = SP_Lap( &sp_stageNow[SPS_SEND], t );
		SP_Occlude( sp, a, b );
		SP_AirAbsorb( sp, a, b );
		if ( t ) t = SP_Lap( &sp_stageNow[SPS_FILTER], t );
		for ( i = 0; i < sp_block; i++ ) {
			out[i * 2] += a[i] * ( l0 + dl * i );
			out[i * 2 + 1] += b[i] * ( r0 + dr * i );
		}
	}

	if ( t )
		SP_Lap( &sp_stageNow[SPS_RENDER], t );
	SP_SetCurrents( sp, sp->end );
	sp->glidePos += sp_block;
	return n;
}


/*
================
SP_MixTail

Mixes the remaining output of a voice's HRTF filter after its sound ended.
================
*/
static void SP_MixTail( spSpatial_t *sp, float *out ) {
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	int i;
	if ( !sp->hrtf || !sp->tail )
		return;
	sp->tail = sp_renderer->Tail( sp->hrtf, l, r );
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}
}

// =======================================================================
// Mixing (render side)
// =======================================================================

static void SP_ChannelFree( spChannel_t *ch ) {
	const int i = ch - sp_channels;
	// hand the filter over so its tail can play out
	sp_chanTail[i].hrtf = ch->spatial.hrtf;
	sp_chanTail[i].tail = ch->spatial.tail;
	SP_ImageRelease( &ch->spatial );		// its reflections ring out
	if ( ch->sfx )
		Snd_AtomicSet( &sp_chanDone[i], ch->seq );		// the game side may use the slot again
	Com_Memset( ch, 0, sizeof( *ch ) );
}


static void SP_LoopStopped( int entnum ) {
	SP_ImageRelease( &sp_entities[entnum].spatial );
	sp_entities[entnum].playing = NULL;
	sp_entities[entnum].spatial.primed = qfalse;
	Snd_AtomicSet( &sp_loopPlaying[entnum], 0 );
}


// =======================================================================
// Master limiter
//
// HRTF, reflections and sound coming round corners all add energy, so a
// loud fight can go over full scale, and hard clipping it is heard as pops.
// Before conversion the mix goes through a peak limiter with no lookahead
// (#2: nothing on the direct path may delay it): when a frame would go over
// the ceiling the gain drops at once to what that frame needs, then recovers
// over about 80 ms. Only the first peak of a loud sound is flattened; the
// rest pass at the reduced gain instead of being clipped one after another.
// Audio below the ceiling passes unchanged.
// =======================================================================

#define SP_LIM_CEILING	0.98f
#define SP_LIM_RELEASE	0.08f	// seconds

static float	sp_limGain;

void SP_LimiterReset( void ) {
	sp_limGain = 1.0f;
}

static void SP_Limit( float *buf, int frames ) {
	const float release = 1.0f - expf( -1.0f / ( SP_LIM_RELEASE * dma.speed ) );
	int i;

	for ( i = 0; i < frames; i++ ) {
		const float peak = MAX( fabsf( buf[i * 2] ), fabsf( buf[i * 2 + 1] ) );
		sp_limGain += ( 1.0f - sp_limGain ) * release;
		if ( peak * sp_limGain > SP_LIM_CEILING )
			sp_limGain = SP_LIM_CEILING / peak;
		if ( sp_limGain < sp_stats.limMin )
			sp_stats.limMin = sp_limGain;
		buf[i * 2] *= sp_limGain;
		buf[i * 2 + 1] *= sp_limGain;
	}
}

// =======================================================================
// Taking what the game side sent (render side)
//
// Commands are taken in the order they were pushed. S_Respatialize's
// snapshot applies where its SPC_RESPATIALIZE stands in the queue, so a
// sound started after it in the same frame is placed with the new pose;
// the loop set and the doppler rates of each later publish apply before the
// next block. With the mixer thread the game side can be ahead: a marker
// then applies the latest snapshot, and markers already covered are skipped.
// =======================================================================

const spSnapshot_t	*sp_snapFront;	// the last snapshot taken
int					sp_snapTime;	// sp_mixtime when it was taken

// a map speaker's radius: its own size (s_ambientSizes, #159 item 3), else s_ambientRadius, live
static float SP_AmbientRadius( float size ) {
	return size > 0.0f ? size : sp_rs.ambientRadius;
}


// a one-shot's size: a point, or a map speaker's (#159), as the loops have
static float SP_ChannelRadius( const spChannel_t *ch ) {
	return ch->ambient ? SP_AmbientRadius( ch->ambientSize ) : 0.0f;
}


static void SP_ApplyStart( const spStartCmd_t *c ) {
	spChannel_t *ch = &sp_channels[c->slot];

	Com_Memset( ch, 0, sizeof( *ch ) );
	ch->sfx = c->sfx;
	ch->seq = c->seq;
	ch->masterVol = c->masterVol;
	ch->ambient = c->ambient;
	ch->ambientSize = c->ambientSize;

	// this slot's HRTF filter: drop any tail from its previous sound
	ch->spatial.hrtf = sp_chanHRTF[c->slot];
	sp_chanTail[c->slot].tail = qfalse;
	SP_ClearVoice( ch->spatial.hrtf );
	ch->spatial.doppler = sp_rs.dopplerOneShot && !c->headLocked;

	// reflections are shared per entity, or per channel for sounds at a fixed
	// spot; a local sound has none (#155), so it feeds no slot
	ch->spatial.reflKey = c->local ? 0 : 1 + ( c->fixedOrigin ? MAX_GENTITIES + c->slot : c->entnum );

	// spatialize now so the first block has the right gains
	SP_Spatialize( &ch->spatial, &sp_listener, c->origin, ch->masterVol, SP_ChannelRadius( ch ), c->headLocked, &c->occl );
}


static void SP_ApplyRespatialize( const spSnapshot_t *snap ) {
	spChannel_t *ch;
	spEntity_t *ent;
	int i;

	sp_respatApplied = snap->respatSeq;
	sp_glideSpan = snap->glideSpan;
	sp_updateSpan = snap->updateSpan;
	sp_listener = snap->listener;
	SP_SetMoverPoses( &snap->movers );

	for ( i = 0, ch = sp_channels; i < MAX_CHANNELS; i++, ch++ ) {
		const spChanInput_t *in = &snap->chans[i];
		// a slot the game side has since given another sound is placed by its START
		if ( !ch->sfx || in->seq != ch->seq )
			continue;
		// the listener's own sounds are always full volume and centred
		SP_Spatialize( &ch->spatial, &sp_listener, in->origin, ch->masterVol, SP_ChannelRadius( ch ), in->headLocked, &in->occl );
	}

	for ( i = 0, ent = sp_entities; i < MAX_GENTITIES; i++, ent++ ) {
		const spLoopInput_t *in = ( i < snap->numLoops ) ? &snap->loops[i] : NULL;
		if ( in && in->sfx ) {
			qboolean fresh;
			if ( ent->playing != in->sfx ) {
				// new or changed loop: start on the shared cycle, like the classic mixer
				ent->playing = in->sfx;
				ent->phase = (unsigned)( sp_mixtime - sp_loopEpoch ) % in->sfx->frames;
				ent->spatial.primed = qfalse;
				ent->spatial.reflKey = 1 + i;
				if ( !ent->spatial.hrtf )
					ent->spatial.hrtf = in->voice;
				SP_ClearVoice( ent->spatial.hrtf );
				Snd_AtomicSet( &sp_loopPlaying[i], 1 + (int)( in->sfx - sp_sfx ) );
			}
			fresh = !ent->spatial.primed;
			SP_Spatialize( &ent->spatial, &sp_listener, in->origin, in->mapSpeaker ? SP_SPHERE_VOL : SP_MASTER_VOL,
				in->mapSpeaker ? SP_AmbientRadius( in->size ) : 0.0f, qfalse, &in->occl );
			if ( ent->fadeIn ) {
				// back after the stale fade (pull rendering): a loop that faded
				// all the way out glides up from silence instead of starting at
				// full gain; one that hadn't glides back from where it got to
				if ( fresh ) {
					static const float silent[SP_GAINS];
					SP_SetCurrents( &ent->spatial, silent );
					Com_Memcpy( ent->spatial.from, silent, sizeof( silent ) );
				}
				ent->fadeIn = qfalse;
			}
		} else if ( ent->playing ) {
			// fade out over the next block instead of cutting off
			ent->spatial.target[0] = ent->spatial.target[1] = 0.0f;
			ent->spatial.monoTarget = 0.0f;
			ent->spatial.reflTarget = 0.0f;
			ent->spatial.pathTarget = 0.0f;
			ent->spatial.imageTarget = 0.0f;
			ent->fadeIn = qfalse;
		} else {
			ent->fadeIn = qfalse;	// the game dropped the loop meanwhile
		}
	}
}


static void SP_ApplyLive( const spSnapshot_t *snap ) {
	int i;
	for ( i = 0; i < MAX_GENTITIES; i++ ) {
		spEntity_t *ent = &sp_entities[i];
		if ( i < snap->numLoops ) {
			ent->active = snap->live[i].active;
			ent->doppler = snap->live[i].doppler;
			ent->dopplerScale = snap->live[i].dopplerScale;
		} else {
			ent->active = qfalse;
		}
	}
}


// respatialize: at an SPC_RESPATIALIZE, apply the pose too if it is newer
static void SP_TakeSnapshot( qboolean respatialize ) {
	const spSnapshot_t *snap = SP_TripleTake( &sp_snapLink );
	if ( snap ) {
		sp_snapFront = snap;
		sp_snapTime = sp_mixtime;
		SP_ApplyLive( snap );
	}
	if ( respatialize && sp_snapFront && sp_snapFront->respatSeq - sp_respatApplied > 0 )
		SP_ApplyRespatialize( sp_snapFront );
}


// the engine's paths of a slot (SP_PathSearch)
static void SP_ApplyPaths( const spPathsCmd_t *c ) {
	pthPath_t paths[PTH_MAX_PATHS];
	int i;
	if ( c->slot < 0 || c->slot >= SP_REFL_SLOTS || c->n < 0 || c->n > PTH_MAX_PATHS )
		return;
	for ( i = 0; i < c->n; i++ ) {
		VectorCopy( c->arrival[i], paths[i].arrival );
		Com_Memcpy( paths[i].gain, c->gain[i], sizeof( paths[i].gain ) );
	}
	PTHV_SetPaths( &sp_refl[c->slot].paths, paths, c->n );
}


// the reflection slots, for the game side's path search
static void SP_PublishSlots( void ) {
	spSlotView_t *v = SP_TripleBack( &sp_slotLink );
	int i;
	v->mixtime = sp_mixtime;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		const spReflSlot_t *slot = &sp_refl[i];
		v->slots[i].used = slot->used;
		v->slots[i].opens = slot->opens;
		v->slots[i].playing = PTHV_Playing( &slot->paths );
		VectorCopy( slot->origin, v->slots[i].origin );
		v->slots[i].lastPathFed = slot->lastPathFed;
		v->slots[i].havePathFed = slot->havePathFed;
	}
	SP_TriplePublish( &sp_slotLink );
}


// voices only: the game side clears its own tables (SP_GameStopAll)
static void SP_StopAllVoices( void ) {
	int i;
	for ( i = 0; i < MAX_CHANNELS; i++ ) {
		SP_ChannelFree( &sp_channels[i] );
		sp_chanTail[i].tail = qfalse;
		SP_ClearVoice( sp_chanHRTF[i] );
	}
	for ( i = 0; i < MAX_GENTITIES; i++ ) {
		sp_entities[i].active = qfalse;
		sp_entities[i].fadeIn = qfalse;
		SP_LoopStopped( i );
	}
}


/*
================
SP_Drain

Takes every command the game side has pushed, then its latest snapshot.
Render side: before each block, and in push mode right after each push.
================
*/
void SP_Drain( void ) {
	const int head = Snd_AtomicGet( &sp_cmdHead );
	int tail = Snd_AtomicGet( &sp_cmdTail );

	while ( tail != head ) {
		const spCmd_t *c = &sp_cmds[tail & ( SP_CMD_QUEUE - 1 )];
		switch ( c->type ) {
		case SPC_START:
			SP_ApplyStart( &c->u.start );
			break;
		case SPC_RESPATIALIZE:
			SP_TakeSnapshot( qtrue );
			break;
		case SPC_STOP_ALL:
			SP_StopAllVoices();
			// the loops stopped: the next respatialize starts them from the latest pose again
			if ( sp_snapFront )
				sp_respatApplied = sp_snapFront->respatSeq - 1;
			break;
		case SPC_SETTINGS: {
			const float decay = sp_rs.tailDecay, highDecay = sp_rs.tailHighDecay, level = sp_rs.tailLevel;
			const qboolean fill = sp_rs.fill;
			sp_rs = c->u.settings;
			NF_SetMaxBoost( sp_rs.nearFieldMaxBoost );
			if ( sp_rs.tailDecay != decay || sp_rs.tailHighDecay != highDecay || sp_rs.tailLevel != level || sp_rs.fill != fill )
				SP_TailsRetune();		// the fill moves the tail's start, and its level with it (#212)
			break;
		}
		case SPC_CAPTURE_START:
			// how much of the current block was played before depends on
			// timing (more so with the mixer thread): start on a boundary
			sp_stageStart = sp_stageEnd = 0;
			sp_loopEpoch = sp_mixtime;
			SP_LimiterReset();
			break;
		case SPC_PATHS:
			SP_ApplyPaths( &c->u.paths );
			break;
		case SPC_ROOM:
			SP_ApplyRoom( &c->u.room );
			break;
		case SPC_CLICK:
			sp_clickLeft = SP_ClickFrames();
			break;
		}
		tail = ( tail + 1 ) & ( 2 * SP_CMD_QUEUE - 1 );
	}
	Snd_AtomicSet( &sp_cmdTail, tail );
	SP_TakeSnapshot( qfalse );
	SP_PublishSlots();
}


/*
The clocks wrapped (SP_GetSoundtime, after about 6 hours of live play at
48 kHz): everything stops, mixing restarts at t. The reflection slots'
times move with the clock (#318): a slot frees once sp_mixtime - lastFed
passes its hold, which, from a time near the old clock's end, it wouldn't
for another 6 hours, and the path search takes lastPathFed against the
clock in the same way. A time keeps its age, up to SP_RESTART_AGE, which
is longer than any hold: so a slot unused through many restarts stays
within reach of the clock without overflowing it.
*/
#define SP_RESTART_AGE	60		// seconds

static int SP_RestartTime( int time, int t ) {
	const int age = sp_mixtime - time;
	return t - MIN( MAX( age, 0 ), SP_RESTART_AGE * dma.speed );
}

void SP_RenderRestart( int t ) {
	int i;
	SP_StopAllVoices();
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		sp_refl[i].lastFed = SP_RestartTime( sp_refl[i].lastFed, t );
		sp_refl[i].lastPathFed = SP_RestartTime( sp_refl[i].lastPathFed, t );
	}
	sp_snapTime = SP_RestartTime( sp_snapTime, t );
	sp_clickLeft = 0;
	sp_mixtime = t;
	sp_stageStart = sp_stageEnd = 0;
	Snd_AtomicSet( &sp_pubMixtime, sp_mixtime );
	Snd_AtomicSet( &sp_resets, Snd_AtomicGet( &sp_resets ) + 1 );
}


// the render side's and the drive's statistics, for s_info
void SP_PublishStats( void ) {
	const int asked = Snd_AtomicGet( &sp_statsResets );
	if ( asked != sp_statsResetsSeen ) {
		// s_info printed the values "since the last s_info"
		sp_statsResetsSeen = asked;
		sp_stats.limMin = 1.0f;
		sp_stats.fillMax = 0;
		sp_stats.pullUsMax = 0;
		Com_Memset( sp_stats.stageUs, 0, sizeof( sp_stats.stageUs ) );
		Com_Memset( sp_stats.stageMax, 0, sizeof( sp_stats.stageMax ) );
		sp_stats.blockUs = 0;
		sp_stats.blockMax = sp_stats.stageBlocks = 0;
	}
	*(spStats_t *)SP_TripleBack( &sp_statsLink ) = sp_stats;
	SP_TriplePublish( &sp_statsLink );
}


/*
================
s_latencyClick's click (#7)

A 3 kHz burst of 2 ms that starts at its peak, so its first sample is a
step a microphone and the harness can place to the sample, at -6 dBFS and
both ears alike. Added to the output after the limiter: no voice,
reflection or bus is involved, and it starts at the first sample of the
block it is drained in.
================
*/
#define SP_CLICK_HZ			3000.0
#define SP_CLICK_LEVEL		0.5f

int SP_ClickFrames( void ) {
	return MAX( dma.speed / 500, 1 );		// 2 ms
}

static void SP_MixClick( float *out ) {
	const int len = SP_ClickFrames();
	int i;
	for ( i = 0; i < sp_block && sp_clickLeft > 0; i++, sp_clickLeft-- ) {
		const int k = len - sp_clickLeft;
		const float v = SP_CLICK_LEVEL * (float)cos( 2.0 * M_PI * SP_CLICK_HZ * k / dma.speed ) * ( 1.0f - (float)k / len );
		out[i * 2] += v;
		out[i * 2 + 1] += v;
	}
}


/*
================
SP_MixBlock

Mixes exactly sp_block frames starting at sp_mixtime into out.
================
*/
static void SP_MixBlock( float *out ) {
	// classic mixer: sample * vol(0..255) * (s_volume * 255) / 65536
	float master;
	spChannel_t *ch;
	spEntity_t *ent;
	int i, t, rawStart, rawEnd;
	const int64_t t0 = sp_rs.profile ? Sys_Microseconds() : 0;
	int64_t lap = t0;

	SP_Drain();
	if ( lap ) lap = SP_Lap( &sp_stageNow[SPS_DRAIN], lap );
	master = sp_rs.volume * 255.0f / 256.0f;
	sp_imageSend = qtrue;		// a test may have turned it off

	// pull rendering: the game has published nothing for a while (a hitch,
	// a level loading); hold the last pose and fade the loops out, as they
	// would otherwise play on unchanged. The next snapshot brings them back.
	if ( sp_pullActive && sp_mixtime - sp_snapTime > SP_STALE_MS * dma.speed / 1000 ) {
		for ( i = 0; i < MAX_GENTITIES; i++ ) {
			if ( sp_entities[i].playing )
				sp_entities[i].fadeIn = qtrue;
			sp_entities[i].active = qfalse;
		}
	}
	Com_Memset( out, 0, sp_block * 2 * sizeof( float ) );

	// streamed audio is not scaled by s_volume (matches the classic mixer);
	// positions further ahead than the ring holds are not written yet
	// (sp_rawEnd first: the game side publishes a new sp_rawStart before it)
	rawEnd = Snd_AtomicGet( &sp_rawEnd );
	rawStart = Snd_AtomicGet( &sp_rawStart );
	for ( t = sp_mixtime, i = 0; i < sp_block; i++, t++ ) {
		if ( t - rawEnd >= 0 || rawEnd - t > SP_RAW_FRAMES )
			break;
		if ( rawStart - t > 0 && rawStart - t <= SP_RAW_FRAMES )
			continue;
		out[i * 2] = sp_raw[t & ( SP_RAW_FRAMES - 1 )][0];
		out[i * 2 + 1] = sp_raw[t & ( SP_RAW_FRAMES - 1 )][1];
	}

	if ( master > 0.0f ) {
		float tmp[SP_MAX_BLOCK * 2];
		Com_Memset( tmp, 0, sizeof( tmp ) );

		// one-shot sounds
		for ( i = 0, ch = sp_channels; i < MAX_CHANNELS; i++, ch++ ) {
			double phase;
			if ( !ch->sfx ) {
				if ( lap ) lap = Sys_Microseconds();
				SP_MixTail( &sp_chanTail[i], tmp );
				if ( lap ) lap = SP_Lap( &sp_stageNow[SPS_TAIL], lap );
				continue;
			}
			phase = ch->pos;
			SP_MixVoice( ch->sfx, &phase, 1.0, qfalse, &ch->spatial, sp_spread, tmp );
			ch->pos = phase;
			if ( ch->pos >= ch->sfx->frames )
				SP_ChannelFree( ch );
		}

		// looping sounds
		for ( i = 0, ent = sp_entities; i < MAX_GENTITIES; i++, ent++ ) {
			const double rate = ent->doppler ? ent->dopplerScale : 1.0;
			if ( !ent->playing )
				continue;
			if ( !ent->active ) {
				ent->spatial.target[0] = ent->spatial.target[1] = 0.0f;
				ent->spatial.monoTarget = 0.0f;
				ent->spatial.reflTarget = 0.0f;
				ent->spatial.pathTarget = 0.0f;
				ent->spatial.imageTarget = 0.0f;
			}
			SP_MixVoice( ent->playing, &ent->phase, rate, qtrue, &ent->spatial, sp_spread, tmp );
			if ( !ent->active && ent->spatial.current[0] == 0.0f && ent->spatial.current[1] == 0.0f
				&& ent->spatial.monoCurrent == 0.0f && ent->spatial.reflCurrent == 0.0f && ent->spatial.pathCurrent == 0.0f ) {
				SP_LoopStopped( i );		// faded out
			}
		}

		if ( lap ) lap = Sys_Microseconds();
		SP_MixPaths( tmp );
		if ( lap ) lap = SP_Lap( &sp_stageNow[SPS_PATHS], lap );
		SP_MixImages( sp_renderer == &sr_hoa5 ? sp_bus : NULL );
		if ( lap ) lap = SP_Lap( &sp_stageNow[SPS_IMAGES], lap );
		SP_MixFillBus();		// the order-3 early fill onto the bus before it is decoded (#344)
		SP_MixBus( sp_bus, tmp );
		SP_MixSpread( sp_spread, tmp );
		if ( lap ) lap = SP_Lap( &sp_stageNow[SPS_BUS], lap );
		SP_MixReflections( tmp );

		for ( i = 0; i < sp_block * 2; i++ )
			out[i] += tmp[i] * master;
	}

	if ( sp_rs.testsound ) {
		for ( i = 0; i < sp_block; i++ )
			out[i * 2] = out[i * 2 + 1] = sin( ( sp_mixtime + i ) * 0.1 ) * ( 20000.0f / 32768.0f );
	}

	if ( sp_rs.limiter )
		SP_Limit( out, sp_block );

	// s_latencyClick (#7): after the limiter, so nothing ducks or delays it
	if ( sp_clickLeft > 0 )
		SP_MixClick( out );

	if ( t0 ) {
		// this block's stages into the totals; what they leave is the rest
		const int64_t now = Sys_Microseconds();
		int64_t staged = 0;
		int s;
		for ( s = 0; s < SPS_OTHER; s++ )
			staged += sp_stageNow[s];
		sp_stageNow[SPS_OTHER] = MAX( now - t0 - staged, 0 );
		for ( s = 0; s < SPS_COUNT; s++ ) {
			sp_stats.stageUs[s] += sp_stageNow[s];
			sp_stats.stageMax[s] = MAX( sp_stats.stageMax[s], (int)sp_stageNow[s] );
			sp_stageNow[s] = 0;
		}
		sp_stats.blockUs += now - t0;
		sp_stats.blockMax = MAX( sp_stats.blockMax, (int)( now - t0 ) );
		sp_stats.stageBlocks++;
	}
	sp_mixtime += sp_block;
	Snd_AtomicSet( &sp_pubMixtime, sp_mixtime );
	SP_PublishSlots();
}


/*
================
SP_Render

Produces exactly 'frames' frames of output, mixing whole blocks as needed.
================
*/
void SP_Render( float *out, int frames ) {
	while ( frames > 0 ) {
		int n;
		if ( sp_stageStart >= sp_stageEnd ) {
			SP_MixBlock( sp_stage );
			sp_stageStart = 0;
			sp_stageEnd = sp_block;
		}
		n = sp_stageEnd - sp_stageStart;
		if ( n > frames )
			n = frames;
		Com_Memcpy( out, sp_stage + sp_stageStart * 2, n * 2 * sizeof( float ) );
		sp_stageStart += n;
		out += n * 2;
		frames -= n;
	}
}
