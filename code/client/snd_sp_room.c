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
 * tail (#17, s_reflectionEngine engine). Game side: collision traces.
 * (see snd_sp_local.h for how the files divide)
 *
 * Each slot's room is estimated where the slot sits (RM_Estimate,
 * snd_room.c) when the slot is new or has moved SP_ROOM_MOVE since, at
 * most SP_ROOM_ESTIMATES a frame, and sent to the render side as SPC_ROOM.
 *
 * The room's reverb reaches the listener as far as the listener sees the
 * room: its coupling is the share of the points its rays first hit that the
 * listener has a clear line to. About 1 inside the room, 0 behind its walls,
 * between the two through a doorway. It is measured again when the listener
 * has moved SP_ROOM_LISTENER_MOVE since, at most SP_ROOM_COUPLINGS slots a
 * frame. During video capture all of it happens at once, so it stays
 * repeatable.
 *
 * Collision traces carry a surface's flags but not its shader, so a surface
 * is stone unless its flags say metal (SPG_Material), and sky is an opening.
 * Clip brushes aren't solid to sound. A tracer over the level's triangles
 * (#17's step 1) can take this file's place through the same callback.
 */

#include "snd_sp_mixer.h"
#include "snd_room.h"

#define SP_ROOM_MOVE			64.0f		// a slot moved this far (2 m) is estimated again
#define SP_ROOM_ESTIMATES		1			// slots estimated per frame, at most (about 0.3 ms each)
#define SP_ROOM_LISTENER_MOVE	32.0f		// the listener moved this far (1 m): a slot's coupling is measured again
#define SP_ROOM_COUPLINGS		4			// slots whose coupling is measured per frame, at most (RM_RAYS traces each)

static vec3_t		sp_roomAt[SP_REFL_SLOTS];	// where each slot's room was last estimated
static qboolean		sp_roomKnown[SP_REFL_SLOTS];
static int			sp_roomWalls[SP_REFL_SLOTS];
static vec3_t		sp_roomWall[SP_REFL_SLOTS][RM_RAYS];
static vec3_t		sp_roomHeardFrom[SP_REFL_SLOTS];	// where the listener was at the last coupling
static char			sp_roomLevel[MAX_QPATH + 16];	// the level the estimates are of (its key)
static int			sp_roomEstimates;			// since the start, for s_info
static int64_t		sp_roomUs;


// rmTrace_t on the collision model: world brushes and patches
static void SP_RoomTrace( void *ctx, const vec3_t start, const vec3_t end, rmHit_t *hit ) {
	const spAcoustics_t *m;
	trace_t tr;
	int b;

	(void)ctx;
	CM_BoxTrace( &tr, start, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
	hit->fraction = tr.startsolid ? 0.0f : tr.fraction;
	VectorCopy( tr.plane.normal, hit->normal );
	hit->open = tr.fraction >= 1.0f || ( tr.surfaceFlags & SURF_SKY );
	m = &spg_acoustics[SPG_Material( "", tr.surfaceFlags )];
	for ( b = 0; b < SND_BANDS; b++ )
		hit->absorption[b] = m->absorption[b];
}


/*
================
SP_RoomEstimate

The tail's parameters for a room estimated at origin: its decay time and
level per band. A level of 0 where the estimate found no room (open to the
sky all round).
================
*/
static void SP_RoomEstimateWalls( const vec3_t origin, rvbParams_t *p, int *walls, vec3_t *wall ) {
	const int64_t t0 = Sys_Microseconds();
	rmRoom_t room;
	int b;

	RM_Estimate( origin, SP_RoomTrace, NULL, &room );
	for ( b = 0; b < SND_BANDS; b++ ) {
		p->decay[b] = room.decay[b];
		p->level[b] = room.level[b];
	}
	if ( walls ) {
		*walls = room.walls;
		Com_Memcpy( wall, room.wall, sizeof( vec3_t ) * room.walls );
	}
	sp_roomUs += Sys_Microseconds() - t0;
	sp_roomEstimates++;
}

void SP_RoomEstimate( const vec3_t origin, rvbParams_t *p ) {
	SP_RoomEstimateWalls( origin, p, NULL, NULL );
}


/*
================
SP_RoomCoupling

The share of a room's points (rmRoom_t.wall) that listener has a clear line
to: how much of the room's reverb reaches it. 1 for a room estimated with
no points (open all round, so it has no tail anyway).
================
*/
float SP_RoomCoupling( const vec3_t listener, int walls, const vec3_t *wall ) {
	trace_t tr;
	int i, seen = 0;
	if ( !walls )
		return 1.0f;
	for ( i = 0; i < walls; i++ ) {
		CM_BoxTrace( &tr, listener, wall[i], vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
		if ( !tr.startsolid && tr.fraction >= 1.0f )
			seen++;
	}
	return (float)seen / walls;
}

// for s_reflectionTest: the room at origin, and how much of it listener hears
float SP_RoomEstimateHeard( const vec3_t origin, const vec3_t listener, rvbParams_t *p ) {
	vec3_t wall[RM_RAYS];
	int walls;
	SP_RoomEstimateWalls( origin, p, &walls, wall );
	return SP_RoomCoupling( listener, walls, (const vec3_t *)wall );
}


void SP_RoomClear( void ) {
	Com_Memset( sp_roomKnown, 0, sizeof( sp_roomKnown ) );
	sp_roomLevel[0] = '\0';
}


/*
================
SP_RoomUpdate

Estimates the rooms of the slots that are new or have moved, and sends
them. level: the level loaded, as SP_LevelKey tells levels apart (#159);
"" while none is. Main thread.
================
*/
void SP_RoomUpdate( const char *level, const vec3_t listener ) {
	static int next;
	const spSlotView_t *view;
	const qboolean capture = CL_VideoRecording();
	const int budget = capture ? SP_REFL_SLOTS : SP_ROOM_ESTIMATES;
	const int couplings = capture ? SP_REFL_SLOTS : SP_ROOM_COUPLINGS;
	spCmd_t cmd;
	int i, done = 0, heard = 0;

	if ( Q_stricmp( level, sp_roomLevel ) ) {
		SP_RoomClear();
		Q_strncpyz( sp_roomLevel, level, sizeof( sp_roomLevel ) );
	}
	if ( !level[0] )
		return;

	view = SP_SlotView();
	cmd.type = SPC_ROOM;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		const int s = ( next + i ) % SP_REFL_SLOTS;
		const spSlotState_t *slot = &view->slots[s];
		if ( !slot->used ) {
			sp_roomKnown[s] = qfalse;
			continue;
		}
		cmd.u.room.slot = s;
		if ( done < budget && ( !sp_roomKnown[s] || DistanceSquared( slot->origin, sp_roomAt[s] ) >= SP_ROOM_MOVE * SP_ROOM_MOVE ) ) {
			// a new room, heard from where the listener is
			cmd.u.room.room = qtrue;
			VectorCopy( slot->origin, cmd.u.room.at );
			SP_RoomEstimateWalls( slot->origin, &cmd.u.room.params, &sp_roomWalls[s], sp_roomWall[s] );
			cmd.u.room.coupling = SP_RoomCoupling( listener, sp_roomWalls[s], (const vec3_t *)sp_roomWall[s] );
			if ( !SP_Push( &cmd ) )
				continue;		// the queue is full: estimated again next frame
			VectorCopy( slot->origin, sp_roomAt[s] );
			VectorCopy( listener, sp_roomHeardFrom[s] );
			sp_roomKnown[s] = qtrue;
			done++;
		} else if ( sp_roomKnown[s] && heard < couplings
			&& DistanceSquared( listener, sp_roomHeardFrom[s] ) >= SP_ROOM_LISTENER_MOVE * SP_ROOM_LISTENER_MOVE ) {
			// the same room, heard from where the listener has moved to
			cmd.u.room.room = qfalse;
			cmd.u.room.coupling = SP_RoomCoupling( listener, sp_roomWalls[s], (const vec3_t *)sp_roomWall[s] );
			if ( !SP_Push( &cmd ) )
				continue;
			VectorCopy( listener, sp_roomHeardFrom[s] );
			heard++;
		}
	}
	next = ( next + 1 ) % SP_REFL_SLOTS;
}


// for s_info
void SP_RoomInfo( void ) {
	Com_Printf( "rooms: %i estimated, %.2f ms each on average\n", sp_roomEstimates,
		sp_roomEstimates ? sp_roomUs / 1000.0 / sp_roomEstimates : 0.0 );
}
