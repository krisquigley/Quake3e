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
 * snd_sp_drive.c -- the spatial backend's drive: render output to the device, the mixer thread
 * (see snd_sp_local.h for how the files divide)
 */

#include "snd_sp_mixer.h"
#include "snd_sp_lane.h"
#include "snd_noise.h"
#include "snd_sinc.h"

// ---- the drive ----

// sample-frame clocks
int			sp_soundtime;		// device playback position
int			sp_cursor;			// next frame to be written to the device ring
int			sp_clearedTo;		// ring frames before this were zeroed after playback
int			sp_dmaBuffers;
int			sp_oldSamplePos;
qboolean		sp_clockValid;
int			sp_clearRingDone;
spLeadStats_t	sp_lead;		// the window in progress
sndThread_t	sp_thread;
qboolean	sp_pullActive;		// the device callback renders (pull rendering, #6); render side
static int64_t	sp_pullLastStart;	// when the last callback started (Sys_Microseconds)


// =======================================================================
// Device output (the drive)
//
// The only code that reads the device clock. It runs on the mixer thread,
// or on the main thread from S_Update (push mode) and for video capture.
// =======================================================================

/*
================
SP_Convert

Converts interleaved stereo float to the device sample format.
Writes dma.channels samples per frame.
================
*/
static void SP_Convert( const float *in, int frames, byte *out, qboolean mute ) {
	int i, c;
	for ( i = 0; i < frames; i++ ) {
		float v[2];
		v[0] = mute ? 0.0f : in[i * 2];
		v[1] = mute ? 0.0f : in[i * 2 + 1];
		if ( dma.channels == 1 )
			v[0] = 0.5f * ( v[0] + v[1] );
		for ( c = 0; c < (int)dma.channels; c++ ) {
			float s = ( c < 2 ) ? v[c] : 0.0f;
			if ( s > 1.0f ) s = 1.0f;
			else if ( s < -1.0f ) s = -1.0f;
			if ( dma.isfloat && dma.samplebits == 32 ) {
				( (float *)out )[i * dma.channels + c] = s;
			} else if ( dma.samplebits == 16 ) {
				( (short *)out )[i * dma.channels + c] = (short)lrintf( s * 32767.0f );
			} else {
				out[i * dma.channels + c] = (byte)( lrintf( s * 127.0f ) + 128 );
			}
		}
	}
}


static void SP_RingWrite( int start, const byte *src, int frames ) {
	const int bpf = dma.channels * dma.samplebits / 8;
	while ( frames > 0 ) {
		const int pos = start % dma.fullsamples;
		int n = dma.fullsamples - pos;
		if ( n > frames )
			n = frames;
		if ( src )
			Com_Memcpy( dma.buffer + pos * bpf, src, n * bpf );
		else
			Com_Memset( dma.buffer + pos * bpf, ( dma.samplebits == 8 ) ? 0x80 : 0, n * bpf );
		if ( src )
			src += n * bpf;
		start += n;
		frames -= n;
	}
}


static void SP_ClearRing( void ) {
	if ( dma.buffer )
		Com_Memset( dma.buffer, ( dma.samplebits == 8 ) ? 0x80 : 0, dma.samples * dma.samplebits / 8 );
}


// clears the device ring if S_ClearSoundBuffer asked since the last time
void SP_DriveClearRing( void ) {
	const int asks = Snd_AtomicGet( &sp_clearRingAsks );
	if ( asks == sp_clearRingDone )
		return;
	sp_clearRingDone = asks;
	SNDDMA_BeginPainting();
	SP_ClearRing();
	SNDDMA_Submit();
}


