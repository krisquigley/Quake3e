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
 * (snd_thread.h, #181) that each posted job sets, so a job starts at once
 * and an idle worker costs nothing. A post isn't lost (a semaphore counts,
 * an event stays set), so the wait's timeout is only for seeing the quit
 * flag, and stopping posts too.
 */

#include "snd_sp_worker.h"

#define SP_WORKER_WAIT_MS	100		// the idle worker's longest sleep between looks at the quit flag

static struct {
	sndThread_t	thread;
	sndMutex_t	lock;
	sndSignal_t	wake;
	sndAtomic_t	quit;
	qboolean	running;
	spJob_t		*head, *tail;
} sp_worker;


void SP_WorkerRun( spJob_t *job ) {
	job->run( job );
	Snd_AtomicSet( &job->done, 1 );
}


static void SP_WorkerMain( void ) {
	while ( !Snd_AtomicGet( &sp_worker.quit ) ) {
		spJob_t *job;
		Snd_Lock( &sp_worker.lock );
		job = sp_worker.head;
		if ( job ) {
			sp_worker.head = job->next;
			if ( !sp_worker.head )
				sp_worker.tail = NULL;
		}
		Snd_Unlock( &sp_worker.lock );
		if ( job )
			SP_WorkerRun( job );
		else
			Snd_SignalWait( &sp_worker.wake, SP_WORKER_WAIT_MS );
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
