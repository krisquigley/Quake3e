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
 * snd_sp_occlusion.c -- occlusion traces for the spatial backend (game side)
 * (see snd_sp_local.h for how the files divide)
 */

#include "snd_sp_mixer.h"
#include "snd_noise.h"
#include "snd_sinc.h"

/*
================
Movers

Doors, platforms and other brush entities, as of the latest snapshot,
placed where they are at the client's current time. Gathered once per
frame on the main thread (SP_UpdateMovers) and traced with the world.
================
*/
spMover_t	sp_movers[SP_MAX_MOVERS];
int			sp_numMovers;
static int			sp_moversMap;		// CM_NumInlineModels() when they were collected


// the game's BG_EvaluateTrajectory, which the engine doesn't have
static void SP_EvaluateTrajectory( const trajectory_t *tr, int atTime, vec3_t result ) {
	float deltaTime, phase;

	switch ( tr->trType ) {
	case TR_LINEAR:
		deltaTime = ( atTime - tr->trTime ) * 0.001f;
		VectorMA( tr->trBase, deltaTime, tr->trDelta, result );
		break;
	case TR_LINEAR_STOP:
		if ( atTime > tr->trTime + tr->trDuration )
			atTime = tr->trTime + tr->trDuration;
		deltaTime = ( atTime - tr->trTime ) * 0.001f;
		if ( deltaTime < 0.0f )
			deltaTime = 0.0f;
		VectorMA( tr->trBase, deltaTime, tr->trDelta, result );
		break;
	case TR_SINE:
		phase = tr->trDuration ? sinf( (float)( atTime - tr->trTime ) / tr->trDuration * 2.0f * (float)M_PI ) : 0.0f;
		VectorMA( tr->trBase, phase, tr->trDelta, result );
		break;
	case TR_GRAVITY:
		deltaTime = ( atTime - tr->trTime ) * 0.001f;
		VectorMA( tr->trBase, deltaTime, tr->trDelta, result );
		result[2] -= 0.5f * 800.0f * deltaTime * deltaTime;		// DEFAULT_GRAVITY
		break;
	default:	// TR_STATIONARY, TR_INTERPOLATE
		VectorCopy( tr->trBase, result );
		break;
	}
}


void SP_UpdateMovers( void ) {
	const int numModels = CM_NumInlineModels();
	int i;

	sp_numMovers = 0;
	sp_moversMap = numModels;
	if ( cls.state != CA_ACTIVE || !cl.snap.valid || numModels <= 1 )
		return;

	for ( i = 0; i < cl.snap.numEntities && sp_numMovers < SP_MAX_MOVERS; i++ ) {
		const entityState_t *es = &cl.parseEntities[( cl.snap.parseEntitiesNum + i ) & ( MAX_PARSE_ENTITIES - 1 )];
		spMover_t *m;
		vec3_t mins, maxs;

		if ( es->solid != SOLID_BMODEL || es->modelindex <= 0 || es->modelindex >= numModels )
			continue;
		m = &sp_movers[sp_numMovers];
		m->index = es->modelindex;
		m->model = CM_InlineModel( es->modelindex );
		SP_EvaluateTrajectory( &es->pos, cl.serverTime, m->origin );
		SP_EvaluateTrajectory( &es->apos, cl.serverTime, m->angles );
		CM_ModelBounds( m->model, mins, maxs );
		if ( m->angles[0] || m->angles[1] || m->angles[2] ) {
			const float r = RadiusFromBounds( mins, maxs );
			VectorSet( mins, -r, -r, -r );
			VectorSet( maxs, r, r, r );
		}
		VectorAdd( m->origin, mins, m->absmin );
		VectorAdd( m->origin, maxs, m->absmax );
		sp_numMovers++;
	}
}


