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
 * snd_sp_worker.h -- one worker thread for the game side's slow sound jobs
 * (#189): the engine tail's room estimates (snd_sp_room.c), the tracer's
 * fields (#17) when they feed the tail, and the early fill's traces
 * (snd_sp_fill.c, #253). Game side.
 *
 * Jobs run one at a time, in the order posted. A caller that needs a
 * result at once (video capture, the test commands) runs its job on its
 * own thread instead, and so does every caller while no worker runs.
 *
 * A job can also be kept (#253): it stays with the worker, which runs it
 * each time it is asked for. Asking takes no lock and allocates nothing,
 * so the render side may ask. A kept job that has been asked for runs
 * before the queued jobs, though not twice in a row while one waits, so
 * neither starves the other. Kept jobs are served first-come-first-served,
 * in the order kept, so one that is always asked for would starve those kept
 * after it; there is one so far, the early fill's. Asks that come before a
 * kept job starts run it once; an ask that comes while it runs runs it
 * again afterwards. A long job can check SP_WorkerAsked, which takes no lock,
 * between its parts and stop early, leaving the rest for its next run, so
 * that a kept job waits for one part at most.
 * Without a worker, the game side runs a kept job that was asked for at
 * its next SP_WorkerRunAsked. A kept job isn't also posted.
 *
 * SP_WorkerStart and SP_WorkerStop run while the render side is stopped.
 */

#ifndef SND_SP_WORKER_H
#define SND_SP_WORKER_H

#include "snd_thread.h"

typedef struct spJob_s spJob_t;
struct spJob_s {
	void		( *run )( spJob_t *job );	// the work
	sndAtomic_t	done;						// set once run has returned
	spJob_t		*next;						// the worker's queue, or its kept jobs
	sndAtomic_t	asked;						// a kept job: asked for, and not started since
	qboolean	kept;						// game side: on the worker's list of kept jobs
};

qboolean	SP_WorkerStart( void );			// qfalse: no thread, and jobs run where they are posted
void		SP_WorkerStop( void );			// waits for the job running; the queued ones stay not done, so settle yours first, and release your kept ones
qboolean	SP_WorkerRunning( void );
void		SP_WorkerPost( spJob_t *job );	// on the worker, or here without one
void		SP_WorkerRun( spJob_t *job );	// here, now
qboolean	SP_WorkerDone( spJob_t *job );

// kept jobs (#253)
void		SP_WorkerKeep( spJob_t *job );		// game side: run on the worker when asked for, or without one at SP_WorkerRunAsked
void		SP_WorkerRelease( spJob_t *job );	// game side: no more runs, and the one in progress finished
void		SP_WorkerAsk( spJob_t *job );		// any thread, the device callback too: no lock, no allocation
void		SP_WorkerRunAsked( spJob_t *job );	// game side, each frame: without a worker, the job here if it was asked for
qboolean	SP_WorkerAsked( void );				// on the worker: a kept job has been asked for and waits; no lock

void		SP_WorkerDescribe( void );			// s_spatialProfile: the worker's runs and busy time since the last call

#endif
