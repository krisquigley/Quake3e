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
 * snd_hrtfdata.h -- the HRTF tables file that tools/audio/hrtf_cook.py
 * writes (.hrtf), named by s_hrtfData, for the engine's own renderers
 * (snd_binaural.c, snd_hoa.c). The layout is in tools/audio/README.md:
 * a header, then chunks of id, type, dimensions and little-endian data.
 */

#ifndef SND_HRTFDATA_H
#define SND_HRTFDATA_H

#include "../qcommon/q_shared.h"

// s_hrtfData's default: the tables shipped with the engine (data/hrtf,
// SADIE II D1 at 48 kHz, Apache 2.0; #340), which the build copies into its
// baseq3/hrtf/
#define HD_DEFAULT	"hrtf/sadie2-d1-48k.hrtf"

#define HD_FLOAT	1		// chunk types
#define HD_INT		2

typedef struct {
	byte	*raw;
	int		len;
} hrtfData_t;

// the value of s_hrtfData, which this registers
const char	*HD_Path( void );
// reads the file at path and checks its header; its rate must be rate.
// Returns an error message, or NULL with the file open.
const char	*HD_Open( hrtfData_t *file, const char *path, int rate );
void		HD_Close( hrtfData_t *file );
// the data of the chunk with this id, type and number of dimensions, with
// its dimensions in dims; NULL if the file has no such chunk
const byte	*HD_Chunk( const hrtfData_t *file, const char *id, unsigned type, unsigned ndim, unsigned *dims );
// little-endian values to the host's, on any host
void		HD_CopyFloats( float *dst, const byte *src, int count );
void		HD_CopyInts( int *dst, const byte *src, int count );

#endif