static void SP_GetSoundtime( void ) {
	const int samplepos = SNDDMA_GetDMAPos();

	if ( samplepos < sp_oldSamplePos ) {
		sp_dmaBuffers++;
		if ( sp_soundtime > 0x40000000 ) {
			// avoid 32 bit overflow of the frame clocks
			sp_dmaBuffers = 0;
			sp_oldSamplePos = samplepos;
			sp_soundtime = sp_cursor = sp_clearedTo = samplepos / dma.channels;
			SP_RenderRestart( sp_soundtime );
			Snd_AtomicSet( &sp_pubSoundtime, sp_soundtime );
			return;
		}
	}
	sp_oldSamplePos = samplepos;
	sp_soundtime = sp_dmaBuffers * dma.fullsamples + samplepos / dma.channels;

	if ( !sp_clockValid ) {
		sp_cursor = sp_clearedTo = sp_soundtime;
		sp_clockValid = qtrue;
	}
	Snd_AtomicSet( &sp_pubSoundtime, sp_soundtime );
}


void SP_WriteVideoFrame( void ) {
	// fixed amount of audio per video frame, so captures are deterministic
	const float duration = MAX( (float)dma.speed / cl_aviFrameRate->value, 1.0f );
	const float frameDuration = duration + clc.aviSoundFrameRemainder;
	const int n = (int)frameDuration;
	const int bpf = dma.channels * dma.samplebits / 8;
	static float fbuf[4096 * 2];
	static byte pbuf[4096 * 2 * 4];
	int done;

	clc.aviSoundFrameRemainder = frameDuration - n;
	SPH_ReflectionsSimulate();

	for ( done = 0; done < n; ) {
		int k = n - done;
		if ( k > 4096 )
			k = 4096;
		SP_Render( fbuf, k );
		SP_Convert( fbuf, k, pbuf, qfalse );
		CL_WriteAVIAudioFrame( pbuf, k * bpf );
		done += k;
	}

	sp_cursor += n;
	sp_soundtime = sp_cursor;
	clc.aviFrameEndTime = sp_cursor;
	Snd_AtomicSet( &sp_pubSoundtime, sp_soundtime );

	// the device clock kept running independently: re-sync when recording stops
	sp_clockValid = qfalse;

	// keep the device quiet while recording
	SP_ClearRing();
	SP_PublishStats();
}


/*
================
SP_Idle

While sound is disabled (between levels), keeps the device playing silence
and the clocks in step, so nothing stale replays and resuming isn't an
underrun. Takes the game side's commands, so the queue doesn't fill. Mixer
thread only: the main thread doesn't update while disabled.
================
*/
static void SP_Idle( void ) {
	SP_Drain();
	SP_DriveClearRing();
	SP_GetSoundtime();
	SNDDMA_BeginPainting();
	if ( sp_soundtime - sp_clearedTo > 0 ) {
		int c = sp_soundtime - sp_clearedTo;
		if ( c > dma.fullsamples )
			c = dma.fullsamples;
		SP_RingWrite( sp_soundtime - c, NULL, c );
		sp_clearedTo = sp_soundtime;
	}
	SNDDMA_Submit();
	if ( sp_cursor - sp_soundtime < 0 )
		sp_cursor = sp_soundtime;
}


/*
================
SP_LeadSample

Adds one pump's lead before and after its fill to the current one-second
window, and closes the window after a second of device time.
================
*/
static void SP_LeadSample( int before, int after ) {
	spLeadStats_t *s = &sp_lead;
	const int step = sp_soundtime - s->prevSoundtime;

	if ( !s->fills ) {
		Com_Memset( s, 0, sizeof( *s ) );
		s->start = sp_soundtime;
		s->minBefore = s->stepMin = 0x7fffffff;
	} else if ( step > 0 && step < dma.fullsamples ) {
		s->stepMin = MIN( s->stepMin, step );
		s->stepMax = MAX( s->stepMax, step );
	}
	s->prevSoundtime = sp_soundtime;
	s->fills++;
	s->minBefore = MIN( s->minBefore, before );
	s->maxAfter = MAX( s->maxAfter, after );
	s->sumBefore += before;
	s->sumAfter += after;

	if ( sp_soundtime - s->start >= dma.speed ) {
		sp_stats.leadLast = *s;
		s->fills = 0;
		s->start = sp_soundtime;		// the next sample starts the next window here
	}
}


