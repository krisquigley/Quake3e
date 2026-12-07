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
 * snd_emitter.c -- sound test emitters placed in a level (#387)
 *
 * s_emitter places stationary sound sources where the listener stands, or
 * where the view points, and switches them on and off, to listen to the
 * spatial audio from different places: occlusion, pathing, reflections,
 * height. The default is the machine gun firing, its four fire sounds in
 * turn every 100 ms, the weapon's rate.
 *
 * Client side only, with any game module: the emitters play through the
 * same calls as the cgame's sounds (S_StartSound with a fixed origin, or
 * S_AddLoopingSound each frame where the cgame adds its own), so both
 * mixers play them, the spatial backend with all of its per-source
 * processing. A loop is an entity's loop, a point source:
 * the spatial backend takes S_AddRealLoopingSound's loops for the map's
 * speakers and plays them wide (s_ambientRadius). The base mixer merges
 * entity loops of one sound into one, as it does the game's.
 *
 * Emitter n (1 to 16) plays as entity ENTITYNUM_MAX_NORMAL - n (1021 down
 * to 1006): each is its own source to the backends, which key their voice
 * limits, voice stealing and loops by entity. The game allocates entities
 * from the bottom and seldom gets near these; one that does would share its
 * loop with the emitter.
 *
 * The timing is the client's real time, so the emitters keep firing in a
 * demo. A new gamestate (map change) or a disconnect clears them; a sound
 * restart keeps them and registers their sounds again (s_backend can be
 * switched with the same emitters playing).
 */

#include "client.h"

#define MAX_SOUND_EMITTERS		16
#define EMITTER_VARIANTS		4
#define EMITTER_DEFAULT_SOUND	"machinegun"
#define EMITTER_DEFAULT_MS		100		// the machine gun's rate (bg_pmove.c)
#define EMITTER_MIN_MS			20		// the backends drop restarts closer than this
#define EMITTER_AIM_RANGE		8192.0f
#define EMITTER_AIM_PULLBACK	4.0f	// off the surface hit, so the source isn't in the wall

#define EMITTER_ENTITY( n )		( ENTITYNUM_MAX_NORMAL - ( n ) )

typedef struct {
	qboolean	used;
	qboolean	on;
	vec3_t		origin;
	int			interval;				// ms between starts; 0 loops
	char		sound[MAX_QPATH];		// as given, or EMITTER_DEFAULT_SOUND
	sfxHandle_t	sfx[EMITTER_VARIANTS];
	int			numSfx;
	int			next;					// cls.realtime of the next start
	int			shot;					// starts so far, picks the variant
} soundEmitter_t;

static soundEmitter_t	se_emitters[MAX_SOUND_EMITTERS];
static qboolean			se_stale;		// sound restarted: handles to register again
static qboolean			se_haveListener;
static vec3_t			se_head, se_forward;

static const char *const se_machinegun[EMITTER_VARIANTS] = {
	"sound/weapons/machinegun/machgf1b.wav",
	"sound/weapons/machinegun/machgf2b.wav",
	"sound/weapons/machinegun/machgf3b.wav",
	"sound/weapons/machinegun/machgf4b.wav",
};


/*
=================
SE_Register

The emitter's sounds' handles; qfalse if none could be loaded. Handle 0 is
no sound to both mixers (a missing file), so a loop could never play it.
=================
*/
static qboolean SE_Register( soundEmitter_t *e ) {
	sfxHandle_t h;
	int i;

	e->numSfx = 0;
	if ( !Q_stricmp( e->sound, EMITTER_DEFAULT_SOUND ) ) {
		for ( i = 0; i < EMITTER_VARIANTS; i++ ) {
			h = S_RegisterSound( se_machinegun[i], qfalse );
			if ( h )
				e->sfx[e->numSfx++] = h;
		}
	} else {
		h = S_RegisterSound( e->sound, qfalse );
		if ( h )
			e->sfx[e->numSfx++] = h;
	}
	return e->numSfx > 0;
}


static void SE_Stop( int n ) {
	soundEmitter_t *e = &se_emitters[n - 1];
	if ( e->used && e->on && e->interval <= 0 )
		S_StopLoopingSound( EMITTER_ENTITY( n ) );
}


static void SE_SetOn( int n, qboolean on ) {
	soundEmitter_t *e = &se_emitters[n - 1];
	if ( !e->used || e->on == on )
		return;
	if ( !on )
		SE_Stop( n );
	e->on = on;
	e->next = cls.realtime;		// fires at once when switched on
}


