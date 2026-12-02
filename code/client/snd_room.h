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
 * snd_room.h -- the room round a point, estimated from rays (#17): its
 * volume, the mean free path between reflections, its absorption per band
 * with the openings that let sound out, and from them the late tail's decay
 * time (Eyring) and level (Sabine's room constant)
 *
 * An estimate until #17's tracer gives energy fields; the late tail
 * (snd_reverb.h) takes decay times and levels whatever produces them. The
 * caller traces, so the estimate runs on the level's collision model or on
 * any other scene, and says what each surface absorbs.
 */

#ifndef SND_ROOM_H
#define SND_ROOM_H

#include "../qcommon/q_shared.h"
#include "snd_acoustics.h"

#define RM_RAYS		64				// rays from the point
#define RM_WALL_OFFSET	4.0f		// game units in front of a surface for its point in rmRoom_t.wall

// where a ray stopped
typedef struct {
	float		fraction;					// of the way to the end; 0: started in a solid
	vec3_t		normal;						// the surface's
	qboolean	open;						// the ray left the level (sky); also when nothing was hit
	float		absorption[SND_BANDS];		// the surface's energy absorption per band
} rmHit_t;

// traces a ray from start to end; ctx is the caller's
typedef void ( *rmTrace_t )( void *ctx, const vec3_t start, const vec3_t end, rmHit_t *hit );

typedef struct {
	int		rays;					// rays from the point that found a room (0: the point is in a solid)
	float	open;					// share of those that left the level
	float	volume;					// m^3, seen from the point
	float	meanFreePath;			// m, between reflections
	float	surface;				// m^2, 4 V over the mean free path, openings included
	float	absorption[SND_BANDS];	// the mean over the reflections; an opening absorbs everything
	float	decay[SND_BANDS];		// s to fall by 60 dB; 0: no late tail
	float	level[SND_BANDS];		// the reverberant field's energy over the direct sound's at 1 m, 16 pi / R
	int		walls;
	vec3_t	wall[RM_RAYS];			// where the rays from the point hit, RM_WALL_OFFSET in front: what can be seen of the room
} rmRoom_t;

// the room round origin, from rays traced by trace; the same origin and
// scene give the same estimate
void	RM_Estimate( const vec3_t origin, rmTrace_t trace, void *ctx, rmRoom_t *room );

#endif
