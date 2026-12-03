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
 * snd_sp_speakers.h -- the map's looping speakers (game side, #92)
 *
 * The looped target_speaker entities of the map being played, read from its
 * entity lump, so that a loop is known as a map speaker by its origin and
 * sound, whichever call the cgame added it with: baseq3's cgame plays them
 * through S_AddRealLoopingSound, CPMA's through S_AddLoopingSound.
 */
#ifndef SND_SP_SPEAKERS_H
#define SND_SP_SPEAKERS_H

#include "../qcommon/q_shared.h"

#define SPK_MAX_SPEAKERS	MAX_GENTITIES
#define SPK_MATCH_DIST		1.0f		// a loop within this of a speaker's origin, on each axis, is that speaker

typedef struct {
	vec3_t		origin;
	char		sound[MAX_QPATH];	// as the game registers it, with ".wav" added when the noise key lacks it
	int			spawnflags;			// 1 looped on, 2 looped off
} spkSpeaker_t;

// keeps the list on the level the client has loaded: mapname for display
// ("" for none), and key, what tells levels apart (the name with the map's
// checksum). Read from CM_EntityString when the key changes. Returns the
// list's generation, which changes with every rebuild and is never 0.
int					SPK_SetMap( const char *mapname, const char *key );
// qtrue when a loop at origin playing sound is one of the listed speakers
qboolean			SPK_Match( const vec3_t origin, const char *sound );
const char			*SPK_MapName( void );
int					SPK_NumSpeakers( void );
const spkSpeaker_t	*SPK_Speaker( int i );

#endif
