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
 * snd_sp_lane.c -- the reflection lane (#14)
 *
 * Steam Audio's reflections are a block convolution of every slot's send
 * with its simulated response, which costs most of a reflections block on
 * the device callback (#90, #114). The lane takes them off it: the render
 * side copies each slot's send into a ring, a block of the lane's
 * (s_reflectionBlock) at a time, and a thread of the lane's own convolves,
 * diffuses and decodes each block (SPH_ReflectionsProcess and
 * SP_ReflectionsOutN, with effects and decoders made at the lane's block)
 * into a second ring, which the render side reads back delay frames after
 * the send. Steam Audio's paths (#18), the image sources (#16) and the
 * engine's tail (#17) stay on the render side, with no added delay.
 *
 * The delay is the lane's block plus two device periods less a render
 * block (rounded up to render blocks; the block plus one period when the
 * render block is the period, the default): a lane block completes in some
 * render block of a callback, at worst its first, and its first output is
 * due in a callback at least two periods after that one starts, wherever
 * the lane's blocks fall against the callbacks. So the lane has about two
 * periods, less the callback's own time, for each block. A block it hasn't
 * finished by then plays silence and counts as a lane underrun.
 *
 * With no thread (push rendering, video capture, the test commands) the
 * render side processes each lane block as soon as it is complete, with the
 * same delay, so the output doesn't depend on the driver.
 *
 * Threads: the render side owns the input being filled, the read position
 * and the underrun count; the lane owns the effects, its decode state and
 * its timing. They hand blocks over through each ring entry's sequence
 * number (atomics), and the render side never waits.
 */

#include "snd_sp_lane.h"
#include "snd_thread.h"

#define SP_LANE_RING		8		// lane blocks in each ring at least: the lane may fall this far behind
#define SP_LANE_RING_MAX	64		// and at most: the output ring holds every block from the one read to the one filled
#define SP_LANE_WAIT_MS		10		// the thread's longest sleep between wakes: a missed post costs at most this

typedef struct {
	spLaneState_t	state;
	qboolean		run[SP_REFL_SLOTS];		// in use at some point in the block: processed
	qboolean		fed[SP_REFL_SLOTS];		// has input in the block
	qboolean		reset[SP_REFL_SLOTS];	// at a new place from the block's start
	int				gen[SP_REFL_SLOTS];		// its generation then (SPH_PathsReset)
	float			*in;					// [SP_REFL_SLOTS][block]
	sndAtomic_t		seq;					// the block it holds, once complete; -1 none
} spLaneIn_t;

struct spLane_s {
	int				block, render, delay;
	int				subs;					// render blocks in a lane block
	int				rings;					// entries in each ring

	// render side
	int				fill;					// the lane block being filled
	int				sub;					// render blocks of it done
	int				started;				// fill + 1 once its ring entry is taken
	qboolean		dropped;				// the lane was too far behind to take it: no input kept
	int64_t			t;						// render frames sent
	int				lastSent[SP_REFL_SLOTS];	// lane block + 1 of the slot's last input or reset
	qboolean		pendingReset[SP_REFL_SLOTS];	// a reset in a dropped block, for the next block kept
	int				pendingGen[SP_REFL_SLOTS];
	int				missed;					// the lane block last found not ready, + 1
	sndAtomic_t		underruns;				// lane blocks not ready when their output was due
	sndAtomic_t		drops;					// lane blocks dropped

	// handed over
	spLaneIn_t		ring[SP_LANE_RING_MAX];
	float			*out[SP_LANE_RING_MAX];		// [2][block]: left, then right
	sndAtomic_t		outSeq[SP_LANE_RING_MAX];	// the block each holds; -1 none
	sndAtomic_t		published;				// blocks complete
	sndAtomic_t		done;					// blocks processed
	sndAtomic_t		quiet[SP_REFL_SLOTS];	// lane block + 1 the slot was last found rung out in; 0 none

	// the lane's
	spReflDecode_t	decode;
	sndAtomic_t		blocks;					// processed, for s_info
	sndAtomic_t		usSum;					// microseconds processing them, wrapping
	sndAtomic_t		usMax;					// longest since s_info

	// its thread, woken by each block the render side completes (#181)
	qboolean		threaded;
	sndThread_t		thread;
	sndAtomic_t		quit;
	sndSignal_t		wake;
	sndAtomic_t		raised;					// 1: the thread's priority was raised (Snd_ThreadRaise)
	int				seenBlocks, seenUs;		// s_info's view at its last report
};

spLane_t	*sp_lane;
static spLane_t	*sp_laneThreaded;		// the lane the thread runs (it takes no argument)


spLane_t *SP_LaneCreate( int block, int render, int delay ) {
	spLane_t *lane;
	int i, rings;

	if ( block <= 0 || block > SP_LANE_MAX_BLOCK || render <= 0 || block % render || delay % render || delay < block + render )
		return NULL;
	// the output ring must keep the block being read until the lane is past
	// the one being filled: (delay + render) / block blocks apart, rounded up
	rings = MAX( SP_LANE_RING, ( delay + render + block - 1 ) / block + 2 );
	if ( rings > SP_LANE_RING_MAX )
		return NULL;
	lane = calloc( 1, sizeof( *lane ) );
	if ( !lane )
		return NULL;
	lane->block = block;
	lane->render = render;
	lane->delay = delay;
	lane->subs = block / render;
	lane->rings = rings;
	for ( i = 0; i < rings; i++ ) {
		lane->ring[i].in = calloc( (size_t)SP_REFL_SLOTS * block, sizeof( float ) );
		lane->out[i] = calloc( (size_t)2 * block, sizeof( float ) );
		if ( !lane->ring[i].in || !lane->out[i] ) {
			SP_LaneFree( &lane );
			return NULL;
		}
		Snd_AtomicSet( &lane->ring[i].seq, -1 );
		Snd_AtomicSet( &lane->outSeq[i], -1 );
	}
	SP_NewReflDecodeFrames( &lane->decode, block );
	return lane;
}


void SP_LaneFree( spLane_t **lane ) {
	spLane_t *l = *lane;
	int i;
	if ( !l )
		return;
	SP_LaneThread( l, qfalse );
	for ( i = 0; i < l->rings; i++ ) {
		free( l->ring[i].in );
		free( l->out[i] );
	}
	SP_FreeReflDecode( &l->decode );
	free( l );
	*lane = NULL;
}


int SP_LaneDelay( const spLane_t *lane ) {
	return lane ? lane->delay : 0;
}


/*
================
SP_LaneProcess

The lane's work on block j: the slots' sends through their reflections,
decoded, into the output ring; then the simulation hears where everything
was at the block's end. On the lane's thread, or on the render side with
none.
================
*/
static void SP_LaneProcess( spLane_t *lane, int j ) {
	spLaneIn_t *in = &lane->ring[j % lane->rings];
	float *l = lane->out[j % lane->rings], *r = l + lane->block;
	const int64_t start = Sys_Microseconds();
	int i, us;

	if ( Snd_AtomicGet( &in->seq ) != j ) {
		// dropped: the render side kept no input for it
		Com_Memset( l, 0, 2 * lane->block * sizeof( float ) );
	} else {
		const spLaneState_t *s = &in->state;
		SPH_ReflectionsSetLive( s->bounces, s->intervalMs );
		SPH_ReflectionsSetImageSources( s->imageMode );
		for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
			if ( in->reset[i] )
				SPH_ReflectionsResetEffects( i, in->gen[i] );
		}
		for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
			if ( !in->run[i] )
				continue;
			if ( SPH_ReflectionsProcess( i, in->fed[i] ? in->in + i * lane->block : NULL, NULL ) )
				Snd_AtomicSet( &lane->quiet[i], 0 );
			else
				Snd_AtomicSet( &lane->quiet[i], j + 1 );
		}
		SP_ReflectionsOutN( &lane->decode, (vec3_t *)s->axis, l, r, qfalse, s->hrtf, s->magls );
		SPH_ReflectionsUpdate( s->origin, (vec3_t *)s->axis, (const vec3_t *)s->origins, s->active );
	}
	Snd_AtomicSet( &lane->outSeq[j % lane->rings], j );
	Snd_AtomicSet( &lane->done, j + 1 );

	us = (int)( Sys_Microseconds() - start );
	Snd_AtomicSet( &lane->blocks, Snd_AtomicGet( &lane->blocks ) + 1 );
	Snd_AtomicSet( &lane->usSum, (int)( (unsigned int)Snd_AtomicGet( &lane->usSum ) + (unsigned int)us ) );
	if ( us > Snd_AtomicGet( &lane->usMax ) )
		Snd_AtomicSet( &lane->usMax, us );
}


// every block complete and not yet processed
static void SP_LaneCatchUp( spLane_t *lane ) {
	int j;
	for ( j = Snd_AtomicGet( &lane->done ); j < Snd_AtomicGet( &lane->published ); j++ )
		SP_LaneProcess( lane, j );
}


static void SP_LaneThreadMain( void ) {
	spLane_t *lane = sp_laneThreaded;
	// a block that runs late plays silence: ahead of the game's threads where
	// the platform allows it
	Snd_AtomicSet( &lane->raised, Snd_ThreadRaise() ? 1 : 0 );
	while ( !Snd_AtomicGet( &lane->quit ) ) {
		SP_LaneCatchUp( lane );
		Snd_SignalWait( &lane->wake, SP_LANE_WAIT_MS );
	}
}


/*
================
SP_LaneThread

Starts or stops the lane's thread. Game side, with the render side idle
(SP_PullStart, SP_PullStop): stopping waits for the block under way, and
the render side then processes the rest as they complete.
================
*/
void SP_LaneThread( spLane_t *lane, qboolean run ) {
	if ( !lane || lane->threaded == run )
		return;
	if ( !run ) {
		Snd_AtomicSet( &lane->quit, 1 );
		Snd_SignalPost( &lane->wake );		// it needn't wait out its timeout
		Snd_ThreadJoin( &lane->thread );
		Snd_SignalDestroy( &lane->wake );
		lane->threaded = qfalse;
		sp_laneThreaded = NULL;
		SP_LaneCatchUp( lane );
		return;
	}
	if ( sp_laneThreaded )
		return;		// one lane has the thread
	if ( !Snd_SignalInit( &lane->wake ) ) {
		Com_Printf( S_COLOR_YELLOW "reflections: couldn't make the lane's wake signal, processing each block on the render side\n" );
		return;
	}
	sp_laneThreaded = lane;
	Snd_AtomicSet( &lane->quit, 0 );
	Snd_AtomicSet( &lane->raised, 0 );
	lane->threaded = Snd_ThreadStart( &lane->thread, SP_LaneThreadMain );
	if ( !lane->threaded ) {
		Snd_SignalDestroy( &lane->wake );
		sp_laneThreaded = NULL;
		Com_Printf( S_COLOR_YELLOW "reflections: couldn't start the lane's thread, processing each block on the render side\n" );
	}
}


// the render side's entry for the block being filled; NULL when dropped
static spLaneIn_t *SP_LaneFilling( spLane_t *lane ) {
	spLaneIn_t *in = &lane->ring[lane->fill % lane->rings];
	int i;
	if ( lane->dropped )
		return NULL;
	if ( lane->started != lane->fill + 1 ) {
		// starting it: the entry is free once the lane has processed what it held
		lane->started = lane->fill + 1;
		if ( lane->fill - Snd_AtomicGet( &lane->done ) >= SP_LANE_RING ) {
			lane->dropped = qtrue;
			Snd_AtomicSet( &lane->drops, Snd_AtomicGet( &lane->drops ) + 1 );
			return NULL;
		}
		Snd_AtomicSet( &in->seq, -1 );
		Com_Memset( in->run, 0, sizeof( in->run ) );
		Com_Memset( in->fed, 0, sizeof( in->fed ) );
		// resets from dropped blocks, so the slot's generation still moves on
		for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
			in->reset[i] = lane->pendingReset[i];
			in->gen[i] = lane->pendingGen[i];
			lane->pendingReset[i] = qfalse;
		}
	}
	return in;
}


