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
 * snd_sp_room.c -- the rooms of the reflection slots, for the engine's late
 * tail (#17, s_reflectionEngine engine). Game side, the work on the sound
 * worker (snd_sp_worker.c, #189). (see snd_sp_local.h for how the files divide)
 *
 * A room model makes the tail's input from the level's scene: each slot's
 * room as a decay time and a level per band, and the share of it the
 * listener hears (spRoomModel_t; the tail takes them as SPC_ROOM). The model
 * now is the estimate (RM_Estimate, snd_room.c); the tracer's fields (#17
 * steps 2-3) can be another, without the tail changing.
 *
 * A slot's room is estimated where the slot sits when it is new or has
 * moved SP_ROOM_MOVE since; its coupling is the share of the points its
 * rays first hit that the listener has a clear line to: about 1 inside the
 * room, 0 behind its walls, between the two through a doorway, measured again
 * when the listener has moved SP_ROOM_LISTENER_MOVE since. One job at a time
 * on the worker does up to SP_ROOM_ESTIMATES rooms and SP_ROOM_COUPLINGS
 * couplings; the next frame after it is done sends them. During video
 * capture each frame's are done here, at once, so captures stay repeatable.
 *
 * The scene is the level's triangles (SP_LoadMapGeometry), the ones Steam
 * Audio and the image sources get, each with its material's absorption:
 * collision traces can't leave the main thread (cm.checkcount, and the
 * collision map goes with the level). So sky, nodraw and non-solid surfaces
 * are openings, clip brushes aren't there, and movers are left out. A ray
 * that first meets a triangle from behind started behind a surface, as in a
 * solid, and counts as that.
 */

#include "snd_sp_mixer.h"
#include "snd_sp_worker.h"
#include "snd_sp_bvh.h"

#define SP_ROOM_MOVE			64.0f		// a slot moved this far (2 m) is estimated again
#define SP_ROOM_ESTIMATES		2			// rooms estimated in one job, at most (about 0.8 ms each)
#define SP_ROOM_LISTENER_MOVE	32.0f		// the listener moved this far (1 m): a slot's coupling is measured again
#define SP_ROOM_COUPLINGS		8			// couplings measured in one job, at most (RM_RAYS traces each)

struct spRoomScene_s {
	char		map[MAX_QPATH];				// its file, for the messages
	char		key[MAX_QPATH + 16];		// the level it was built for, as SP_LevelKey tells levels apart (#159)
	bvhTree_t	*bvh;
	vec3_t		*normal;					// each triangle's, out of its surface
	float		( *absorption )[SND_BANDS];	// each triangle's material's
	int			numTris;
	int			buildMs;					// building it, at level load
};

// SP_RoomTrace's context: the scene, and what it counts for the thread tracing
typedef struct {
	const spRoomScene_t	*scene;
	int					behind;				// rays that first met a triangle from behind
} spRoomTraceCtx_t;

// the work of one job, its results filled on the worker
typedef struct {
	spJob_t					job;
	const spRoomScene_t		*scene;
	const spRoomModel_t		*model;
	vec3_t					listener;
	int						count;
	struct {
		int			slot;
		qboolean	newRoom;		// a new room; else only how much of it is heard
		vec3_t		at;
		spRoom_t	room;			// out, or (newRoom qfalse) in: the room the coupling is of
		float		coupling;
	} item[SP_REFL_SLOTS];
	int						estimates;
	int						behind;			// its rays that first met a triangle from behind
	int64_t					us;				// the job's time on its thread
} spRoomJob_t;

static spRoomScene_t	*sp_roomScene;				// the job's, or the next job's
static spRoomScene_t	*sp_roomPending;			// set while a job holds sp_roomScene
static qboolean			sp_roomPendingSet;
static spRoomJob_t		sp_roomJob;
static qboolean			sp_roomJobOut;				// posted, its results not yet sent

static vec3_t		sp_roomAt[SP_REFL_SLOTS];		// where each slot's room was last estimated
static qboolean		sp_roomKnown[SP_REFL_SLOTS];
static spRoom_t		sp_roomOf[SP_REFL_SLOTS];		// each slot's room, for its couplings
static vec3_t		sp_roomHeardFrom[SP_REFL_SLOTS];	// where the listener was at the last coupling
static char			sp_roomLevel[MAX_QPATH + 16];	// the level the estimates are of (its key)
static int			sp_roomEstimates;				// since the start, for s_info
static int64_t		sp_roomUs;						// their time
static int			sp_roomBehind;					// rays that first met a triangle from behind (main thread: added from each job)


// =======================================================================
// The scene
// =======================================================================

