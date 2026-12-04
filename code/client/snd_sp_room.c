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
 * listener hears (spRoomModel_t; the tail takes them as SPC_ROOM, with the
 * model's own calibration). s_reflectionTail chooses the model: the
 * estimate (RM_Estimate, snd_room.c), here, or the tracer's fields
 * (snd_sp_roomfield.c, #216).
 *
 * A slot's room is estimated where the slot sits when it is new or has
 * moved SP_ROOM_MOVE since; its coupling is the share of the points its
 * rays first hit that the listener has a clear line to: about 1 inside the
 * room, 0 behind its walls, between the two through a doorway, measured again
 * when the listener has moved SP_ROOM_LISTENER_MOVE since. One job at a time
 * on the worker does up to SP_ROOM_ESTIMATES rooms and SP_ROOM_COUPLINGS
 * couplings; the next frame after it is done sends them. When the early
 * fill asks the worker for a trace (#253), it runs inside the job, between
 * its rooms and couplings and between a traced room's slices of rays
 * (SP_WorkerServe, #293), so the fill waits for one of those at most.
 * During video capture each frame's are done here, at once, so captures
 * stay repeatable.
 *
 * The scene is the level's triangles (SP_LoadMapGeometry), the ones Steam
 * Audio and the image sources get, each with its material's absorption:
 * collision traces can't leave the main thread (cm.checkcount, and the
 * collision map goes with the level). So sky, nodraw and non-solid surfaces
 * are openings, and clip brushes aren't there. A ray that first meets a
 * triangle from behind started behind a surface, as in a solid, and counts
 * as that.
 *
 * The movers (doors, platforms, #273) are a second scene, placed where each
 * job's poses put them, as the early fill has them (#230): a ray meets the
 * nearer of the two. A room is made with the movers where they were when it
 * was made; when they move, each slot's coupling is measured again, so a
 * door that closes between the listener and a room shuts it off.
 */

#include "snd_sp_mixer.h"
#include "snd_sp_worker.h"
#include "snd_sp_bvh.h"
#include "snd_tracer.h"

#define SP_ROOM_MOVE			64.0f		// a slot moved this far (2 m) is estimated again
#define SP_ROOM_POSE_MOVE		2.0f		// a mover moved this far, or turned
#define SP_ROOM_POSE_TURN		0.035f		// this far (about 2 degrees), measures the couplings again
#define SP_ROOM_ESTIMATES		2			// rooms made in one job, at most (about 0.8 ms each estimated, 7 to 9 ms traced)
#define SP_ROOM_LISTENER_MOVE	32.0f		// the listener moved this far (1 m): a slot's coupling is measured again
#define SP_ROOM_COUPLINGS		8			// couplings measured in one job, at most (RM_RAYS traces each)
// the tracer's threads on the worker, for a model that traces, the worker's
// own included. One: TR_DefaultThreads made each room about 3 times faster,
// but the process took 4 to 12 s more CPU over a 65 s demo, its threads
// beside the lane's and the callback's (#216)
#define SP_ROOM_THREADS			1

// the level's triangles: the tracer's scene (its hierarchy, and each
// triangle's normal and material), which the field test also traces
struct spRoomScene_s {
	char		map[MAX_QPATH];				// its file, for the messages
	char		key[MAX_QPATH + 16];		// the level it was built for, as SP_LevelKey tells levels apart (#159)
	trScene_t	*tracer;
	spMoverScene_t	movers;					// placed by the job running (SP_RoomRunJob), or the main thread with none out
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
	spRoomScene_t			*scene;
	const spRoomModel_t		*model;
	spRoomSettings_t		settings;
	spPoseSet_t				poses;			// the movers' (SP_MoverPoses), placed in the scene before the job's rooms
	qboolean				moved;			// out: they were placed anew
	int64_t					placeUs;		// out: placing them
	int						generation;		// sp_roomGeneration's when posted
	vec3_t					listener;
	int						count;			// done, once run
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

static const spRoomModel_t	*sp_roomModel = &sp_roomEstimate;	// s_reflectionTail's
static spRoomSettings_t		sp_roomSettings;
static int					sp_roomGeneration;		// moves on when the model or its settings change: older jobs' rooms are dropped

static vec3_t		sp_roomAt[SP_REFL_SLOTS];		// where each slot's room was last estimated
static qboolean		sp_roomKnown[SP_REFL_SLOTS];
static spRoom_t		sp_roomOf[SP_REFL_SLOTS];		// each slot's room, for its couplings
static vec3_t		sp_roomHeardFrom[SP_REFL_SLOTS];	// where the listener was at the last coupling
static char			sp_roomLevel[MAX_QPATH + 16];	// the level the estimates are of (its key)
static int			sp_roomEstimates;				// since the start, for s_info
static int64_t		sp_roomUs;						// their time
static int			sp_roomBehind;					// rays that first met a triangle from behind (main thread: added from each job)
static spPoseSet_t	sp_roomPoses;					// the movers' when the couplings were last measured again
static int			sp_roomMoved;					// jobs that placed the movers anew
static int64_t		sp_roomPlaceUs;					// their time placing them


// =======================================================================
// The scene
// =======================================================================

static void SP_RoomFreeScene( spRoomScene_t **scene ) {
	if ( !*scene )
		return;
	TR_FreeScene( &( *scene )->tracer );
	SP_MoverSceneFree( &( *scene )->movers );
	free( *scene );
	*scene = NULL;
}


static spRoomScene_t *SP_RoomBuildScene( const spGeometry_t *geom, const char *key ) {
	const int64_t t0 = Sys_Microseconds();
	spRoomScene_t *s;

	if ( !geom || geom->numTris <= 0 )
		return NULL;
	s = calloc( 1, sizeof( *s ) );
	if ( !s )
		return NULL;
	Q_strncpyz( s->map, geom->name, sizeof( s->map ) );
	Q_strncpyz( s->key, key, sizeof( s->key ) );
	s->numTris = geom->numTris;
	s->tracer = SP_TracerScene( geom );
	if ( !s->tracer ) {
		SP_RoomFreeScene( &s );
		return NULL;
	}
	SP_MoverSceneSet( &s->movers, geom );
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
	const trScene_t *s = c->scene->tracer;
	const float *normal;
	const spAcoustics_t *m;
	vec3_t dir;
	int tri, b;

	hit->fraction = BVH_TraceTri( TR_SceneTree( s ), start, end, &tri );
	if ( c->scene->movers.scene ) {
		// the movers', when nearer
		int moverTri;
		const float f = BVH_TraceTri( TR_SceneTree( c->scene->movers.scene ), start, end, &moverTri );
		if ( moverTri >= 0 && ( tri < 0 || f < hit->fraction ) ) {
			s = c->scene->movers.scene;
			tri = moverTri;
			hit->fraction = f;
		}
	}
	hit->open = tri < 0;
	if ( tri < 0 ) {
		VectorClear( hit->normal );
		for ( b = 0; b < SND_BANDS; b++ )
			hit->absorption[b] = 1.0f;
		return;
	}
	normal = TR_SceneNormal( s, tri );
	VectorSubtract( end, start, dir );
	if ( DotProduct( normal, dir ) > 0.0f ) {
		// met from behind: the ray started behind a surface, as in a solid
		hit->fraction = 0.0f;
		c->behind++;
		return;
	}
	VectorCopy( normal, hit->normal );
	m = &spg_acoustics[TR_SceneMaterial( s, tri )];
	for ( b = 0; b < SND_BANDS; b++ )
		hit->absorption[b] = m->absorption[b];
}


static void SP_RoomEstimateModel( const spRoomScene_t *scene, const spRoomSettings_t *settings, const vec3_t origin, spRoom_t *out ) {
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
		if ( !BVH_Blocked( TR_SceneTree( scene->tracer ), listener, room->wall[i], 0.0f )
			&& !( scene->movers.scene && BVH_Blocked( TR_SceneTree( scene->movers.scene ), listener, room->wall[i], 0.0f ) ) )
			seen++;
	}
	return (float)seen / room->walls;
}

/*
The estimate's calibration against Steam Audio's reflections (#17,
quake3e-engine-plan.md). Its decay times are scaled by
s_reflectionDecayScale and its level by the scale's inverse. That is how
Steam Audio's late reverb compares with the room's (about 1 s in q3dm1's
halls against the 3 to 5 s their stone gives, and 7.7 dB above the room's
level at a fifth of its decay), and SP_TAIL_LEVEL is what is left over.
Fitted again for the rooms on the level's triangles (#189), on q3dm1, q3dm6
and q3dm7, as the median of 40 places in the source's room (it was 1.2 on
the collision model, fitted on q3dm1).
*/
#define SP_TAIL_LEVEL		3.08f			// the tail's level over the room's, past the decay's scale

const spRoomModel_t sp_roomEstimate = { "estimate", "the room estimate (RM_Estimate) on the level's triangles",
	qtrue, SP_TAIL_LEVEL, SP_RoomEstimateModel, SP_RoomHeardModel };

// s_reflectionTail's choices
static const spRoomModel_t *const sp_roomModels[] = { &sp_roomEstimate, &sp_roomField };


const trScene_t *SP_RoomSceneTracer( const spRoomScene_t *scene ) {
	return scene->tracer;
}


const trScene_t *SP_RoomSceneMovers( const spRoomScene_t *scene ) {
	return scene->movers.scene;
}


// a room of the model, with the model's calibration, as the tail takes it
static void SP_RoomParams( const spRoomModel_t *model, const spRoom_t *room, spRoomParams_t *p ) {
	p->room = room->params;
	p->decayScaled = model->decayScaled;
	p->levelScale = model->levelScale;
}


// =======================================================================
// Jobs
// =======================================================================

static void SP_RoomRunJob( spJob_t *job ) {
	spRoomJob_t *j = (spRoomJob_t *)job;
	const int64_t t0 = SP_WorkerJobClock();		// the early fill's runs inside it are the fill's (#293)
	int i;
	j->estimates = 0;
	j->behind = 0;
	j->moved = SP_MoverScenePlace( &j->scene->movers, &j->poses );
	j->placeUs = SP_WorkerJobClock() - t0;
	for ( i = 0; i < j->count; i++ ) {
		if ( i > 0 && j->settings.serve )
			SP_WorkerServe();		// the early fill's trace, if it asked, between this job's parts
		if ( j->item[i].newRoom ) {
			j->model->Estimate( j->scene, &j->settings, j->item[i].at, &j->item[i].room );
			j->estimates++;
			j->behind += j->item[i].room.behind;
		}
		j->item[i].coupling = j->model->Heard( j->scene, j->listener, &j->item[i].room );
	}
	j->us = SP_WorkerJobClock() - t0;
}


// the slots that need a room or a coupling, into the job; qfalse for none.
// threads: the tracer's, for a model that traces
// whether the movers moved enough from b to a, or came or went, that the
// couplings measured with b are out of date: a mover that keeps moving (a
// func_bobbing or func_rotating) then measures them again only every few units
static qboolean SP_RoomPosesMoved( const spPoseSet_t *a, const spPoseSet_t *b ) {
	int i, k;
	if ( a->numModels != b->numModels || a->num != b->num )
		return qtrue;
	for ( i = 0; i < a->num; i++ ) {
		const spPose_t *p = &a->pose[i], *q = &b->pose[i];
		if ( p->model != q->model || DistanceSquared( p->origin, q->origin ) > SP_ROOM_POSE_MOVE * SP_ROOM_POSE_MOVE )
			return qtrue;
		for ( k = 0; k < 3; k++ )
			if ( DistanceSquared( p->axis[k], q->axis[k] ) > SP_ROOM_POSE_TURN * SP_ROOM_POSE_TURN )
				return qtrue;
	}
	return qfalse;
}

static qboolean SP_RoomCollect( const vec3_t listener, int estimates, int couplings, int threads ) {
	static int next;
	const spSlotView_t *view = SP_SlotView();
	spRoomJob_t *j = &sp_roomJob;
	int i, done = 0, heard = 0;

	j->job.run = SP_RoomRunJob;
	j->scene = sp_roomScene;
	j->model = sp_roomModel;
	j->settings = sp_roomSettings;
	j->settings.threads = threads;
	j->generation = sp_roomGeneration;
	VectorCopy( listener, j->listener );
	j->count = 0;
	SP_MoverPoses( &j->poses );
	if ( j->scene && j->scene->movers.models && SP_RoomPosesMoved( &j->poses, &sp_roomPoses ) ) {
		// the movers moved: every slot's coupling is measured again
		for ( i = 0; i < SP_REFL_SLOTS; i++ )
			VectorSet( sp_roomHeardFrom[i], 1e9f, 1e9f, 1e9f );
		Com_Memcpy( &sp_roomPoses, &j->poses, SP_POSESET_BYTES( &j->poses ) );
	}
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
	sp_roomMoved += j->moved;
	sp_roomPlaceUs += j->placeUs;
	sp_roomUs += j->us;
	if ( !j->scene || Q_stricmp( j->scene->key, sp_roomLevel ) )
		return;		// of a level gone since
	if ( j->generation != sp_roomGeneration )
		return;		// of a model or settings changed since: its slots are done again
	cmd.type = SPC_ROOM;
	for ( i = 0; i < j->count; i++ ) {
		const int s = j->item[i].slot;
		cmd.u.room.slot = s;
		cmd.u.room.room = j->item[i].newRoom;
		VectorCopy( j->item[i].at, cmd.u.room.at );
		SP_RoomParams( j->model, &j->item[i].room, &cmd.u.room.params );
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
		// all of this frame's at once, here, so a capture is the same every
		// time: the tracer on this thread alone, whatever its floating-point
		// mode and the machine's cores
		if ( SP_RoomCollect( listener, SP_REFL_SLOTS, SP_REFL_SLOTS, 1 ) ) {
			sp_roomJob.settings.serve = qfalse;
			SP_WorkerRun( &sp_roomJob.job );
			SP_RoomApply();
		}
		return;
	}
	if ( SP_RoomCollect( listener, SP_ROOM_ESTIMATES, SP_ROOM_COUPLINGS, SP_ROOM_THREADS ) ) {
		sp_roomJob.settings.serve = qtrue;		// without a worker it runs here, and serves nothing
		SP_WorkerPost( &sp_roomJob.job );
		sp_roomJobOut = !SP_WorkerDone( &sp_roomJob.job );
		if ( !sp_roomJobOut )
			SP_RoomApply();		// no worker: it ran here
	}
}


// for s_reflectionTest: the room at origin on the level loaded (map, whose key
// is level), with its model's calibration, and how much of it listener hears;
// a level of 0 without a scene. With alone, the same without the movers into
// alone and *aloneHeard (#273); alone's level is 0 when the level has none
// placed. Main thread
float SP_RoomEstimateHeard( const char *map, const char *level, const vec3_t origin, const vec3_t listener, spRoomParams_t *p,
		spRoomParams_t *alone, float *aloneHeard ) {
	spRoomSettings_t settings = sp_roomSettings;
	spRoom_t room;
	if ( alone ) {
		Com_Memset( &room, 0, sizeof( room ) );
		SP_RoomParams( sp_roomModel, &room, alone );
		*aloneHeard = 0.0f;
	}
	SP_RoomSettle();
	SP_RoomTakePending();
	if ( !sp_roomScene || Q_stricmp( sp_roomScene->key, level ) ) {
		spGeometry_t *geom = map[0] ? SP_LoadMapGeometry( map ) : NULL;
		SP_RoomSetLevel( geom, level );
		SP_FreeGeometry( geom );
	}
	Com_Memset( &room, 0, sizeof( room ) );
	SP_RoomParams( sp_roomModel, &room, p );
	if ( !sp_roomScene )
		return 0.0f;
	{
		spPoseSet_t poses;
		SP_MoverPoses( &poses );
		SP_MoverScenePlace( &sp_roomScene->movers, &poses );
	}
	settings.threads = 1;		// repeatable, as a capture's
	if ( alone && sp_roomScene->movers.scene ) {
		trScene_t *movers = sp_roomScene->movers.scene;
		sp_roomScene->movers.scene = NULL;
		sp_roomModel->Estimate( sp_roomScene, &settings, origin, &room );
		SP_RoomParams( sp_roomModel, &room, alone );
		*aloneHeard = sp_roomModel->Heard( sp_roomScene, listener, &room );
		sp_roomScene->movers.scene = movers;
	}
	sp_roomModel->Estimate( sp_roomScene, &settings, origin, &room );
	SP_RoomParams( sp_roomModel, &room, p );
	return sp_roomModel->Heard( sp_roomScene, listener, &room );
}


/*
================
SP_RoomSetModel

s_reflectionTail's model (key), and the live reflections' settings it may
trace with. A change drops the job in flight and has every slot's room made
again; until then each tail plays the room it has. qfalse for a key no
model has: the estimate then. Main thread.
================
*/
qboolean SP_RoomSetModel( const char *key, const spRoomSettings_t *settings ) {
	const spRoomModel_t *model = &sp_roomEstimate;
	qboolean found = qfalse;
	int i;

	for ( i = 0; i < ARRAY_LEN( sp_roomModels ); i++ ) {
		if ( !Q_stricmp( key, sp_roomModels[i]->key ) ) {
			model = sp_roomModels[i];
			found = qtrue;
		}
	}
	if ( model != sp_roomModel || settings->rays != sp_roomSettings.rays || settings->bounces != sp_roomSettings.bounces
			|| settings->duration != sp_roomSettings.duration ) {
		sp_roomModel = model;
		sp_roomSettings = *settings;
		sp_roomSettings.serve = qfalse;		// the posted job's alone (SP_RoomUpdate): never on this thread
		sp_roomGeneration++;
		Com_Memset( sp_roomKnown, 0, sizeof( sp_roomKnown ) );
	}
	return found;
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
	Com_Printf( "rooms: movers: %i triangles in inline models; placed anew for %i jobs, %.0f us each on average\n",
		sp_roomScene ? SP_ModelTris( sp_roomScene->movers.models, NULL ) : 0, sp_roomMoved,
		sp_roomMoved ? (double)sp_roomPlaceUs / sp_roomMoved : 0.0 );
}
