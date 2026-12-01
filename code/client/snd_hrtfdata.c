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
	cvar_t *data = Cvar_Get( "s_hrtfData", "", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( data, "Spatial backend: HRTF tables for s_hrtfRenderer voice and hoa5, written by tools/audio/hrtf_cook.py "
		"from a SOFA file (<in.sofa> <out.hrtf>): a full path, or a path in the game's file system. Requires snd_restart." );
	return data->string;
}


/*
================
HD_ReadFile

An absolute path is read from disk; anything else through the game's file
system (home path, base path or a pk3). Returns a malloc'd buffer.
================
*/
static byte *HD_ReadFile( const char *path, int *len ) {
	byte *buf = NULL;
	*len = 0;
	if ( path[0] == '/' || path[0] == '\\' || ( path[0] && path[1] == ':' ) ) {
		FILE *f = Sys_FOpen( path, "rb" );
		long size;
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
	} else {
		void *data;
		const int size = FS_ReadFile( path, &data );
		if ( size > 0 ) {
			buf = malloc( size );
			if ( buf ) {
				Com_Memcpy( buf, data, size );
				*len = size;
			}
		}
		if ( data )
			FS_FreeFile( data );
	}
	if ( !*len ) {
		free( buf );
		return NULL;
	}
	return buf;
}


static unsigned HD_U32( const byte *p ) {
	return (unsigned)p[0] | ( (unsigned)p[1] << 8 ) | ( (unsigned)p[2] << 16 ) | ( (unsigned)p[3] << 24 );
}


const char *HD_Open( hrtfData_t *file, const char *path, int rate ) {
	int fileRate;

	file->raw = HD_ReadFile( path, &file->len );
	if ( !file->raw )
		return "couldn't read it";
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