void SP_LaneSend( spLane_t *lane, int slot, const float *mono ) {
	spLaneIn_t *in = SP_LaneFilling( lane );
	float *dst;
	if ( !in || slot < 0 || slot >= SP_REFL_SLOTS )
		return;
	in->run[slot] = qtrue;
	if ( !mono )
		return;
	dst = in->in + slot * lane->block;
	if ( !in->fed[slot] ) {
		Com_Memset( dst, 0, lane->block * sizeof( float ) );
		in->fed[slot] = qtrue;
	}
	Com_Memcpy( dst + lane->sub * lane->render, mono, lane->render * sizeof( float ) );
	lane->lastSent[slot] = lane->fill + 1;
}


void SP_LaneReset( spLane_t *lane, int slot, int gen ) {
	spLaneIn_t *in = SP_LaneFilling( lane );
	if ( slot < 0 || slot >= SP_REFL_SLOTS )
		return;
	lane->lastSent[slot] = lane->fill + 1;
	if ( !in ) {
		// a block the lane won't see: the next one it does resets the slot
		lane->pendingReset[slot] = qtrue;
		lane->pendingGen[slot] = gen;
		return;
	}
	in->reset[slot] = qtrue;
	in->gen[slot] = gen;
}


qboolean SP_LaneQuiet( spLane_t *lane, int slot ) {
	return Snd_AtomicGet( &lane->quiet[slot] ) > lane->lastSent[slot];
}