/*
================
SP_Pump

Fills the device buffer up to the mix-ahead past the play position. Runs on
the mixer thread when there is one, otherwise from S_Update. Must not print
or touch collision.
================
*/
void SP_Pump( void ) {
	static float fbuf[SP_RAW_FRAMES * 2];
	static byte pbuf[SP_RAW_FRAMES * 2 * 4];
	int end, n, before;

	// the commands, even while the device clock stands still and nothing is mixed
	SP_Drain();
	SP_DriveClearRing();
	SP_GetSoundtime();

	// device consumed what we gave it: skip ahead rather than play stale data
	if ( sp_cursor - sp_soundtime < 0 ) {
		sp_stats.underruns++;
		sp_stats.underrunLate = sp_soundtime - sp_cursor;
		sp_cursor = sp_soundtime;
	}
	before = sp_cursor - sp_soundtime;

	end = sp_soundtime + Snd_AtomicGet( &sp_mixAheadFrames );
	if ( end - sp_soundtime > dma.fullsamples - sp_block )
		end = sp_soundtime + dma.fullsamples - sp_block;
	n = end - sp_cursor;
	if ( n > SP_RAW_FRAMES )
		n = SP_RAW_FRAMES;

	if ( n > 0 ) {
		SP_Render( fbuf, n );
		SP_Convert( fbuf, n, pbuf, Snd_AtomicGet( &sp_muteNow ) != 0 );
	}

	SNDDMA_BeginPainting();
	// zero what has already been played, so an underrun plays silence, not old audio
	if ( sp_soundtime - sp_clearedTo > 0 ) {
		int c = sp_soundtime - sp_clearedTo;
		if ( c > dma.fullsamples )
			c = dma.fullsamples;
		SP_RingWrite( sp_soundtime - c, NULL, c );
		sp_clearedTo = sp_soundtime;
	}
	if ( n > 0 ) {
		SP_RingWrite( sp_cursor, pbuf, n );
		sp_cursor += n;
	}
	SNDDMA_Submit();
	SP_LeadSample( before, sp_cursor - sp_soundtime );
	SP_PublishStats();
}


// =======================================================================
// Pull rendering (the drive, #6)
//
// The device asks for each period from its own callback, and the render
// side mixes it there: no mix-ahead and no staged audio beyond the period.
// The callback holds the driver's lock (SNDDMA_BeginPainting) while it
// runs, so the game side starts and stops it under that lock, as the mixer
// thread is started and stopped: video capture and the test commands render
// on the main thread meanwhile. The callback must not allocate, wait on a
// lock, print or touch files.
// =======================================================================

#define SP_PULL_CHUNK	1024		// frames converted at a time

static void SP_Silence( byte *out, int frames ) {
	Com_Memset( out, ( dma.samplebits == 8 ) ? 0x80 : 0, frames * dma.channels * dma.samplebits / 8 );
}


