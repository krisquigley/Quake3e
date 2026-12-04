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
 * snd_sp_roomfield.c -- the tracer's fields as a room model for the engine's
 * late tail (#17 steps 2-3, #216; s_reflectionTail field). Game side, run on
 * the sound worker with the rooms' other work (snd_sp_room.c).
 *
 * A slot's room is the energy field the tracer (snd_tracer.c) finds with the
 * listener and the source both at the slot's place: the room's own response
 * there, as the estimate's room is the room round the point. Per band:
 * - the decay is the field's T30 by Schroeder's backward integration
 *   (TR_Decay), or its T20 or EDT where it doesn't fall that far;
 * - the level makes the tail's energy after SP_FIELD_LATE the field's after
 *   it, as an exponential of that decay: the tail plays the late part, and
 *   the image sources (#16) what is earlier.
 *
 * The tracer's surfaces are Steam Audio's model, so its decay times are
 * about Steam Audio's, and the tail takes them as they are:
 * s_reflectionDecayScale is the estimate's calibration. The estimate still
 * finds the points that show the room, for how much of it the listener
 * hears, and a point with no room round it (in a solid, or open all round),
 * which has no tail here either.
 *
 * On the sound worker a room is traced in slices of rays, and the early
 * fill's trace, when it has asked for one, runs between them (#293), so it
 * waits for one slice rather than the room. The slices add up to the one
 * trace exactly.
 */

#include "snd_sp_local.h"
#include "snd_sp_worker.h"
#include "snd_tracer.h"

#define SP_FIELD_LATE		0.08f		// s: the tail's energy from here on is the field's
#define SP_FIELD_MAX_BINS	300			// s_reflectionDuration's 3 s
#define SP_FIELD_SEED		0x5eed2u	// the same rays for every room
#define SP_FIELD_LN_1E6		13.8155106f	// ln 10^6: 60 dB of energy
// rays a slice, when serving (#293): about 0.8 ms at the reflections
// profile's 2048 rays and 8 bounces. Slices that start on chunks' starts add
// up to the whole trace exactly
#define SP_FIELD_SLICE_RAYS	256
#if SP_FIELD_SLICE_RAYS % TR_CHUNK_RAYS
#error SP_FIELD_SLICE_RAYS must be a multiple of TR_CHUNK_RAYS
#endif
// the rays a room traces at most, whatever s_reflectionRays (#348); the early
// fill traces s_reflectionRays. A room's time is its trace, in proportion to
// its rays. At the reflections-high profile's 4096 a room took 18 ms on the
// sound worker, and a slot's new room came 71 to 79 ms after it fell due on
// average (14 ms at the reflections profile's 2048). At 39 places on q3dm6,
// 2048 rays gave the same median decay and level as 4096, within 2% and
// 0.1 dB (each room within about 15% and 1.3 dB), in half the time.
// s_reflectionTail's description gives the number too
#define SP_FIELD_MAX_RAYS	2048
// the level's calibration against Steam Audio's reflections, by the
// estimate's method (#189): the median of 40 places in the source's room on
// q3dm1, q3dm6 and q3dm7, the late energy 23.0 dB under Steam Audio's on
// each map without it. The tracer's fields are Steam Audio's energy fields
// there (within 0.3 dB, the field test), so this is between the tail's
// render and Steam Audio's convolution of the same energy, not the rooms;
// the estimate's SP_TAIL_LEVEL holds the same, with its own bias
#define SP_FIELD_LEVEL		198.0f


static void SP_RoomFieldModel( const spRoomScene_t *scene, const spRoomSettings_t *set, const vec3_t origin, spRoom_t *room ) {
	const float duration = Com_Clamp( SP_FIELD_LATE + 2 * TR_BIN_SECONDS, SP_FIELD_MAX_BINS * TR_BIN_SECONDS, set->duration );
	const int late = (int)( SP_FIELD_LATE / TR_BIN_SECONDS + 0.5f );
	float omni[SP_FIELD_MAX_BINS];
	vec3_t source;
	trSettings_t ts;
	trField_t field;
	trTrace_t *trace;
	trStats_t part;
	int64_t t;
	int b, i, first, slice;

	// the points that show the room, and whether there is one; it fills the
	// cost's points
	sp_roomEstimate.Estimate( scene, set, origin, room );
	Com_Memset( &room->params, 0, sizeof( room->params ) );
	if ( !room->walls )
		return;
	if ( !TR_FieldAlloc( &field, 0, duration ) )
		return;
	if ( field.bins > SP_FIELD_MAX_BINS ) {
		TR_FieldFree( &field );
		return;
	}

	Com_Memset( &ts, 0, sizeof( ts ) );
	ts.rays = MIN( set->rays, SP_FIELD_MAX_RAYS );
	ts.bounces = set->bounces;
	ts.duration = duration;
	ts.order = 0;
	ts.minDistance = 1.0f;			// Steam Audio's irradianceMinDistance, as the field test has it
	ts.air[0] = TR_AIR_LOW;			// Steam Audio's, as its response has
	ts.air[1] = TR_AIR_MID;
	ts.air[2] = TR_AIR_HIGH;
	ts.seed = SP_FIELD_SEED;
	ts.threads = MAX( set->threads, 1 );
	VectorCopy( origin, source );
	// serving, in slices with the early fill's turn before each
	slice = set->serve ? SP_FIELD_SLICE_RAYS : ts.rays;
	t = SP_WorkerJobClock();
	trace = TR_TraceStart( SP_RoomSceneTracer( scene ), SP_RoomSceneMovers( scene ), &ts, origin, (const vec3_t *)&source, 1, &field );
	if ( trace )
		room->cost.rays = ts.rays;
	for ( first = 0; trace && first < ts.rays; first += slice ) {
		if ( set->serve )
			SP_WorkerServe();
		TR_TraceRays( trace, first, first + slice, &part );
		room->cost.casts += part.casts;
		room->cost.hits += part.hits;
	}
	TR_TraceEnd( &trace );
	room->cost.traceUs = SP_WorkerJobClock() - t;

	t = SP_WorkerJobClock();
	for ( b = 0; b < SND_BANDS; b++ ) {
		double after = 0.0;
		float decay, k, kept;
		trDecay_t d;

		TR_FieldOmni( &field, b, omni );
		TR_Decay( omni, field.bins, TR_BIN_SECONDS, &d );
		decay = d.t30 > 0.0f ? d.t30 : d.t20 > 0.0f ? d.t20 : d.edt;
		if ( decay <= 0.0f )
			continue;		// no decay to fit: no tail in this band
		for ( i = late; i < field.bins; i++ )
			after += omni[i];
		k = SP_FIELD_LN_1E6 / decay;
		// the share of an exponential's energy after SP_FIELD_LATE that falls
		// before the field ends
		kept = 1.0f - expf( -k * ( field.bins - late ) * TR_BIN_SECONDS );
		room->params.decay[b] = decay;
		room->params.level[b] = (float)after / MAX( kept, 1e-3f ) * expf( k * late * TR_BIN_SECONDS );
	}
	room->cost.fitUs = SP_WorkerJobClock() - t;
	TR_FieldFree( &field );
}


// how much of the room the listener hears: as the estimate measures it, from
// the points the estimate found
static float SP_RoomFieldHeard( const spRoomScene_t *scene, const vec3_t listener, const spRoom_t *room ) {
	return sp_roomEstimate.Heard( scene, listener, room );
}


const spRoomModel_t sp_roomField = { "field", "the tracer's fields (TR_TraceOver) on the level's triangles and its movers'",
	qfalse, SP_FIELD_LEVEL, SP_RoomFieldModel, SP_RoomFieldHeard };
