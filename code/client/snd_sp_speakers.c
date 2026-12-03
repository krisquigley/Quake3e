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
 * snd_sp_speakers.c -- the map's speakers (game side, #92, #159)
 * (see snd_sp_speakers.h)
 */

#include "snd_sp_speakers.h"
#include "../qcommon/qcommon.h"
#include "../qcommon/cm_public.h"

/*
The sizes of the retail maps' looping sounds that come from a source of their
own (#159 item 3), as radii in game units. Measured over the 36 retail maps'
490 looping target_speakers from their draw surfaces: the source is the
effect or liquid surface within 64 units of a speaker, its size the
half-diagonal of that shader's surfaces within 48 units of it, and the
figure each sound's median (https://github.com/krisquigley/Quake3e/issues/159).
Every other sound (wind, drones, ambiences, machinery: areas, with no source
surface) has none, and plays at s_ambientRadius.
*/
static const struct {
	const char	*sound;
	float		size;
} spk_sizes[] = {
	{ "sound/world/fire1.wav",				40.0f },	// 203 speakers on 18 maps, 153 by a flame (flameanim_blue, flame1side): 39 (17-42)
	{ "sound/world/firesoft.wav",			24.0f },	// 66 on 4 maps, 60 by a flame (flame1side): 23 (17-27)
	{ "sound/world/fireloud.wav",			40.0f },	// 5, none by a flame within 64 units (flame1dark at about 106): fire1's
	{ "sound/world/lava_amb_01_quiet.wav",	64.0f },	// 18 round q3tourney1's pool: by the lava 64 (56-96), half their spacing 63
	{ "sound/world/lava1.wav",				64.0f },	// 5 on 1 map, 4 by protolava: 71 (63-82); the pool's patch, as the line above
};

static struct {
	char			map[MAX_QPATH];		// the map the list is for; "" for none
	char			key[MAX_QPATH + 16];	// the level's key (SPK_SetMap)
	int				generation;
	int				num;
	spkSpeaker_t	speakers[SPK_MAX_SPEAKERS];
} spk;


/*
================
SPK_KindOf

The kind a target_speaker plays as, in Use_Target_Speaker's order
(g_target.c): looped (spawnflags 1 or 2), on its activator (8, or a player
sound '*', which SP_target_speaker makes an activator one), global (4), else
at the speaker. -1 for one that isn't listed: no noise, or on the activator.
================
*/
// A global speaker (4) with random of 0.1 or more also plays on the cgame's
// timer (CG_Speaker), at its own origin: it is broadcast, so always in the
// snapshot. It is listed as global, so s_ambientOneShots doesn't widen those
// sounds. No retail map has one.
static int SPK_KindOf( const char *noise, int spawnflags ) {
	if ( !noise[0] || noise[0] == '*' )
		return -1;
	if ( spawnflags & 3 )
		return SPK_LOOP;
	if ( spawnflags & 8 )
		return -1;
	if ( spawnflags & 4 )
		return SPK_GLOBAL;
	return SPK_ONESHOT;
}


/*
================
SPK_AddEntity

Adds one entity of the lump to the list if it is a target_speaker of a
listed kind. The sound name follows SP_target_speaker in g_target.c, which
adds ".wav" to a noise without it.
================
*/
static void SPK_AddEntity( const char *classname, const char *noise, const vec3_t origin, int spawnflags, float radius ) {
	const int kind = SPK_KindOf( noise, spawnflags );
	spkSpeaker_t *s;

	if ( Q_stricmp( classname, "target_speaker" ) || kind < 0 )
		return;
	if ( spk.num >= SPK_MAX_SPEAKERS )
		return;
	s = &spk.speakers[spk.num++];
	VectorCopy( origin, s->origin );
	s->spawnflags = spawnflags;
	s->kind = (spkKind_t)kind;
	if ( !strstr( noise, ".wav" ) )
		Com_sprintf( s->sound, sizeof( s->sound ), "%s.wav", noise );
	else
		Q_strncpyz( s->sound, noise, sizeof( s->sound ) );
	s->size = SPK_SizeOf( s->sound, radius, &s->sizeFrom );
}


