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
 * (#189): the engine tail's room estimates (snd_sp_room.c), and the
 * tracer's fields (#17) when they feed the tail. Game side.
 *
 * Jobs run one at a time, in the order posted. A caller that needs a
 * result at once (video capture, the test commands) runs its job on its
 * own thread instead, and so does every caller while no worker runs.
 */

#ifndef SND_SP_WORKER_H
#define SND_SP_WORKER_H

#include "snd_thread.h"

typedef struct spJob_s spJob_t;
struct spJob_s {
	void		( *run )( spJob_t *job );	// the work
	sndAtomic_t	done;						// set once run has returned
	spJob_t		*next;						// the worker's queue
};

qboolean	SP_WorkerStart( void );			// qfalse: no thread, and jobs run where they are posted
void		SP_WorkerStop( void );			// waits for the job running; the queued ones stay not done, so settle yours first
qboolean	SP_WorkerRunning( void );
void		SP_WorkerPost( spJob_t *job );	// on the worker, or here without one
void		SP_WorkerRun( spJob_t *job );	// here, now
qboolean	SP_WorkerDone( spJob_t *job );

#endif
