/*
===========================================================================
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
 * snd_room.c -- the room round a point, from rays (see snd_room.h)
 *
 * RM_RAYS rays leave the point in directions spread evenly over the sphere
 * (a Fibonacci lattice). Their first hits give the volume seen from the
 * point, (4 pi / 3) times the mean cube of their lengths; a ray that leaves
 * the level counts as an opening at the mean length of the others. From
 * each first hit, the ray goes on for RM_BOUNCES diffuse (Lambertian)
 * reflections. Diffuse reflection hits each surface about in proportion to
 * its area, so the reflections' mean absorption is the room's, and their
 * mean length between surfaces is the mean free path, 4 V / S in a room
 * without obstacles (Kosten 1960). A reflection that leaves the level
 * absorbs everything.
 *
 * The decay time follows Eyring: 60 dB over the time that the energy, which
 * keeps 1 - a at each reflection and meets c / mfp reflections a second,
 * takes to fall by 10^6. The level is the reverberant field's energy
 * density over the direct sound's at 1 m, 16 pi / R with the room constant
 * R = S a / (1 - a) (Kuttruff, Room Acoustics, 2009, ch. 5). Air absorption
 * is left out, as Steam Audio's reflections leave it out (v4.8.1,
 * core/src/core/reflection_simulator.cpp).
 */

#include "snd_room.h"

#define RM_BOUNCES			4			// diffuse reflections followed from each first hit
#define RM_RANGE			4096.0f		// units a ray is traced (128 m)
#define RM_OFFSET			0.5f		// units off a surface where a reflected ray starts
#define RM_SEED				0x5eed		// the same rays for every estimate
#define RM_MIN_ABSORPTION	0.001f		// a room absorbs at least this, so its tail ends
#define RM_MAX_ABSORPTION	0.999f		// above: no late tail
#define RM_MAX_DECAY		10.0f		// s
#define RM_LN_1E6			13.8155106f	// ln 10^6: 60 dB of energy


// direction i of n spread evenly over the sphere
static void RM_Direction( int i, int n, vec3_t dir ) {
	const float golden = M_PI * ( 3.0f - sqrtf( 5.0f ) );
	const float z = 1.0f - ( 2.0f * i + 1.0f ) / n;
	const float r = sqrtf( 1.0f - z * z );
	dir[0] = r * cosf( golden * i );
	dir[1] = r * sinf( golden * i );
	dir[2] = z;
}


// a direction off a surface of this normal, drawn in proportion to the
// cosine of its angle to the normal
static void RM_Lambert( const vec3_t normal, int *seed, vec3_t dir ) {
	const float u = Q_random( seed ), phi = 2.0f * M_PI * Q_random( seed );
	const float r = sqrtf( u ), up = sqrtf( 1.0f - u );
	vec3_t t, b, a = { 1.0f, 0.0f, 0.0f };
	int i;

	if ( fabsf( normal[0] ) > 0.9f )
		VectorSet( a, 0.0f, 1.0f, 0.0f );
	CrossProduct( a, normal, t );
	VectorNormalize( t );
	CrossProduct( normal, t, b );
	for ( i = 0; i < 3; i++ )
		dir[i] = r * cosf( phi ) * t[i] + r * sinf( phi ) * b[i] + up * normal[i];
}


// traces from start along dir; qfalse when the ray started in a solid
static qboolean RM_Trace( rmTrace_t trace, void *ctx, const vec3_t start, const vec3_t dir, rmHit_t *hit, vec3_t at ) {
	vec3_t end;
	VectorMA( start, RM_RANGE, dir, end );
	trace( ctx, start, end, hit );
	if ( hit->fraction <= 0.0f )
		return qfalse;
	if ( hit->fraction >= 1.0f )
		hit->open = qtrue;
	VectorMA( start, hit->fraction * RM_RANGE, dir, at );
	return qtrue;
}


void RM_Estimate( const vec3_t origin, rmTrace_t trace, void *ctx, rmRoom_t *room ) {
	double cubes = 0.0, lengths = 0.0, absorbed[SND_BANDS] = { 0.0 };
	int closed = 0, opened = 0, segments = 0, reflections = 0, seed = RM_SEED;
	int i, k, b;

	Com_Memset( room, 0, sizeof( *room ) );
	for ( i = 0; i < RM_RAYS; i++ ) {
		vec3_t dir, at, normal, start;
		rmHit_t hit;

		RM_Direction( i, RM_RAYS, dir );
		if ( !RM_Trace( trace, ctx, origin, dir, &hit, at ) )
			continue;
		if ( hit.open ) {
			opened++;
			continue;
		}
		closed++;
		cubes += pow( hit.fraction * RM_RANGE / SND_UNITS_PER_METRE, 3.0 );
		VectorCopy( hit.normal, normal );
		if ( DotProduct( normal, dir ) > 0.0f )
			VectorScale( normal, -1.0f, normal );
		VectorMA( at, RM_WALL_OFFSET, normal, room->wall[room->walls] );	// a macro: its output is evaluated per component
		room->walls++;

		// diffuse reflections from here
		for ( k = 0; k <= RM_BOUNCES; k++ ) {
			reflections++;
			if ( hit.open ) {
				for ( b = 0; b < SND_BANDS; b++ )
					absorbed[b] += 1.0;
				break;
			}
			for ( b = 0; b < SND_BANDS; b++ )
				absorbed[b] += hit.absorption[b];
			if ( k == RM_BOUNCES )
				break;
			VectorCopy( hit.normal, normal );
			if ( DotProduct( normal, dir ) > 0.0f )
				VectorScale( normal, -1.0f, normal );		// the side the ray came from
			VectorMA( at, RM_OFFSET, normal, start );
			RM_Lambert( normal, &seed, dir );
			if ( !RM_Trace( trace, ctx, start, dir, &hit, at ) )
				break;				// started in a solid (a crack between brushes): no further
			if ( !hit.open ) {
				lengths += hit.fraction * RM_RANGE / SND_UNITS_PER_METRE;
				segments++;
			}
		}
	}

	room->rays = closed + opened;
	if ( !room->rays )
		return;
	room->open = (float)opened / room->rays;
	if ( !closed || !segments )
		return;			// open to the sky all round: no late tail

	room->volume = 4.0f * M_PI / 3.0f * cubes / closed;
	room->meanFreePath = lengths / segments;
	room->surface = 4.0f * room->volume / room->meanFreePath;
	for ( b = 0; b < SND_BANDS; b++ ) {
		const float a = MAX( absorbed[b] / reflections, RM_MIN_ABSORPTION );
		room->absorption[b] = a;
		if ( a >= RM_MAX_ABSORPTION )
			continue;
		room->decay[b] = RM_LN_1E6 * room->meanFreePath / ( SND_SPEED_OF_SOUND * -logf( 1.0f - a ) );
		if ( room->decay[b] > RM_MAX_DECAY )
			room->decay[b] = RM_MAX_DECAY;
		room->level[b] = 16.0f * M_PI * ( 1.0f - a ) / ( room->surface * a );
	}
}