// the movers' poses, for the image sources and the early fill (#229)
void SP_MoverPoses( spPoseSet_t *out ) {
	int i;
	out->numModels = CM_NumInlineModels();
	out->num = 0;
	if ( sp_numMovers && ( sp_moversMap != out->numModels || cls.state != CA_ACTIVE ) )
		return;		// of the level before (see SP_Occlusion)
	for ( i = 0; i < sp_numMovers && out->num < SP_MAX_POSES; i++ ) {
		spPose_t *p = &out->pose[out->num++];
		p->model = sp_movers[i].index;
		VectorCopy( sp_movers[i].origin, p->origin );
		AnglesToAxis( sp_movers[i].angles, p->axis );
	}
}


static qboolean SP_Solid( const vec3_t p, const spMover_t *mover ) {
	if ( mover )
		return ( CM_TransformedPointContents( p, mover->model, mover->origin, mover->angles ) & CONTENTS_SOLID ) != 0;
	return ( CM_PointContents( p, 0 ) & CONTENTS_SOLID ) != 0;
}


// does the segment a-b (grown by pad) touch the box?
static qboolean SP_SegmentTouchesBox( const vec3_t a, const vec3_t b, float pad, const vec3_t mins, const vec3_t maxs ) {
	float t0 = 0.0f, t1 = 1.0f;
	int i;

	for ( i = 0; i < 3; i++ ) {
		const float lo = mins[i] - pad, hi = maxs[i] + pad, d = b[i] - a[i];
		if ( fabsf( d ) < 1e-6f ) {
			if ( a[i] < lo || a[i] > hi )
				return qfalse;
		} else {
			float ta = ( lo - a[i] ) / d, tb = ( hi - a[i] ) / d;
			if ( ta > tb ) { const float t = ta; ta = tb; tb = t; }
			if ( ta > t0 ) t0 = ta;
			if ( tb < t1 ) t1 = tb;
			if ( t0 > t1 )
				return qfalse;
		}
	}
	return qtrue;
}


/*
================
SP_WallThickness

Distance from entry (just inside a wall of the world, or of mover) along
dir until the point is no longer solid, up to maxDist.
================
*/
static float SP_WallThickness( const vec3_t entry, const vec3_t dir, float maxDist, const spMover_t *mover ) {
	vec3_t p;
	float inside = 0.0f, outside, step = SP_OCCL_STEP;
	int i;

	for ( outside = step; outside < maxDist; outside += step ) {
		VectorMA( entry, outside, dir, p );
		if ( !SP_Solid( p, mover ) )
			break;
		inside = outside;
	}
	if ( outside >= maxDist )
		return maxDist;
	// narrow down the exit
	for ( i = 0; i < 3; i++ ) {
		const float mid = 0.5f * ( inside + outside );
		VectorMA( entry, mid, dir, p );
		if ( SP_Solid( p, mover ) )
			inside = mid;
		else
			outside = mid;
	}
	return 0.5f * ( inside + outside );
}


/*
================
SP_RayLoss

Sound lost along one ray, per band (dB), from every wall it passes through.
Each wall follows the mass law: 6 dB more per octave and per doubling of
mass (thickness times density). A 16-unit stone wall costs 6/18/30 dB in
the low/mid/high bands. Returns qfalse if the ray starts inside a wall.
================
*/
static const float sp_wallRefLoss[SP_OCCL_BANDS] = { 6.0f, 18.0f, 30.0f };

static void SP_AddWallLoss( float loss[SP_OCCL_BANDS], float thick, int surfaceFlags ) {
	// metal surfaces count as denser
	const float mass = MAX( thick, 1.0f ) * ( ( surfaceFlags & SURF_METALSTEPS ) ? 2.0f : 1.0f );
	int b;
	for ( b = 0; b < SP_OCCL_BANDS; b++ ) {
		const float l = sp_wallRefLoss[b] + 20.0f * log10f( mass / SP_OCCL_REF_THICK );
		if ( l > 0.0f )
			loss[b] += l;
	}
}

