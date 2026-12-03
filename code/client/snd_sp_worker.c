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
 * snd_sp_worker.c -- one worker thread for the game side's slow sound jobs
 * (see snd_sp_worker.h). The idle worker sleeps on a wake signal
 * (snd_thread.h, #181) that each posted job and each first ask for a kept
 * job sets, so a job starts at once and an idle worker costs nothing. A
 * post isn't lost (a semaphore counts, an event stays set), so the wait's
 * timeout is only for seeing the quit flag, and stopping posts too.
 */

#include "snd_sp_worker.h"
#include "../qcommon/qcommon.h"

#define SP_WORKER_WAIT_MS	100		// the idle worker's longest sleep between looks at the quit flag

static struct {
	sndThread_t	thread;
	sndMutex_t	lock;
	sndSignal_t	wake;
	sndAtomic_t	quit;
	qboolean	running;
	spJob_t		*head, *tail;
	spJob_t		*kept;			// the kept jobs, in the order kept
	qboolean	keptLast;		// the worker's: the job it ran last was a kept one
	sndAtomic_t	asked;			// the jobs asked for and not yet taken (SP_WorkerSetAsk): SP_WorkerAsked's, with no lock

	// under the lock, for s_spatialProfile: since the last SP_WorkerDescribe
	int			runs;
	int			keptRuns;		// of them, kept jobs'
	int64_t		busyUs;
	int			maxUs;
	int64_t		since;
} sp_worker;


void SP_WorkerRun( spJob_t *job ) {
	job->run( job );
	Snd_AtomicSet( &job->done, 1 );
}


// a job's ask is set and taken only through these two, which keep
// sp_worker.asked as the count of asks set and not yet taken, so that
// SP_WorkerAsked needs no lock. Each is qtrue when it changed the ask.
// Lock-free and allocation-free, so the render side may set one
static qboolean SP_WorkerSetAsk( spJob_t *job ) {
	if ( Snd_AtomicExchange( &job->asked, 1 ) )
		return qfalse;
	Snd_AtomicAdd( &sp_worker.asked, 1 );
	return qtrue;
}

static qboolean SP_WorkerTakeAsk( spJob_t *job ) {
	if ( !Snd_AtomicExchange( &job->asked, 0 ) )
		return qfalse;
	Snd_AtomicAdd( &sp_worker.asked, -1 );
	return qtrue;
}


// the next job, under the lock: a kept job that was asked for, before the
// queue's first, but not twice running while the queue waits, so that
// neither starves the other when the kept job is asked for faster than it
// runs. Taking a kept job clears its ask, so an ask from then on runs it again.
// The kept jobs are looked at first-come-first-served, from the first kept,
// so one that is always asked for would starve those kept after it. With
// one kept job (the early fill's, #253) that can't happen; a second would
// need its turn
static spJob_t *SP_WorkerNext( qboolean *kept ) {
	spJob_t *job;
	*kept = qtrue;
	if ( !sp_worker.keptLast || !sp_worker.head ) {
		for ( job = sp_worker.kept; job; job = job->next ) {
			if ( SP_WorkerTakeAsk( job ) ) {
				Snd_AtomicSet( &job->done, 0 );		// running: SP_WorkerRelease waits for it
				sp_worker.keptLast = qtrue;
				return job;
			}
		}
	}
	*kept = qfalse;
	sp_worker.keptLast = qfalse;
	job = sp_worker.head;
	if ( job ) {
		sp_worker.head = job->next;
		if ( !sp_worker.head )
			sp_worker.tail = NULL;
	}
	return job;
}


static void SP_WorkerMain( void ) {
	while ( !Snd_AtomicGet( &sp_worker.quit ) ) {
		spJob_t *job;
		qboolean kept;
		int64_t t0;
		int us;
		Snd_Lock( &sp_worker.lock );
		job = SP_WorkerNext( &kept );
		Snd_Unlock( &sp_worker.lock );
		if ( !job ) {
			Snd_SignalWait( &sp_worker.wake, SP_WORKER_WAIT_MS );
			continue;
		}
		t0 = Sys_Microseconds();
		SP_WorkerRun( job );		// the job may be posted again from here on: not read after
		us = (int)( Sys_Microseconds() - t0 );
		Snd_Lock( &sp_worker.lock );
		sp_worker.runs++;
		sp_worker.keptRuns += kept;
		sp_worker.busyUs += us;
		sp_worker.maxUs = MAX( sp_worker.maxUs, us );
		Snd_Unlock( &sp_worker.lock );
	}
}


// qfalse when no thread could start: every caller then runs its job itself
qboolean SP_WorkerStart( void ) {
	if ( sp_worker.running )
		return qtrue;
	if ( !Snd_SignalInit( &sp_worker.wake ) )
		return qfalse;
	Snd_MutexInit( &sp_worker.lock );
	sp_worker.head = sp_worker.tail = NULL;
	sp_worker.kept = NULL;
	sp_worker.keptLast = qfalse;
	sp_worker.runs = sp_worker.keptRuns = sp_worker.maxUs = 0;
	sp_worker.busyUs = 0;
	sp_worker.since = Sys_Microseconds();
	Snd_AtomicSet( &sp_worker.quit, 0 );
	sp_worker.running = Snd_ThreadStart( &sp_worker.thread, SP_WorkerMain );
	if ( !sp_worker.running ) {
		Snd_MutexDestroy( &sp_worker.lock );
		Snd_SignalDestroy( &sp_worker.wake );
	}
	return sp_worker.running;
}


void SP_WorkerStop( void ) {
	if ( !sp_worker.running )
		return;
	Snd_AtomicSet( &sp_worker.quit, 1 );
	Snd_SignalPost( &sp_worker.wake );		// it needn't wait out its timeout
	Snd_ThreadJoin( &sp_worker.thread );
	Snd_MutexDestroy( &sp_worker.lock );
	Snd_SignalDestroy( &sp_worker.wake );
	sp_worker.head = sp_worker.tail = NULL;
	sp_worker.kept = NULL;
	sp_worker.running = qfalse;
}


qboolean SP_WorkerRunning( void ) {
	return sp_worker.running;
}


void SP_WorkerPost( spJob_t *job ) {
	Snd_AtomicSet( &job->done, 0 );
	job->next = NULL;
	if ( !sp_worker.running ) {
		SP_WorkerRun( job );
		return;
	}
	Snd_Lock( &sp_worker.lock );
	if ( sp_worker.tail )
		sp_worker.tail->next = job;
	else
		sp_worker.head = job;
	sp_worker.tail = job;
	Snd_Unlock( &sp_worker.lock );
	Snd_SignalPost( &sp_worker.wake );
}


qboolean SP_WorkerDone( spJob_t *job ) {
	return Snd_AtomicGet( &job->done ) != 0;
}


// =======================================================================
// Kept jobs (#253)
// =======================================================================

void SP_WorkerKeep( spJob_t *job ) {
	spJob_t **p;
	Snd_AtomicSet( &job->done, 1 );
	SP_WorkerTakeAsk( job );
	job->next = NULL;
	job->kept = sp_worker.running;
	if ( !job->kept )
		return;		// the game side runs it (SP_WorkerRunAsked)
	Snd_Lock( &sp_worker.lock );
	for ( p = &sp_worker.kept; *p; p = &( *p )->next )
		;
	*p = job;
	Snd_Unlock( &sp_worker.lock );
}


void SP_WorkerRelease( spJob_t *job ) {
	spJob_t **p;
	SP_WorkerTakeAsk( job );		// an ask not yet taken won't run: out of the count (SP_WorkerAsked)
	if ( !job->kept )
		return;
	job->kept = qfalse;
	if ( !sp_worker.running )
		return;		// stopped: no run in progress, and its list let go
	Snd_Lock( &sp_worker.lock );
	for ( p = &sp_worker.kept; *p; p = &( *p )->next ) {
		if ( *p == job ) {
			*p = job->next;
			break;
		}
	}
	Snd_Unlock( &sp_worker.lock );
	// the worker no longer takes it; a run it took before goes to its end
	while ( !SP_WorkerDone( job ) )
		Snd_SleepMs( 1 );
}


// only the ask that sets the flag posts. While it is set the worker hasn't
// taken it, so the wake posted with it is still to come, or the worker's
// next look finds it (it looks at every kept job each time round); another
// post would only cost the worker an idle loop
void SP_WorkerAsk( spJob_t *job ) {
	if ( SP_WorkerSetAsk( job ) && sp_worker.running )		// running: set and cleared only while the render side is stopped
		Snd_SignalPost( &sp_worker.wake );		// callback-safe: no lock, no allocation
}


void SP_WorkerRunAsked( spJob_t *job ) {
	if ( !job->kept && SP_WorkerTakeAsk( job ) )
		SP_WorkerRun( job );
}


// lock-free, so that a long job can check it often: the asks not yet taken,
// which while the worker runs are its kept jobs'
qboolean SP_WorkerAsked( void ) {
	return sp_worker.running && Snd_AtomicGet( &sp_worker.asked ) > 0;
}


// for s_spatialProfile: the worker's load since the last call
void SP_WorkerDescribe( void ) {
	int runs, keptRuns, maxUs;
	int64_t busyUs, now;
	double span;
	if ( !sp_worker.running )
		return;
	now = Sys_Microseconds();
	Snd_Lock( &sp_worker.lock );
	runs = sp_worker.runs;
	keptRuns = sp_worker.keptRuns;
	busyUs = sp_worker.busyUs;
	maxUs = sp_worker.maxUs;
	span = (double)( now - sp_worker.since );
	sp_worker.runs = sp_worker.keptRuns = sp_worker.maxUs = 0;
	sp_worker.busyUs = 0;
	sp_worker.since = now;
	Snd_Unlock( &sp_worker.lock );
	Com_Printf( "profile, sound worker: %i jobs (%i of them kept jobs' runs) in %.1f s, busy %.1f ms (%.2f%% of the time), longest %.2f ms\n",
		runs, keptRuns, span / 1e6, busyUs / 1000.0, span > 0.0 ? 100.0 * busyUs / span : 0.0, maxUs / 1000.0 );
}