/*
================
SPK_Read

Reads the speakers from the loaded map's entity lump.
================
*/
static void SPK_Read( void ) {
	const char *p = CM_EntityString();
	const char *tok;

	spk.num = 0;
	if ( !p )
		return;
	COM_BeginParseSession( spk.map );
	for ( ;; ) {
		char classname[MAX_QPATH] = "", noise[MAX_QPATH] = "";
		vec3_t origin = { 0.0f, 0.0f, 0.0f };
		int spawnflags = 0;
		float radius = 0.0f;

		tok = COM_Parse( &p );
		if ( tok[0] != '{' )
			break;
		for ( ;; ) {
			char key[MAX_TOKEN_CHARS];
			tok = COM_Parse( &p );
			if ( !tok[0] || tok[0] == '}' )
				break;
			Q_strncpyz( key, tok, sizeof( key ) );
			tok = COM_Parse( &p );
			if ( !Q_stricmp( key, "classname" ) )
				Q_strncpyz( classname, tok, sizeof( classname ) );
			else if ( !Q_stricmp( key, "noise" ) )
				Q_strncpyz( noise, tok, sizeof( noise ) );
			else if ( !Q_stricmp( key, "origin" ) )
				sscanf( tok, "%f %f %f", &origin[0], &origin[1], &origin[2] );
			else if ( !Q_stricmp( key, "spawnflags" ) )
				spawnflags = atoi( tok );
			else if ( !Q_stricmp( key, "radius" ) )
				radius = atof( tok );
		}
		SPK_AddEntity( classname, noise, origin, spawnflags, radius );
		if ( !tok[0] )
			break;
	}
}


int SPK_SetMap( const char *mapname, const char *key ) {
	if ( !mapname )
		mapname = "";
	if ( !key )
		key = "";
	if ( spk.generation && !Q_stricmp( key, spk.key ) )
		return spk.generation;
	Q_strncpyz( spk.map, mapname, sizeof( spk.map ) );
	Q_strncpyz( spk.key, key, sizeof( spk.key ) );
	spk.num = 0;
	if ( spk.map[0] )
		SPK_Read();
	if ( ++spk.generation <= 0 )
		spk.generation = 1;
	return spk.generation;
}


// sound names as the game and the cgame write them: any case, either slash
static qboolean SPK_SameSound( const char *a, const char *b ) {
	for ( ; *a && *b; a++, b++ ) {
		const int ca = ( *a == '\\' ) ? '/' : tolower( (unsigned char)*a );
		const int cb = ( *b == '\\' ) ? '/' : tolower( (unsigned char)*b );
		if ( ca != cb )
			return qfalse;
	}
	return *a == *b;
}


const spkSpeaker_t *SPK_Match( spkKind_t kind, const vec3_t origin, const char *sound ) {
	int i;
	for ( i = 0; i < spk.num; i++ ) {
		const spkSpeaker_t *s = &spk.speakers[i];
		if ( s->kind == kind && fabsf( s->origin[0] - origin[0] ) <= SPK_MATCH_DIST && fabsf( s->origin[1] - origin[1] ) <= SPK_MATCH_DIST
			&& fabsf( s->origin[2] - origin[2] ) <= SPK_MATCH_DIST && SPK_SameSound( s->sound, sound ) )
			return s;
	}
	return NULL;
}


float SPK_SizeOf( const char *sound, float radiusKey, spkSizeFrom_t *from ) {
	int i;
	if ( radiusKey > 0.0f ) {
		*from = SPK_SIZE_KEY;
		return radiusKey;
	}
	for ( i = 0; i < (int)ARRAY_LEN( spk_sizes ); i++ ) {
		if ( SPK_SameSound( spk_sizes[i].sound, sound ) ) {
			*from = SPK_SIZE_TABLE;
			return spk_sizes[i].size;
		}
	}
	*from = SPK_SIZE_NONE;
	return 0.0f;
}


const char *SPK_TableSize( int i, float *size ) {
	if ( i < 0 || i >= (int)ARRAY_LEN( spk_sizes ) )
		return NULL;
	*size = spk_sizes[i].size;
	return spk_sizes[i].sound;
}


qboolean SPK_HasSound( spkKind_t kind, const char *sound ) {
	int i;
	for ( i = 0; i < spk.num; i++ ) {
		if ( spk.speakers[i].kind == kind && SPK_SameSound( spk.speakers[i].sound, sound ) )
			return qtrue;
	}
	return qfalse;
}


const char *SPK_MapName( void ) {
	return spk.map;
}


int SPK_NumSpeakers( spkKind_t kind ) {
	int i, n = 0;
	for ( i = 0; i < spk.num; i++ )
		n += spk.speakers[i].kind == kind;
	return n;
}


const spkSpeaker_t *SPK_Speaker( spkKind_t kind, int i ) {
	int k;
	for ( k = 0; k < spk.num; k++ ) {
		if ( spk.speakers[k].kind == kind && i-- == 0 )
			return &spk.speakers[k];
	}
	return NULL;
}