static void SP_RoomFreeScene( spRoomScene_t **scene ) {
	if ( !*scene )
		return;
	BVH_Free( &( *scene )->bvh );
	free( ( *scene )->normal );
	free( ( *scene )->absorption );
	free( *scene );
	*scene = NULL;
}


static spRoomScene_t *SP_RoomBuildScene( const spGeometry_t *geom, const char *key ) {
	const int64_t t0 = Sys_Microseconds();
	spRoomScene_t *s;
	int t, b;

	if ( !geom || geom->numTris <= 0 )
		return NULL;
	s = calloc( 1, sizeof( *s ) );
	if ( !s )
		return NULL;
	Q_strncpyz( s->map, geom->name, sizeof( s->map ) );
	Q_strncpyz( s->key, key, sizeof( s->key ) );
	s->numTris = geom->numTris;
	s->bvh = BVH_Build( (const vec3_t *)geom->verts, (const int (*)[3])geom->tris, geom->numTris );
	s->normal = malloc( sizeof( vec3_t ) * geom->numTris );
	s->absorption = malloc( sizeof( *s->absorption ) * geom->numTris );
	if ( !s->bvh || !s->normal || !s->absorption ) {
		SP_RoomFreeScene( &s );
		return NULL;
	}
	for ( t = 0; t < geom->numTris; t++ ) {
		const float *v0 = geom->verts[geom->tris[t][0]], *v1 = geom->verts[geom->tris[t][1]], *v2 = geom->verts[geom->tris[t][2]];
		const spAcoustics_t *m = &spg_acoustics[geom->materials[t]];
		vec3_t e1, e2;
		VectorSubtract( v1, v0, e1 );
		VectorSubtract( v2, v0, e2 );
		CrossProduct( e1, e2, s->normal[t] );
		VectorNormalize( s->normal[t] );
		for ( b = 0; b < SND_BANDS; b++ )
			s->absorption[t][b] = m->absorption[b];
	}
	s->buildMs = (int)( ( Sys_Microseconds() - t0 ) / 1000 );
	return s;
}


// the level's scene for the next jobs, built for key (SP_LevelKey's); NULL
// geometry for none. Main thread
void SP_RoomSetLevel( const spGeometry_t *geom, const char *key ) {
	spRoomScene_t *s = SP_RoomBuildScene( geom, key );
	if ( s )
		Com_Printf( "rooms: %s, %i triangles, built in %i ms\n", s->map, s->numTris, s->buildMs );
	if ( sp_roomJobOut ) {
		// the job in flight holds the scene: this one waits for it
		SP_RoomFreeScene( &sp_roomPending );
		sp_roomPending = s;
		sp_roomPendingSet = qtrue;
		return;
	}
	SP_RoomFreeScene( &sp_roomPending );
	sp_roomPendingSet = qfalse;
	SP_RoomFreeScene( &sp_roomScene );
	sp_roomScene = s;
}


// the key of the level the scene is of, or will be once the job in flight is
// done; "" for none
const char *SP_RoomLevel( void ) {
	const spRoomScene_t *s = sp_roomPendingSet ? sp_roomPending : sp_roomScene;
	return s ? s->key : "";
}


static void SP_RoomTakePending( void ) {
	if ( !sp_roomPendingSet || sp_roomJobOut )
		return;
	SP_RoomFreeScene( &sp_roomScene );
	sp_roomScene = sp_roomPending;
	sp_roomPending = NULL;
	sp_roomPendingSet = qfalse;
}


// =======================================================================
// The estimate's model: RM_Estimate on the scene's triangles
// =======================================================================

// rmTrace_t on the scene; ctx is an spRoomTraceCtx_t
static void SP_RoomTrace( void *ctx, const vec3_t start, const vec3_t end, rmHit_t *hit ) {
	spRoomTraceCtx_t *c = ctx;
	const spRoomScene_t *s = c->scene;
	vec3_t dir;
	int tri, b;

	hit->fraction = BVH_TraceTri( s->bvh, start, end, &tri );
	hit->open = tri < 0;
	if ( tri < 0 ) {
		VectorClear( hit->normal );
		for ( b = 0; b < SND_BANDS; b++ )
			hit->absorption[b] = 1.0f;
		return;
	}
	VectorSubtract( end, start, dir );
	if ( DotProduct( s->normal[tri], dir ) > 0.0f ) {
		// met from behind: the ray started behind a surface, as in a solid
		hit->fraction = 0.0f;
		c->behind++;
		return;
	}
	VectorCopy( s->normal[tri], hit->normal );
	for ( b = 0; b < SND_BANDS; b++ )
		hit->absorption[b] = s->absorption[tri][b];
}