static void SE_Print( int n ) {
	const soundEmitter_t *e = &se_emitters[n - 1];
	if ( e->interval > 0 )
		Com_Printf( "emitter %i (entity %i) %s: %s every %i ms at (%.0f %.0f %.0f)\n", n, EMITTER_ENTITY( n ),
			e->on ? "on" : "off", e->sound, e->interval, e->origin[0], e->origin[1], e->origin[2] );
	else
		Com_Printf( "emitter %i (entity %i) %s: %s looped at (%.0f %.0f %.0f)\n", n, EMITTER_ENTITY( n ),
			e->on ? "on" : "off", e->sound, e->origin[0], e->origin[1], e->origin[2] );
}


/*
=================
SE_Add

The new emitter's number, or 0 if none was added.
=================
*/
static int SE_Add( const vec3_t origin, const char *sound, int interval, qboolean on ) {
	soundEmitter_t *e;
	int n;

	for ( n = 1; n <= MAX_SOUND_EMITTERS; n++ ) {
		if ( !se_emitters[n - 1].used )
			break;
	}
	if ( n > MAX_SOUND_EMITTERS ) {
		Com_Printf( "s_emitter: all %i emitters are in use\n", MAX_SOUND_EMITTERS );
		return 0;
	}

	e = &se_emitters[n - 1];
	Com_Memset( e, 0, sizeof( *e ) );
	Q_strncpyz( e->sound, sound, sizeof( e->sound ) );
	if ( !SE_Register( e ) ) {
		Com_Printf( "s_emitter: couldn't load %s\n", sound );
		return 0;
	}
	if ( interval < 0 )
		interval = 0;
	else if ( interval > 0 && interval < EMITTER_MIN_MS )
		interval = EMITTER_MIN_MS;
	VectorCopy( origin, e->origin );
	e->interval = interval;
	e->used = qtrue;
	e->on = on;
	e->next = cls.realtime;
	return n;
}


static void SE_Remove( int n ) {
	SE_Stop( n );
	Com_Memset( &se_emitters[n - 1], 0, sizeof( se_emitters[0] ) );
}


static void SE_RemoveAll( void ) {
	int n;
	for ( n = 1; n <= MAX_SOUND_EMITTERS; n++ ) {
		if ( se_emitters[n - 1].used )
			SE_Remove( n );
	}
}


/*
=================
S_Emitter_Clear

A new gamestate or a disconnect (CL_ClearState): the emitters belong to the
level they were placed in.
=================
*/
void S_Emitter_Clear( void ) {
	SE_RemoveAll();
	se_haveListener = qfalse;
	se_stale = qfalse;
}


/*
=================
S_Emitter_SoundShutdown

The sound system is going down (snd_restart, s_backend): its handles go with
it, so the next frame registers the emitters' sounds again.
=================
*/
void S_Emitter_SoundShutdown( void ) {
	se_stale = qtrue;
}


// after a sound restart, the emitters' sounds registered again
static void SE_Refresh( void ) {
	soundEmitter_t *e;
	int n;

	if ( !se_stale )
		return;
	se_stale = qfalse;
	for ( n = 1; n <= MAX_SOUND_EMITTERS; n++ ) {
		e = &se_emitters[n - 1];
		if ( e->used && !SE_Register( e ) ) {
			Com_Printf( "s_emitter: couldn't load %s again, emitter %i removed\n", e->sound, n );
			Com_Memset( e, 0, sizeof( *e ) );
		}
	}
}


/*
=================
S_Emitter_Respatialize

From S_Respatialize, which the cgame calls at the end of its frame, after
it has cleared the entities' loops and added its own: where the view is,
for placing emitters, and the loops, added as the cgame's are. The spatial
backend takes the loops into its snapshot in S_Respatialize, so a loop
added after it (in S_Update) would be cleared before it was ever played.
=================
*/
void S_Emitter_Respatialize( const vec3_t head, vec3_t axis[3] ) {
	const soundEmitter_t *e;
	int n;

	VectorCopy( head, se_head );
	VectorCopy( axis[0], se_forward );
	se_haveListener = qtrue;

	if ( cls.state != CA_ACTIVE )
		return;
	SE_Refresh();
	for ( n = 1; n <= MAX_SOUND_EMITTERS; n++ ) {
		e = &se_emitters[n - 1];
		if ( e->used && e->on && e->interval <= 0 )
			S_AddLoopingSound( EMITTER_ENTITY( n ), e->origin, vec3_origin, e->sfx[0] );
	}
}