/*
================
SP_PullRender

dma.render: fills out with frames frames for the device. The device's
callback, while dma.pull is set.
================
*/
void SP_PullRender( byte *out, int frames ) {
	static float fbuf[SP_PULL_CHUNK * 2];
	const int bpf = dma.channels * dma.samplebits / 8;
	const int64_t start = Sys_Microseconds();
	const int testDelay = Snd_AtomicGet( &sp_pullTestDelay );
	int done, us;

	// where this period starts on the device clock
	SP_GetSoundtime();

	if ( CL_VideoRecording() ) {
		// capture renders on the main thread from the next S_Update, which
		// can be long after the recorder starts (a level loading): nothing
		// is mixed meanwhile, so capture starts from the same point. The
		// commands are still taken, so the queue doesn't fill; they apply
		// at the same render time either way, as the clock doesn't move.
		SP_Drain();
		SP_Silence( out, frames );
	} else if ( Snd_AtomicGet( &sp_idleNow ) ) {
		// between levels: the game side's commands, and silence
		SP_Drain();
		SP_Silence( out, frames );
	} else {
		const qboolean mute = Snd_AtomicGet( &sp_muteNow ) != 0;
		for ( done = 0; done < frames; ) {
			int k = frames - done;
			if ( k > SP_PULL_CHUNK )
				k = SP_PULL_CHUNK;
			SP_Render( fbuf, k );
			SP_Convert( fbuf, k, out + done * bpf, mute );
			done += k;
		}
	}
	sp_cursor = sp_clearedTo = sp_soundtime + frames;

	// tests: a callback that runs late (s_spatialTestLateCallback)
	if ( testDelay > 0 ) {
		while ( Sys_Microseconds() - start < testDelay )
			;
	}

	us = (int)( Sys_Microseconds() - start );
	{
		const int64_t periodUs = (int64_t)frames * 1000000 / dma.speed;
		// a callback starting a period or more after it was due: the device
		// ran out (sp_pullLastStart is 0 for the first after SP_PullStart)
		if ( sp_pullLastStart && start - sp_pullLastStart >= 2 * periodUs ) {
			sp_stats.pullGaps++;
			sp_stats.underruns++;
			sp_stats.underrunLate = (int)( ( start - sp_pullLastStart - periodUs ) * dma.speed / 1000000 );
		}
		// longer than its period: an underrun only if the next starts late
		if ( us > periodUs )
			sp_stats.pullLate++;
	}
	sp_pullLastStart = start;
	sp_stats.pullCalls++;
	sp_stats.pullFrames = frames;
	sp_stats.pullUs += us;
	sp_stats.pullUsMax = MAX( sp_stats.pullUsMax, us );
	sp_stats.fillMax = MAX( sp_stats.fillMax, us / 1000 );
	SP_PublishStats();
}


/*
================
SP_PullStart / SP_PullStop

Hand rendering to the device callback and back. Game side, with the
render side idle on this thread: the driver's lock keeps the callback out
while the render side's state changes hands.
================
*/
void SP_PullStart( void ) {
	SNDDMA_BeginPainting();
	// the driver drops the render hint when it restarts the device (dma.stopped)
	dma.render = SP_PullRender;
	sp_pullActive = qtrue;
	sp_pullLastStart = 0;
	sp_snapTime = sp_mixtime;		// the game side has been publishing: not stale
	SPH_SetRealtime( qtrue );
	SP_LaneThread( sp_lane, qtrue );		// the reflections' lane (#14) on its own thread
	dma.pull = 1;
	SNDDMA_Submit();
}


void SP_PullStop( void ) {
	SNDDMA_BeginPainting();
	dma.pull = 0;
	sp_pullActive = qfalse;
	SP_LaneThread( sp_lane, qfalse );
	SPH_SetRealtime( qfalse );
	// the ring wasn't written while the callback rendered: push rendering
	// starts from silence at the device's position
	SP_ClearRing();
	sp_clockValid = qfalse;
	SNDDMA_Submit();
}


// =======================================================================
// Mixer thread (the drive)
//
// Keeps the device buffer filled on its own, so hitches on the main thread
// don't starve it. It shares no lock with the main thread: it hears from
// the game side through the link only. It is stopped while video capture
// renders on the main thread and while a test command renders its own mix.
// =======================================================================

void SP_MixerThread( void ) {
	while ( !Snd_AtomicGet( &sp_threadQuit ) ) {
		const int start = Sys_Milliseconds();
		// capture renders on the main thread, in step with the video frames:
		// stop as soon as the recorder starts, as it can start long before
		// the next S_Update (a level loading), so capture always starts from
		// the same point
		if ( CL_VideoRecording() ) {
			Snd_SleepMs( 2 );
			continue;
		}
		if ( Snd_AtomicGet( &sp_idleNow ) )
			SP_Idle();
		else
			SP_Pump();
		sp_stats.fillMax = MAX( sp_stats.fillMax, Sys_Milliseconds() - start );
		// a mix block is about 5 ms; check twice as often
		Snd_SleepMs( 2 );
	}
}