static void SP_RoomEstimateModel( const spRoomScene_t *scene, const vec3_t origin, spRoom_t *out ) {
	spRoomTraceCtx_t ctx = { scene, 0 };
	rmRoom_t room;
	int b;
	RM_Estimate( origin, SP_RoomTrace, &ctx, &room );
	out->behind = ctx.behind;
	for ( b = 0; b < SND_BANDS; b++ ) {
		out->params.decay[b] = room.decay[b];
		out->params.level[b] = room.level[b];
	}
	out->walls = room.walls;
	Com_Memcpy( out->wall, room.wall, sizeof( vec3_t ) * room.walls );
}


// the share of the room's points the listener has a clear line to; 1 for a
// room with none (open all round, so it has no tail anyway)
static float SP_RoomHeardModel( const spRoomScene_t *scene, const vec3_t listener, const spRoom_t *room ) {
	int i, seen = 0;
	if ( !room->walls )
		return 1.0f;
	for ( i = 0; i < room->walls; i++ ) {
		if ( !BVH_Blocked( scene->bvh, listener, room->wall[i], 0.0f ) )
			seen++;
	}
	return (float)seen / room->walls;
}

static const spRoomModel_t sp_roomEstimate = { "the room estimate (RM_Estimate) on the level's triangles",
	SP_RoomEstimateModel, SP_RoomHeardModel };
static const spRoomModel_t *sp_roomModel = &sp_roomEstimate;


// =======================================================================
// Jobs
// =======================================================================

static void SP_RoomRunJob( spJob_t *job ) {
	spRoomJob_t *j = (spRoomJob_t *)job;
	const int64_t t0 = Sys_Microseconds();
	int i;
	j->estimates = 0;
	j->behind = 0;
	for ( i = 0; i < j->count; i++ ) {
		if ( j->item[i].newRoom ) {
			j->model->Estimate( j->scene, j->item[i].at, &j->item[i].room );
			j->estimates++;
			j->behind += j->item[i].room.behind;
		}
		j->item[i].coupling = j->model->Heard( j->scene, j->listener, &j->item[i].room );
	}
	j->us = Sys_Microseconds() - t0;
}


// the slots that need a room or a coupling, into the job; qfalse for none
static qboolean SP_RoomCollect( const vec3_t listener, int estimates, int couplings ) {
	static int next;
	const spSlotView_t *view = SP_SlotView();
	spRoomJob_t *j = &sp_roomJob;
	int i, done = 0, heard = 0;

	j->job.run = SP_RoomRunJob;
	j->scene = sp_roomScene;
	j->model = sp_roomModel;
	VectorCopy( listener, j->listener );
	j->count = 0;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		const int s = ( next + i ) % SP_REFL_SLOTS;
		const spSlotState_t *slot = &view->slots[s];
		if ( !slot->used ) {
			sp_roomKnown[s] = qfalse;
			continue;
		}
		if ( done < estimates && ( !sp_roomKnown[s] || DistanceSquared( slot->origin, sp_roomAt[s] ) >= SP_ROOM_MOVE * SP_ROOM_MOVE ) ) {
			// a new room, heard from where the listener is
			j->item[j->count].slot = s;
			j->item[j->count].newRoom = qtrue;
			VectorCopy( slot->origin, j->item[j->count].at );
			j->count++;
			done++;
		} else if ( sp_roomKnown[s] && heard < couplings
			&& DistanceSquared( listener, sp_roomHeardFrom[s] ) >= SP_ROOM_LISTENER_MOVE * SP_ROOM_LISTENER_MOVE ) {
			// the same room, heard from where the listener has moved to
			j->item[j->count].slot = s;
			j->item[j->count].newRoom = qfalse;
			VectorCopy( sp_roomAt[s], j->item[j->count].at );
			j->item[j->count].room = sp_roomOf[s];
			j->count++;
			heard++;
		}
	}
	next = ( next + 1 ) % SP_REFL_SLOTS;
	return j->count > 0;
}


// the job's results to the tail; a slot whose command doesn't fit is done again
static void SP_RoomApply( void ) {
	const spRoomJob_t *j = &sp_roomJob;
	spCmd_t cmd;
	int i;

	sp_roomEstimates += j->estimates;
	sp_roomBehind += j->behind;
	sp_roomUs += j->us;
	if ( !j->scene || Q_stricmp( j->scene->key, sp_roomLevel ) )
		return;		// of a level gone since
	cmd.type = SPC_ROOM;
	for ( i = 0; i < j->count; i++ ) {
		const int s = j->item[i].slot;
		cmd.u.room.slot = s;
		cmd.u.room.room = j->item[i].newRoom;
		VectorCopy( j->item[i].at, cmd.u.room.at );
		cmd.u.room.params = j->item[i].room.params;
		cmd.u.room.coupling = j->item[i].coupling;
		if ( !SP_Push( &cmd ) )
			continue;		// the queue is full: done again by a later job
		if ( j->item[i].newRoom ) {
			VectorCopy( j->item[i].at, sp_roomAt[s] );
			sp_roomOf[s] = j->item[i].room;
			sp_roomKnown[s] = qtrue;
		}
		VectorCopy( j->listener, sp_roomHeardFrom[s] );
	}
}