/*
=================
S_Emitter_Frame

From S_Update, each client frame: starts the one-shots that are due.
=================
*/
void S_Emitter_Frame( void ) {
	soundEmitter_t *e;
	int n;

	if ( cls.state != CA_ACTIVE )
		return;
	SE_Refresh();
	for ( n = 1; n <= MAX_SOUND_EMITTERS; n++ ) {
		e = &se_emitters[n - 1];
		if ( !e->used || !e->on || e->interval <= 0 || cls.realtime - e->next < 0 )
			continue;
		S_StartSound( e->origin, EMITTER_ENTITY( n ), CHAN_WEAPON, e->sfx[e->shot % e->numSfx] );
		e->shot++;
		e->next += e->interval;
		if ( cls.realtime - e->next >= 0 )		// fell behind (a hitch, a pause): no catching up
			e->next = cls.realtime + e->interval;
	}
}


static qboolean SE_IsNumber( const char *s ) {
	if ( !*s )
		return qfalse;
	for ( ; *s; s++ ) {
		if ( *s < '0' || *s > '9' )
			return qfalse;
	}
	return qtrue;
}


// the emitter numbered by the argument, or 0 with a message
static int SE_Number( const char *arg ) {
	const int n = SE_IsNumber( arg ) ? atoi( arg ) : 0;
	if ( n < 1 || n > MAX_SOUND_EMITTERS || !se_emitters[n - 1].used ) {
		Com_Printf( "s_emitter: no emitter %s\n", arg );
		return 0;
	}
	return n;
}


static qboolean SE_InLevel( void ) {
	if ( cls.state != CA_ACTIVE || !se_haveListener ) {
		Com_Printf( "s_emitter: no level is playing\n" );
		return qfalse;
	}
	return qtrue;
}


static void SE_Add_f( void ) {
	vec3_t origin;
	const char *sound = EMITTER_DEFAULT_SOUND;
	int interval = EMITTER_DEFAULT_MS;
	int arg = 2, n;

	if ( !SE_InLevel() )
		return;

	VectorCopy( se_head, origin );
	if ( !Q_stricmp( Cmd_Argv( arg ), "aim" ) ) {
		trace_t tr;
		vec3_t end;
		arg++;
		VectorMA( se_head, EMITTER_AIM_RANGE, se_forward, end );
		CM_BoxTrace( &tr, se_head, end, vec3_origin, vec3_origin, 0, MASK_SOLID, qfalse );
		if ( tr.fraction >= 1.0f || tr.startsolid ) {
			Com_Printf( "s_emitter: the view hits nothing within %.0f units\n", EMITTER_AIM_RANGE );
			return;
		}
		VectorMA( tr.endpos, EMITTER_AIM_PULLBACK, tr.plane.normal, origin );
	}
	if ( arg < Cmd_Argc() && !SE_IsNumber( Cmd_Argv( arg ) ) )
		sound = Cmd_Argv( arg++ );
	if ( arg < Cmd_Argc() )
		interval = atoi( Cmd_Argv( arg ) );

	n = SE_Add( origin, sound, interval, qtrue );
	if ( n )
		SE_Print( n );
}


// on, off or toggle (state -1) for one emitter or all
static void SE_Switch_f( int state ) {
	const char *arg = Cmd_Argv( 2 );
	int n;

	if ( !Q_stricmp( arg, "all" ) ) {
		if ( state < 0 ) {		// all off if any is on, otherwise all on
			state = 1;
			for ( n = 0; n < MAX_SOUND_EMITTERS; n++ ) {
				if ( se_emitters[n].used && se_emitters[n].on )
					state = 0;
			}
		}
		for ( n = 1; n <= MAX_SOUND_EMITTERS; n++ )
			SE_SetOn( n, state );
		Com_Printf( "s_emitter: all %s\n", state ? "on" : "off" );
		return;
	}
	n = SE_Number( arg );
	if ( !n )
		return;
	SE_SetOn( n, state < 0 ? !se_emitters[n - 1].on : state );
	SE_Print( n );
}


// the file a set is kept in, beside the level's pathing bake; NULL with a message
static const char *SE_SetPath( const char *name ) {
	char map[MAX_QPATH];
	const char *c;

	if ( !name[0] ) {
		Com_Printf( "s_emitter: a set needs a name\n" );
		return NULL;
	}
	for ( c = name; *c; c++ ) {
		if ( !( ( *c >= 'a' && *c <= 'z' ) || ( *c >= 'A' && *c <= 'Z' ) || ( *c >= '0' && *c <= '9' ) || *c == '_' || *c == '-' ) ) {
			Com_Printf( "s_emitter: a set's name is letters, digits, _ and -\n" );
			return NULL;
		}
	}
	if ( !cl.mapname[0] ) {
		Com_Printf( "s_emitter: no level is loaded\n" );
		return NULL;
	}
	COM_StripExtension( COM_SkipPath( cl.mapname ), map, sizeof( map ) );
	return va( "spatial/%s.%s.emitters", map, name );
}


