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
 * snd_sp_speakers.c -- the map's looping speakers (game side, #92)
 * (see snd_sp_speakers.h)
 */

#include "snd_sp_speakers.h"
#include "../qcommon/qcommon.h"
#include "../qcommon/cm_public.h"

static struct {
	char			map[MAX_QPATH];		// the map the list is for; "" for none
	char			key[MAX_QPATH + 16];	// the level's key (SPK_SetMap)
	int				generation;
	int				num;
	spkSpeaker_t	speakers[SPK_MAX_SPEAKERS];
} spk;


/*
================
SPK_AddEntity

Adds one entity of the lump to the list if it is a looping target_speaker:
looped on or off (spawnflags 1 or 2), with a noise that is not a player
sound ('*', which the game plays on the activator). The sound name follows
SP_target_speaker in g_target.c, which adds ".wav" to a noise without it.
================
*/
static void SPK_AddEntity( const char *classname, const char *noise, const vec3_t origin, int spawnflags ) {
	spkSpeaker_t *s;

	if ( Q_stricmp( classname, "target_speaker" ) || !( spawnflags & 3 ) || !noise[0] || noise[0] == '*' )
		return;
	if ( spk.num >= SPK_MAX_SPEAKERS )
		return;
	s = &spk.speakers[spk.num++];
	VectorCopy( origin, s->origin );
	s->spawnflags = spawnflags;
	if ( !strstr( noise, ".wav" ) )
		Com_sprintf( s->sound, sizeof( s->sound ), "%s.wav", noise );
	else
		Q_strncpyz( s->sound, noise, sizeof( s->sound ) );
}


/*
================
SPK_Read

Reads the looping speakers from the loaded map's entity lump.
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
		}
		SPK_AddEntity( classname, noise, origin, spawnflags );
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


qboolean SPK_Match( const vec3_t origin, const char *sound ) {
	int i;
	for ( i = 0; i < spk.num; i++ ) {
		const spkSpeaker_t *s = &spk.speakers[i];
		if ( fabsf( s->origin[0] - origin[0] ) <= SPK_MATCH_DIST && fabsf( s->origin[1] - origin[1] ) <= SPK_MATCH_DIST
			&& fabsf( s->origin[2] - origin[2] ) <= SPK_MATCH_DIST && SPK_SameSound( s->sound, sound ) )
			return qtrue;
	}
	return qfalse;
}


const char *SPK_MapName( void ) {
	return spk.map;
}


int SPK_NumSpeakers( void ) {
	return spk.num;
}


const spkSpeaker_t *SPK_Speaker( int i ) {
	return ( i >= 0 && i < spk.num ) ? &spk.speakers[i] : NULL;
}