// waits for the job in flight and sends its results
static void SP_RoomSettle( void ) {
	if ( !sp_roomJobOut )
		return;
	while ( !SP_WorkerDone( &sp_roomJob.job ) )
		Snd_SleepMs( 1 );
	SP_RoomApply();
	sp_roomJobOut = qfalse;
}


void SP_RoomClear( void ) {
	Com_Memset( sp_roomKnown, 0, sizeof( sp_roomKnown ) );
	sp_roomLevel[0] = '\0';
}


/*
================
SP_RoomUpdate

Sends the rooms and couplings of the job done since the last frame, and
posts the next. level: the level loaded, as SP_LevelKey tells levels apart
(#159); "" while none is. Main thread.
================
*/
void SP_RoomUpdate( const char *level, const vec3_t listener ) {
	const qboolean capture = CL_VideoRecording();

	if ( Q_stricmp( level, sp_roomLevel ) ) {
		SP_RoomClear();
		Q_strncpyz( sp_roomLevel, level, sizeof( sp_roomLevel ) );
	}
	if ( sp_roomJobOut ) {
		if ( !capture && !SP_WorkerDone( &sp_roomJob.job ) )
			return;
		SP_RoomSettle();
	}
	SP_RoomTakePending();
	if ( !level[0] || !sp_roomScene || Q_stricmp( sp_roomScene->key, level ) )
		return;		// no scene of this level yet
	if ( capture ) {
		// all of this frame's at once, here, so a capture is the same every time
		if ( SP_RoomCollect( listener, SP_REFL_SLOTS, SP_REFL_SLOTS ) ) {
			SP_WorkerRun( &sp_roomJob.job );
			SP_RoomApply();
		}
		return;
	}
	if ( SP_RoomCollect( listener, SP_ROOM_ESTIMATES, SP_ROOM_COUPLINGS ) ) {
		SP_WorkerPost( &sp_roomJob.job );
		sp_roomJobOut = !SP_WorkerDone( &sp_roomJob.job );
		if ( !sp_roomJobOut )
			SP_RoomApply();		// no worker: it ran here
	}
}


// for s_reflectionTest: the room at origin on the level loaded (map, whose key
// is level), and how much of it listener hears; a level of 0 without a scene.
// Main thread
float SP_RoomEstimateHeard( const char *map, const char *level, const vec3_t origin, const vec3_t listener, rvbParams_t *p ) {
	spRoom_t room;
	SP_RoomSettle();
	SP_RoomTakePending();
	if ( !sp_roomScene || Q_stricmp( sp_roomScene->key, level ) ) {
		spGeometry_t *geom = map[0] ? SP_LoadMapGeometry( map ) : NULL;
		SP_RoomSetLevel( geom, level );
		SP_FreeGeometry( geom );
	}
	Com_Memset( p, 0, sizeof( *p ) );
	if ( !sp_roomScene )
		return 0.0f;
	sp_roomModel->Estimate( sp_roomScene, origin, &room );
	*p = room.params;
	return sp_roomModel->Heard( sp_roomScene, listener, &room );
}


void SP_RoomInit( void ) {
	SP_RoomClear();
	sp_roomJobOut = qfalse;
	SP_WorkerStart();
}


void SP_RoomShutdown( void ) {
	SP_RoomSettle();
	SP_WorkerStop();
	SP_RoomFreeScene( &sp_roomPending );
	sp_roomPendingSet = qfalse;
	SP_RoomFreeScene( &sp_roomScene );
	SP_RoomClear();
}


// for s_info
void SP_RoomInfo( void ) {
	Com_Printf( "rooms: %s, %s; %i estimated, %.2f ms each on average; %i rays met a surface from behind\n",
		sp_roomModel->name, SP_WorkerRunning() ? "on the sound worker" : "on the main thread",
		sp_roomEstimates, sp_roomEstimates ? sp_roomUs / 1000.0 / sp_roomEstimates : 0.0, sp_roomBehind );
	Com_Printf( "rooms: scene %s, %i triangles, built in %i ms\n", sp_roomScene ? sp_roomScene->map : "none",
		sp_roomScene ? sp_roomScene->numTris : 0, sp_roomScene ? sp_roomScene->buildMs : 0 );
}
