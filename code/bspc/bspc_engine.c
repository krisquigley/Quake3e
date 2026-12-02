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
===========================================================================
*/
/*
Quake3e (#143): the engine functions that the engine's botlib and collision
code call, for bspc, which links those files without the rest of the engine.
Upstream bspc carried its own old copies of botlib and qcommon; this fork
compiles the engine's, and these stand in for qcommon/common.c, q_shared.c,
q_math.c and the platform layer. Where a function's result reaches the AAS
(Q_atof, Com_Split), it is the engine's own code.

This is an engine-side translation unit: it includes q_shared.h, not bspc's
headers.
*/

#include "qcommon/q_shared.h"
#include "botlib/l_script.h"
#include "botlib/l_precomp.h"
#include "botlib/aasfile.h"
#include "botlib/botlib.h"
#include "botlib/be_aas.h"
#include "botlib/be_aas_def.h"
#include <sys/stat.h>

// aas_t as the engine's botlib files lay it out; bspc's side (aas_world.h)
// must agree, since both use the one aasworld (checked in bspc.c's main)
const size_t bspc_engine_aas_size = sizeof( aas_t );

// cm_load.c: temporary memory for the node visit marks
void *Hunk_AllocateTempMemory( size_t size ) {
	void *buf = malloc( size );
	if ( !buf ) {
		Com_Error( ERR_FATAL, "Hunk_AllocateTempMemory: failed on %i", (int)size );
	}
	return buf;
}

void Hunk_FreeTempMemory( void *buf ) {
	free( buf );
}

// unzip.c
void *S_Malloc( size_t size ) {
	void *buf = malloc( size );
	if ( !buf ) {
		Com_Error( ERR_FATAL, "S_Malloc: failed on %i", (int)size );
	}
	return buf;
}

// l_script.c, unzip.c: as code/unix/unix_shared.c
FILE *Sys_FOpen( const char *ospath, const char *mode ) {
	struct stat buf;

	if ( stat( ospath, &buf ) == 0 && S_ISDIR( buf.st_mode ) )
		return NULL;
	return fopen( ospath, mode );
}

// l_precomp.c, l_script.c (q_shared.h maps it to vsnprintf, but bspc's own
// translation units don't see q_shared.h)
#undef Q_vsnprintf
int Q_vsnprintf( char *str, size_t size, const char *format, va_list ap ) {
	return vsnprintf( str, size, format, ap );
}

// l_struct.c, l_precomp.c: as q_shared.c
int QDECL Com_sprintf( char *dest, int size, const char *fmt, ... ) {
	int len;
	va_list argptr;
	char bigbuffer[32000];

	if ( !dest ) {
		Com_Error( ERR_FATAL, "Com_sprintf: NULL dest" );
		return 0;
	}
	va_start( argptr, fmt );
	len = vsprintf( bigbuffer, fmt, argptr );
	va_end( argptr );
	if ( len >= (int)sizeof( bigbuffer ) || len < 0 ) {
		Com_Error( ERR_FATAL, "Com_sprintf: overflowed bigbuffer" );
		return 0;
	}
	if ( len >= size ) {
		Com_Printf( S_COLOR_YELLOW "Com_sprintf: overflow of %i in %i\n", len, size );
		len = size - 1;
	}
	memcpy( dest, bigbuffer, len );
	dest[len] = '\0';
	return len;
}

// l_precomp.c: as q_shared.c
void Q_strcat( char *dest, int size, const char *src ) {
	int l1 = strlen( dest );
	if ( l1 >= size ) {
		Com_Error( ERR_FATAL, "Q_strcat: already overflowed" );
	}
	Q_strncpyz( dest + l1, src, size - l1 );
}

// be_aas_bspq3.c: as q_math.c (static there)
static int Q_isfinite( float f ) {
	floatint_t fi;
	fi.f = f;

	if ( fi.u == 0xFF800000 || fi.u == 0x7F800000 )
		return 0; // -INF or +INF

	fi.u = 0x7F800000 - ( fi.u & 0x7FFFFFFF );
	if ( (int)( fi.u >> 31 ) )
		return 0; // -NAN or +NAN

	return 1;
}

float Q_atof( const char *str ) {
	float f = atof( str );
	if ( !Q_isfinite( f ) )
		return 0.0f;
	return f;
}

// be_aas_bspq3.c: as q_shared.c
int Com_Split( char *in, char **out, int outsz, int delim ) {
	int c;
	char **o = out, **end = out + outsz;
	// skip leading spaces
	if ( delim >= ' ' ) {
		while ( ( c = *in ) != '\0' && c <= ' ' )
			in++;
	}
	*out = in; out++;
	while ( out < end ) {
		while ( ( c = *in ) != '\0' && c != delim )
			in++;
		*in = '\0';
		if ( !c ) {
			// don't count last null value
			if ( out[-1][0] == '\0' )
				out--;
			break;
		}
		in++;
		// skip leading spaces
		if ( delim >= ' ' ) {
			while ( ( c = *in ) != '\0' && c <= ' ' )
				in++;
		}
		*out = in; out++;
	}
	// sanitize last value
	while ( ( c = *in ) != '\0' && c != delim )
		in++;
	*in = '\0';
	c = out - o;
	// set remaining out pointers
	while ( out < end ) {
		*out = in; out++;
	}
	return c;
}

// aas_map.c rotates func_rotating brushes with these; the engine's
// cm_trace.c keeps its copies static. As upstream bspc's cm_trace.c.
void RotatePoint( vec3_t point, /*const*/ vec3_t matrix[3] ) {
	vec3_t tvec;

	VectorCopy( point, tvec );
	point[0] = DotProduct( matrix[0], tvec );
	point[1] = DotProduct( matrix[1], tvec );
	point[2] = DotProduct( matrix[2], tvec );
}

void CreateRotationMatrix( const vec3_t angles, vec3_t matrix[3] ) {
	AngleVectors( angles, matrix[0], matrix[1], matrix[2] );
	VectorInverse( matrix[1] );
}
