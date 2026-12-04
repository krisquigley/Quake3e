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
 * snd_hrtfdata.c -- reading the HRTF tables file (see snd_hrtfdata.h)
 */

#include "snd_hrtfdata.h"
#include "../qcommon/qcommon.h"

#define HD_VERSION	1


const char *HD_Path( void ) {
	cvar_t *data = Cvar_Get( "s_hrtfData", HD_DEFAULT, CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( data, "Spatial backend: HRTF tables for s_hrtfRenderer voice and hoa5, the reflections' decoders and wide sources: "
		"a full path, or a path in the game's file system, also looked for under baseq3/ beside the engine's binary. "
		"The default (hrtf/sadie2-d1-48k.hrtf) is SADIE II's D1 at 48 kHz, which the build installs (data/hrtf, Apache 2.0). "
		"Cook others with tools/audio/hrtf_cook.py <in.sofa> <out.hrtf>; empty, there are none, and voice and hoa5 can't start. Requires snd_restart." );
	return data->string;
}


// the folder of the engine's binary: on macOS the one Sys_SetBinaryPath
// found (Contents/MacOS in a bundle), since Sys_Pwd is the working directory
static const char *HD_BinaryDir( void ) {
#ifdef __APPLE__
	return Sys_DefaultAppPath();
#else
	return Sys_Pwd();
#endif
}


static qboolean HD_Absolute( const char *path ) {
	return path[0] == '/' || path[0] == '\\' || ( path[0] && path[1] == ':' );
}


static byte *HD_ReadDisk( const char *path, int *len ) {
	byte *buf = NULL;
	FILE *f = Sys_FOpen( path, "rb" );
	long size;
	*len = 0;
	if ( !f )
		return NULL;
	fseek( f, 0, SEEK_END );
	size = ftell( f );
	fseek( f, 0, SEEK_SET );
	if ( size > 0 && size < 0x40000000 ) {
		buf = malloc( size );
		if ( buf && fread( buf, 1, size, f ) == (size_t)size )
			*len = (int)size;
	}
	fclose( f );
	if ( !*len ) {
		free( buf );
		return NULL;
	}
	return buf;
}


// a relative path safe to look for beside the binary
static qboolean HD_Local( const char *path ) {
	return !strstr( path, ".." ) && !strstr( path, "::" );
}


static byte *HD_ReadBeside( const char *path, int *len ) {
	*len = 0;
	if ( !HD_Local( path ) )
		return NULL;
	return HD_ReadDisk( va( "%s%c%s%c%s", HD_BinaryDir(), PATH_SEP, BASEGAME, PATH_SEP, path ), len );
}


// through the game's file system into a malloc'd buffer, not the hunk: the
// tables are ~10 MB, read several times per sound start
static byte *HD_ReadGameFile( const char *path, int *len ) {
	fileHandle_t f;
	byte *buf;
	const int size = FS_FOpenFileRead( path, &f, qtrue );
	*len = 0;
	if ( f == FS_INVALID_HANDLE )
		return NULL;
	buf = ( size > 0 && size < 0x40000000 ) ? malloc( size ) : NULL;
	if ( buf && FS_Read( buf, size, f ) == size )
		*len = size;
	FS_FCloseFile( f );
	if ( !*len ) {
		free( buf );
		return NULL;
	}
	return buf;
}


/*
================
HD_ReadFile

An absolute path is read from disk. A relative one is read through the
game's file system (home path, base path or a pk3) and from baseq3/ beside
the engine's binary, where the build puts the shipped tables; the base path
can be a game install of its own (fs_basepath), without them. The default
(HD_DEFAULT) is looked for beside the binary first, so a pk3 can't stand in
for the shipped tables; any other path, in the game's file system first.
Returns a malloc'd buffer.
================
*/
static byte *HD_ReadFile( const char *path, int *len ) {
	byte *buf;
	*len = 0;
	if ( HD_Absolute( path ) )
		return HD_ReadDisk( path, len );
	if ( !Q_stricmp( path, HD_DEFAULT ) && ( buf = HD_ReadBeside( path, len ) ) != NULL )
		return buf;
	if ( ( buf = HD_ReadGameFile( path, len ) ) != NULL )
		return buf;
	return HD_ReadBeside( path, len );
}


static unsigned HD_U32( const byte *p ) {
	return (unsigned)p[0] | ( (unsigned)p[1] << 8 ) | ( (unsigned)p[2] << 16 ) | ( (unsigned)p[3] << 24 );
}


const char *HD_Open( hrtfData_t *file, const char *path, int rate ) {
	int fileRate;

	file->raw = HD_ReadFile( path, &file->len );
	if ( !file->raw && ( HD_Absolute( path ) || !HD_Local( path ) ) )
		return HD_Absolute( path ) ? "couldn't read it" : "couldn't read it in the game's folders";
	if ( !file->raw )
		return va( "couldn't read it (the game's folders and %s%c%s)", HD_BinaryDir(), PATH_SEP, BASEGAME );
	if ( file->len < 16 || memcmp( file->raw, "Q3HT", 4 ) ) {
		HD_Close( file );
		return "not an HRTF tables file (tools/audio/hrtf_cook.py <in.sofa> <out.hrtf>)";
	}
	if ( HD_U32( file->raw + 4 ) != HD_VERSION ) {
		const unsigned version = HD_U32( file->raw + 4 );
		HD_Close( file );
		return va( "version %u, expected %i", version, HD_VERSION );
	}
	fileRate = (int)HD_U32( file->raw + 8 );
	if ( fileRate != rate ) {
		HD_Close( file );
		return va( "cooked at %i Hz, the output is %i Hz; cook it from a set at %i Hz", fileRate, rate, rate );
	}
	return NULL;
}


void HD_Close( hrtfData_t *file ) {
	free( file->raw );
	file->raw = NULL;
	file->len = 0;
}


const byte *HD_Chunk( const hrtfData_t *file, const char *id, unsigned type, unsigned ndim, unsigned *dims ) {
	const byte *raw = file->raw;
	const int len = file->len;
	const unsigned count = HD_U32( raw + 12 );
	int at = 16;
	unsigned c, i;
	for ( c = 0; c < count && at + 16 <= len; c++ ) {
		const unsigned size = HD_U32( raw + at + 4 );
		const unsigned ctype = HD_U32( raw + at + 8 ), cdim = HD_U32( raw + at + 12 );
		const int end = at + 8 + (int)size;
		if ( size % 4 || size > (unsigned)len || end > len )
			return NULL;
		if ( !memcmp( raw + at, id, 4 ) && ctype == type && cdim == ndim && at + 16 + 4 * (int)ndim <= end ) {
			unsigned long long bytes = 4;
			for ( i = 0; i < ndim; i++ ) {
				dims[i] = HD_U32( raw + at + 16 + 4 * i );
				bytes *= dims[i];
			}
			if ( at + 16 + 4 * (unsigned long long)ndim + bytes > (unsigned long long)end )
				return NULL;
			return raw + at + 16 + 4 * ndim;
		}
		at = end;
	}
	return NULL;
}


void HD_CopyFloats( float *dst, const byte *src, int count ) {
	union { unsigned u; float f; } v;
	int i;
	for ( i = 0; i < count; i++ ) {
		v.u = HD_U32( src + 4 * i );
		dst[i] = v.f;
	}
}


void HD_CopyInts( int *dst, const byte *src, int count ) {
	int i;
	for ( i = 0; i < count; i++ )
		dst[i] = (int)HD_U32( src + 4 * i );
}