void SP_LaneEnd( spLane_t *lane, const spLaneState_t *state ) {
	spLaneIn_t *in = SP_LaneFilling( lane );
	if ( in )
		in->state = *state;
	lane->t += lane->render;
	if ( ++lane->sub < lane->subs )
		return;
	// complete
	if ( in )
		Snd_AtomicSet( &in->seq, lane->fill );
	lane->fill++;
	lane->sub = 0;
	lane->dropped = qfalse;
	Snd_AtomicSet( &lane->published, lane->fill );
	if ( lane->threaded )
		Snd_SignalPost( &lane->wake );		// callback-safe: no lock, no allocation
	else
		SP_LaneCatchUp( lane );
}


/*
================
SP_LaneOut

The render block's reflections, delay frames after their sends, into l
and r; after SP_LaneEnd of the block. Silence before the first, and for a
lane block the lane hasn't finished in time.
================
*/
void SP_LaneOut( spLane_t *lane, float *l, float *r ) {
	const int64_t t = lane->t - lane->render - lane->delay;		// the block's first sample, in send time
	int j, off;
	const float *src;

	if ( t < 0 ) {
		Com_Memset( l, 0, lane->render * sizeof( float ) );
		Com_Memset( r, 0, lane->render * sizeof( float ) );
		return;
	}
	j = (int)( t / lane->block );
	off = (int)( t % lane->block );
	if ( Snd_AtomicGet( &lane->outSeq[j % lane->rings] ) != j || lane->missed == j + 1 ) {
		if ( lane->missed != j + 1 ) {
			lane->missed = j + 1;		// silent for the whole lane block
			Snd_AtomicSet( &lane->underruns, Snd_AtomicGet( &lane->underruns ) + 1 );
		}
		Com_Memset( l, 0, lane->render * sizeof( float ) );
		Com_Memset( r, 0, lane->render * sizeof( float ) );
		return;
	}
	src = lane->out[j % lane->rings];
	Com_Memcpy( l, src + off, lane->render * sizeof( float ) );
	Com_Memcpy( r, src + lane->block + off, lane->render * sizeof( float ) );
}