static qboolean SP_RayLoss( const vec3_t start, const vec3_t end, const spMover_t **movers, int numMovers,
	float loss[SP_OCCL_BANDS], qboolean *blocked ) {
	vec3_t dir, pos;
	trace_t tr;
	float remaining, length;
	int walls, b, m;

	for ( b = 0; b < SP_OCCL_BANDS; b++ )
		loss[b] = 0.0f;
	*blocked = qfalse;

	VectorSubtract( end, start, dir );
	length = remaining = VectorNormalize( dir );
	VectorCopy( start, pos );

	// doors and platforms: each one the ray passes through, once
	for ( m = 0; m < numMovers; m++ ) {
		vec3_t entry;
		float thick;

		if ( !SP_SegmentTouchesBox( start, end, 0.0f, movers[m]->absmin, movers[m]->absmax ) )
			continue;
		CM_TransformedBoxTrace( &tr, start, end, vec3_origin, vec3_origin, movers[m]->model, CONTENTS_SOLID,
			movers[m]->origin, movers[m]->angles, qfalse );
		if ( tr.startsolid || tr.fraction >= 1.0f )
			continue;		// listener inside it (riding it), or clear
		*blocked = qtrue;
		VectorMA( tr.endpos, 0.5f, dir, entry );
		thick = SP_WallThickness( entry, dir, MIN( length * ( 1.0f - tr.fraction ), SP_OCCL_MAX_THICK ), movers[m] );
		SP_AddWallLoss( loss, thick, tr.surfaceFlags );
	}


	for ( walls = 0; walls < SP_OCCL_MAX_WALLS && remaining > 0.0f; walls++ ) {
		vec3_t entry;
		float travelled, thick;

		CM_BoxTrace( &tr, pos, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
		if ( tr.startsolid && walls == 0 )
			return qfalse;
		if ( tr.fraction >= 1.0f )
			break;
		*blocked = qtrue;

		travelled = Distance( pos, tr.endpos );
		remaining -= travelled;
		VectorMA( tr.endpos, 0.5f, dir, entry );
		thick = SP_WallThickness( entry, dir, MIN( remaining, SP_OCCL_MAX_THICK ), NULL );
		if ( thick < 1.0f )
			thick = 1.0f;
		SP_AddWallLoss( loss, thick, tr.surfaceFlags );

		VectorMA( entry, thick + 0.5f, dir, pos );
		remaining -= thick + 1.0f;
	}
	return qtrue;
}


/*
================
SP_Occlusion

How much of a sound at source is hidden from the listener by world
geometry, per band: traces from the listener to the source and to four
points on a disc around it (facing the listener), and averages what gets
through each ray by energy, so open rays dominate. Fills loss[] in dB and
returns the fraction of rays blocked. Doors, platforms and other brush
entities count too (s_occlusionMovers), except one the sound comes from.
================
*/
float SP_Occlusion( const vec3_t listener, const vec3_t source, float loss[SP_OCCL_BANDS] ) {
	const float strength = s_occlusionStrength->value, maxLoss = s_occlusionMaxLoss->value;
	const spMover_t *movers[SP_MAX_MOVERS];
	vec3_t dir, side, up, end;
	double through[SP_OCCL_BANDS] = { 0.0, 0.0, 0.0 };
	float dist, rayLoss[SP_OCCL_BANDS];
	qboolean blockedRay;
	int i, b, rays = 0, blocked = 0, numMovers = 0;

	for ( b = 0; b < SP_OCCL_BANDS; b++ )
		loss[b] = 0.0f;
	if ( CM_NumInlineModels() <= 0 )
		return 0.0f;	// no map loaded

	VectorSubtract( source, listener, dir );
	dist = VectorNormalize( dir );
	if ( dist <= SP_OCCL_PULLBACK * 2.0f )
		return 0.0f;
	PerpendicularVector( side, dir );
	CrossProduct( dir, side, up );

	// movers near the path, other than one the sound comes from (a door's
	// own sound plays from inside the door)
	// movers are collected once per cgame frame: after a map change, until
	// the new map's first frame, the list still names the old map's models
	if ( sp_numMovers && ( sp_moversMap != CM_NumInlineModels() || cls.state != CA_ACTIVE ) )
		sp_numMovers = 0;
	if ( s_occlusionMovers->integer ) {
		for ( i = 0; i < sp_numMovers; i++ ) {
			const spMover_t *m = &sp_movers[i];
			if ( !SP_SegmentTouchesBox( listener, source, SP_OCCL_RADIUS, m->absmin, m->absmax ) )
				continue;
			if ( SP_SegmentTouchesBox( source, source, 8.0f, m->absmin, m->absmax ) )
				continue;
			movers[numMovers++] = m;
		}
	}

	for ( i = 0; i < SP_OCCL_RAYS; i++ ) {
		VectorCopy( source, end );
		if ( i == 1 ) VectorMA( end, SP_OCCL_RADIUS, side, end );
		else if ( i == 2 ) VectorMA( end, -SP_OCCL_RADIUS, side, end );
		else if ( i == 3 ) VectorMA( end, SP_OCCL_RADIUS, up, end );
		else if ( i == 4 ) VectorMA( end, -SP_OCCL_RADIUS, up, end );

		// an offset point inside a wall says nothing about the path to the sound
		if ( i > 0 && ( CM_PointContents( end, 0 ) & CONTENTS_SOLID ) )
			continue;

		VectorMA( end, -SP_OCCL_PULLBACK, dir, end );
		if ( !SP_RayLoss( listener, end, movers, numMovers, rayLoss, &blockedRay ) ) {
			for ( b = 0; b < SP_OCCL_BANDS; b++ )
				loss[b] = 0.0f;
			return 0.0f;	// listener inside geometry (noclip): don't muffle everything
		}
		rays++;
		if ( blockedRay )
			blocked++;
		// cap the loss but keep its tilt, so heavily blocked sounds stay
		// audible and still sound muffled rather than just quiet
		{
			float worst = 0.0f, scale = strength;
			for ( b = 0; b < SP_OCCL_BANDS; b++ )
				worst = MAX( worst, rayLoss[b] * strength );
			if ( worst > maxLoss )
				scale *= maxLoss / worst;
			for ( b = 0; b < SP_OCCL_BANDS; b++ )
				through[b] += pow( 10.0, -rayLoss[b] * scale / 10.0 );
		}
	}
	if ( !rays )
		return 0.0f;

	for ( b = 0; b < SP_OCCL_BANDS; b++ )
		loss[b] = (float)MAX( 0.0, -10.0 * log10( through[b] / rays ) ) + 0.0f;	// no -0
	return (float)blocked / rays;
}


/*
================
The game side's occlusion schedule

A voice is traced when it starts (fresh), then again once 1/SP_OCCL_RATE s
has passed, since tracing is the expensive part. The clock is the caller's,
in perSecond units: live voices go by the game's clock (cls.realtime, #196),
so the traces don't follow the device period, and the test commands, which
render many blocks within one frame, by the render clock.
================
*/

// a voice whose occlusion is off: head-locked, or s_occlusion 0
qboolean SP_OcclOff( spOcclState_t *os, qboolean headLocked ) {
	if ( !headLocked && s_occlusion->integer )
		return qfalse;
	os->occl.amount = 0.0f;
	VectorClear( os->occl.loss );
	return qtrue;
}

// the time since the voice's last trace when it is due another, else -1
int SP_OcclDue( const spOcclState_t *os, int now, int perSecond ) {
	// whole units, rounded down: 33 ms keeps 60 fps at every second frame
	const int age = now - os->time;
	if ( age < 0 || age >= perSecond / SP_OCCL_RATE )
		return age < 0 ? perSecond : age;		// a clock that went back: due now
	return -1;
}

void SP_OcclTrace( spOcclState_t *os, const vec3_t listener, const vec3_t source, int now ) {
	os->occl.amount = SP_Occlusion( listener, source, os->occl.loss );
	os->time = now;
}

void SP_OcclUpdate( spOcclState_t *os, qboolean fresh, qboolean headLocked, const vec3_t listener, const vec3_t source,
	int now, int perSecond ) {
	if ( SP_OcclOff( os, headLocked ) )
		return;
	if ( fresh || SP_OcclDue( os, now, perSecond ) >= 0 )
		SP_OcclTrace( os, listener, source, now );
}