static void SE_Save_f( void ) {
	char buf[MAX_SOUND_EMITTERS * ( MAX_QPATH + 96 ) + 256];
	const char *path = SE_SetPath( Cmd_Argv( 2 ) );
	int n, len, count = 0;

	if ( !path )
		return;
	len = Com_sprintf( buf, sizeof( buf ), "// s_emitter set for %s: x y z interval_ms on sound\n", cl.mapname );
	for ( n = 1; n <= MAX_SOUND_EMITTERS; n++ ) {
		const soundEmitter_t *e = &se_emitters[n - 1];
		if ( !e->used )
			continue;
		len += Com_sprintf( buf + len, sizeof( buf ) - len, "%.2f %.2f %.2f %i %i %s\n",
			e->origin[0], e->origin[1], e->origin[2], e->interval, e->on ? 1 : 0, e->sound );
		count++;
	}
	FS_WriteFile( path, buf, len );
	Com_Printf( "s_emitter: %i emitters saved to %s\n", count, path );
}


static void SE_Load_f( void ) {
	const char *path, *line;
	char sound[MAX_QPATH];
	vec3_t origin;
	void *data;
	int interval, on, n, count = 0;

	if ( !SE_InLevel() )
		return;
	path = SE_SetPath( Cmd_Argv( 2 ) );
	if ( !path )
		return;
	if ( FS_ReadFile( path, &data ) < 0 || !data ) {
		Com_Printf( "s_emitter: no set %s\n", path );
		return;
	}

	SE_RemoveAll();
	for ( line = data; line && *line; line = strchr( line, '\n' ), line = line ? line + 1 : NULL ) {
		if ( line[0] == '/' || line[0] == '\n' || line[0] == '\r' )
			continue;
		if ( sscanf( line, "%f %f %f %i %i %63s", &origin[0], &origin[1], &origin[2], &interval, &on, sound ) != 6 )
			continue;
		n = SE_Add( origin, sound, interval, on != 0 );
		if ( n ) {
			SE_Print( n );
			count++;
		}
	}
	FS_FreeFile( data );
	Com_Printf( "s_emitter: %i emitters loaded from %s\n", count, path );
}


static void SE_Usage( void ) {
	Com_Printf( "usage:\n"
		"  s_emitter add [aim] [sound] [interval_ms]  where you stand, or where the view hits with aim;\n"
		"                                             default the machine gun every 100 ms, 0 loops\n"
		"  s_emitter toggle|on|off <n|all>\n"
		"  s_emitter remove <n>\n"
		"  s_emitter clear\n"
		"  s_emitter list\n"
		"  s_emitter save|load <name>                 a set per map, in spatial/<map>.<name>.emitters\n" );
}


/*
=================
S_Emitter_f

s_emitter <add|toggle|on|off|remove|clear|list|save|load> ...
=================
*/
void S_Emitter_f( void ) {
	const char *cmd = Cmd_Argv( 1 );
	int n, count;

	if ( !Q_stricmp( cmd, "add" ) ) {
		SE_Add_f();
	} else if ( !Q_stricmp( cmd, "toggle" ) ) {
		SE_Switch_f( -1 );
	} else if ( !Q_stricmp( cmd, "on" ) ) {
		SE_Switch_f( 1 );
	} else if ( !Q_stricmp( cmd, "off" ) ) {
		SE_Switch_f( 0 );
	} else if ( !Q_stricmp( cmd, "remove" ) ) {
		n = SE_Number( Cmd_Argv( 2 ) );
		if ( n ) {
			SE_Remove( n );
			Com_Printf( "s_emitter: emitter %i removed\n", n );
		}
	} else if ( !Q_stricmp( cmd, "clear" ) ) {
		SE_RemoveAll();
		Com_Printf( "s_emitter: all removed\n" );
	} else if ( !Q_stricmp( cmd, "list" ) ) {
		for ( n = 1, count = 0; n <= MAX_SOUND_EMITTERS; n++ ) {
			if ( se_emitters[n - 1].used ) {
				SE_Print( n );
				count++;
			}
		}
		Com_Printf( "%i emitters\n", count );
	} else if ( !Q_stricmp( cmd, "save" ) ) {
		SE_Save_f();
	} else if ( !Q_stricmp( cmd, "load" ) ) {
		SE_Load_f();
	} else {
		SE_Usage();
	}
}