void SP_LaneStats( spLane_t *lane, spLaneStats_t *out ) {
	const int blocks = Snd_AtomicGet( &lane->blocks );
	const int usSum = Snd_AtomicGet( &lane->usSum );

	out->block = lane->block;
	out->blockUs = lane->block * 1e6 / dma.speed;
	out->threaded = lane->threaded;
	out->raised = lane->threaded && Snd_AtomicGet( &lane->raised );
	out->blocks = blocks - lane->seenBlocks;
	out->meanUs = out->blocks > 0 ? (double)(unsigned int)( usSum - lane->seenUs ) / out->blocks : 0.0;
	out->maxUs = Snd_AtomicGet( &lane->usMax );
	out->underruns = Snd_AtomicGet( &lane->underruns );
	out->drops = Snd_AtomicGet( &lane->drops );
}


void SP_LaneDescribe( spLane_t *lane ) {
	spLaneStats_t st;

	SP_LaneStats( lane, &st );
	Com_Printf( "reflection lane: blocks of %i frames, %.1f ms after their sends (%i frames), %s\n",
		lane->block, lane->delay * 1000.0 / dma.speed, lane->delay,
		lane->threaded ? "on a thread of its own" : "processed on the render side" );
	if ( st.threaded )
		Com_Printf( "reflection lane: its thread at %s priority\n", st.raised ? "a raised" : "the usual" );
	Com_Printf( "reflection lane: since the last s_info, %i blocks, mean %.0f us (%.1f%% of a block), longest %i us (%.1f%%); "
		"%i underruns, %i blocks dropped\n", st.blocks, st.meanUs, 100.0 * st.meanUs / st.blockUs, st.maxUs, 100.0 * st.maxUs / st.blockUs,
		st.underruns, st.drops );
}


void SP_LaneRestart( spLane_t *lane ) {
	lane->seenBlocks = Snd_AtomicGet( &lane->blocks );
	lane->seenUs = Snd_AtomicGet( &lane->usSum );
	Snd_AtomicSet( &lane->usMax, 0 );
}
