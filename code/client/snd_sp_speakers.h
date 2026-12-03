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
 * snd_sp_speakers.h -- the map's speakers (game side, #92, #159)
 *
 * The target_speaker entities of the map being played, read from its entity
 * lump, each of the kind it plays as (Use_Target_Speaker in g_target.c):
 * - a loop is known as a map speaker by its origin and sound, whichever call
 *   the cgame added it with: baseq3's cgame plays them through
 *   S_AddRealLoopingSound, CPMA's through S_AddLoopingSound (#92);
 * - a one-shot plays at the speaker, when the map triggers it
 *   (EV_GENERAL_SOUND) or on a timer (CG_Speaker), so it is known the same way;
 * - a global one plays on the listener's entity, as if from the player's head
 *   (EV_GLOBAL_SOUND), so it is known by its sound alone.
 * A speaker whose noise is a player sound ('*') or that plays on its activator
 * (spawnflags 8) plays as that player's sound, and isn't listed.
 * Each listed speaker has a size (#159 item 3): its entity's radius key, else
 * the measured size of its sound's source (SPK_SizeOf's table), else none.
 */
#ifndef SND_SP_SPEAKERS_H
#define SND_SP_SPEAKERS_H

#include "../qcommon/q_shared.h"

#define SPK_MAX_SPEAKERS	MAX_GENTITIES
#define SPK_MATCH_DIST		1.0f		// a sound within this of a speaker's origin, on each axis, is that speaker

typedef enum {
	SPK_LOOP,						// looped on or off (spawnflags 1 or 2)
	SPK_ONESHOT,					// played at the speaker, triggered or on a timer
	SPK_GLOBAL,						// spawnflags 4: played on the listener's entity
	SPK_KINDS
} spkKind_t;

typedef enum {
	SPK_SIZE_NONE,					// no size of its own
	SPK_SIZE_KEY,					// the entity's radius key
	SPK_SIZE_TABLE					// its sound's, measured on the retail maps
} spkSizeFrom_t;

typedef struct {
	vec3_t		origin;
	char		sound[MAX_QPATH];	// as the game registers it, with ".wav" added when the noise key lacks it
	int			spawnflags;			// 1 looped on, 2 looped off, 4 global
	spkKind_t	kind;
	float		size;				// its radius in game units; 0 for none
	spkSizeFrom_t	sizeFrom;
} spkSpeaker_t;

// keeps the list on the level the client has loaded: mapname for display
// ("" for none), and key, what tells levels apart (the name with the map's
// checksum). Read from CM_EntityString when the key changes. Returns the
// list's generation, which changes with every rebuild and is never 0.
int					SPK_SetMap( const char *mapname, const char *key );
// the listed speaker of kind that a sound at origin playing sound is; NULL for none
const spkSpeaker_t	*SPK_Match( spkKind_t kind, const vec3_t origin, const char *sound );
// qtrue when sound is one of the listed speakers of kind, wherever it plays
qboolean			SPK_HasSound( spkKind_t kind, const char *sound );
const char			*SPK_MapName( void );
int					SPK_NumSpeakers( spkKind_t kind );
const spkSpeaker_t	*SPK_Speaker( spkKind_t kind, int i );		// the kind's i-th
// a speaker's size from its entity's radius key (0 or less: none) and its
// sound: the key, else the table's size for the sound, else 0 (from: which)
float				SPK_SizeOf( const char *sound, float radiusKey, spkSizeFrom_t *from );
// the table's i-th sound and its size; NULL past its end
const char			*SPK_TableSize( int i, float *size );

#endif
