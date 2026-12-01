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
 * snd_hoa.c -- the order-5 Ambisonics renderer of direct sounds ("hoa5", #10)
 *
 * Every voice adds its mono block into its bus's 36 channels, weighted by
 * the real spherical harmonics of its direction in the listener's frame
 * (snd_sh.c: ACN, N3D). The weights move linearly from the block's start
 * direction to its end direction, reaching the end at the last sample, as
 * the voice renderer's crossfade does. Once per block the bus goes through
 * the order-5 binaural decoder of the tables file (DEC5, from
 * tools/audio/hrtf_magls.py: least squares below 1.5 kHz, MagLS above):
 * each ear is the sum over channels of the channel through that channel's
 * FIR (snd_fir.c). The decoder comes out DLAT samples late (8 by default),
 * as late as the voice renderer's delay kernel makes it.
 *
 * Per voice and sample the cost is 36 multiply-adds; the decode costs the
 * same for any number of voices. Needs no other library.
 */

#include "snd_renderer.h"
#include "snd_hrtfdata.h"
#include "snd_fir.h"
#include "snd_sh.h"
#include "../qcommon/qcommon.h"

#define HOA_ORDER		5
#define HOA_CHANNELS	SND_SH_CHANNELS( HOA_ORDER )
#define HOA_MAX_TAPS	1024
#define HOA_MAX_BLOCK	1024

typedef struct {
	float		*sig[HOA_CHANNELS];	// [taps - 1 + block]: history, then this block's sum of voices
	float		*tmp;				// [block]
	qboolean	fed;				// a voice added to this block
	int			ringing;			// output frames that earlier blocks still owe
} hoaBus_t;

typedef struct {
	hoaBus_t	*bus;
	qboolean	primed;				// dir and g hold the last block's end
	vec3_t		dir;
	float		g[HOA_CHANNELS];	// weights at dir
} hoaVoice_t;

static struct {
	int			rate, block, taps, latency;
	float		*dec;				// [HOA_CHANNELS][2][taps]
	char		desc[256];
} hoa;


static const char *HOA_Load( const char *path, int rate ) {
	unsigned dd[3], dl[1];
	const byte *dec, *lat;
	hrtfData_t file;
	const char *error;

	error = HD_Open( &file, path, rate );
	if ( error )
		return error;
	dec = HD_Chunk( &file, "DEC5", HD_FLOAT, 3, dd );
	lat = HD_Chunk( &file, "DLAT", HD_INT, 1, dl );
	if ( !dec || !lat ) {
		HD_Close( &file );
		return "no order-5 decoder (DEC5, DLAT); cook the file again with tools/audio/hrtf_cook.py";
	}
	if ( dd[0] != HOA_CHANNELS || dd[1] != 2 || dd[2] < 1 || dd[2] > HOA_MAX_TAPS || dl[0] != 1 ) {
		HD_Close( &file );
		return "misshapen decoder chunks";
	}
	hoa.taps = (int)dd[2];
	hoa.dec = malloc( sizeof( float ) * HOA_CHANNELS * 2 * hoa.taps );
	if ( !hoa.dec ) {
		HD_Close( &file );
		return "out of memory";
	}
	HD_CopyFloats( hoa.dec, dec, HOA_CHANNELS * 2 * hoa.taps );
	HD_CopyInts( &hoa.latency, lat, 1 );
	HD_Close( &file );
	return NULL;
}


// =======================================================================
// Voices: encoding
// =======================================================================

static void HOA_Process( void *voice, const float *mono, const vec3_t dirStart, const vec3_t dirEnd, float *outL, float *outR ) {
	hoaVoice_t *v = voice;
	hoaBus_t *bus = v->bus;
	const int n = hoa.block, off = hoa.taps - 1;
	const float step = 1.0f / n;
	float g0[HOA_CHANNELS], g1[HOA_CHANNELS];
	int c, i;

	if ( v->primed && VectorCompare( dirStart, v->dir ) )
		Com_Memcpy( g0, v->g, sizeof( g0 ) );
	else
		SND_RealSH( HOA_ORDER, dirStart, g0 );
	if ( VectorCompare( dirEnd, dirStart ) )
		Com_Memcpy( g1, g0, sizeof( g1 ) );
	else
		SND_RealSH( HOA_ORDER, dirEnd, g1 );

	for ( c = 0; c < HOA_CHANNELS; c++ ) {
		float *__restrict x = bus->sig[c] + off;
		const float a = g0[c], d = ( g1[c] - g0[c] ) * step;
		if ( d == 0.0f ) {
			for ( i = 0; i < n; i++ )
				x[i] += a * mono[i];
		} else {
			for ( i = 0; i < n; i++ )
				x[i] += mono[i] * ( a + d * ( i + 1 ) );
		}
	}
	bus->fed = qtrue;

	// the voice's sound comes out of the bus
	Com_Memset( outL, 0, n * sizeof( float ) );
	Com_Memset( outR, 0, n * sizeof( float ) );

	VectorCopy( dirEnd, v->dir );
	Com_Memcpy( v->g, g1, sizeof( v->g ) );
	v->primed = qtrue;
}


// the encoder keeps no signal, so a voice has no tail of its own
static qboolean HOA_Tail( void *voice, float *outL, float *outR ) {
	Com_Memset( outL, 0, hoa.block * sizeof( float ) );
	Com_Memset( outR, 0, hoa.block * sizeof( float ) );
	return qfalse;
}


static void HOA_ResetVoice( void *voice ) {
	( (hoaVoice_t *)voice )->primed = qfalse;
}


static void *HOA_CreateVoice( void *bus ) {
	hoaVoice_t *v;
	if ( !hoa.dec || !bus )
		return NULL;
	v = malloc( sizeof( *v ) );
	if ( !v )
		return NULL;
	v->bus = bus;
	HOA_ResetVoice( v );
	return v;
}


static void HOA_ReleaseVoice( void **voice ) {
	free( *voice );
	*voice = NULL;
}


// =======================================================================
// Buses: decoding
// =======================================================================

static void *HOA_CreateBus( void ) {
	const int len = hoa.taps - 1 + hoa.block;
	hoaBus_t *bus;
	float *f;
	int c;
	if ( !hoa.dec )
		return NULL;
	bus = calloc( 1, sizeof( *bus ) + sizeof( float ) * ( (size_t)HOA_CHANNELS * len + hoa.block ) );
	if ( !bus )
		return NULL;
	f = (float *)( bus + 1 );
	for ( c = 0; c < HOA_CHANNELS; c++, f += len )
		bus->sig[c] = f;
	bus->tmp = f;
	return bus;
}


static void HOA_ReleaseBus( void **bus ) {
	free( *bus );
	*bus = NULL;
}


static void HOA_MixBus( void *busp, float *outL, float *outR ) {
	hoaBus_t *bus = busp;
	const int n = hoa.block, off = hoa.taps - 1;
	float *out[2];
	int c, e, i;

	Com_Memset( outL, 0, n * sizeof( float ) );
	Com_Memset( outR, 0, n * sizeof( float ) );
	if ( !bus->fed && bus->ringing <= 0 )
		return;		// every channel's history and block are silent

	out[0] = outL;
	out[1] = outR;
	for ( c = 0; c < HOA_CHANNELS; c++ ) {
		const float *x = bus->sig[c] + off;
		for ( e = 0; e < 2; e++ ) {
			SND_FIR( hoa.dec + ( c * 2 + e ) * hoa.taps, hoa.taps, x, bus->tmp, n );
			for ( i = 0; i < n; i++ )
				out[e][i] += bus->tmp[i];
		}
		memmove( bus->sig[c], bus->sig[c] + n, off * sizeof( float ) );
		Com_Memset( bus->sig[c] + off, 0, n * sizeof( float ) );
	}
	bus->ringing = bus->fed ? off : bus->ringing - n;
	bus->fed = qfalse;
}


// =======================================================================
// The provider
// =======================================================================

static void HOA_Shutdown( void ) {
	free( hoa.dec );
	Com_Memset( &hoa, 0, sizeof( hoa ) );
}


static qboolean HOA_Init( int rate, int frameSize ) {
	const char *path = HD_Path();
	const char *error;

	HOA_Shutdown();
	if ( !path[0] ) {
		Com_Printf( "HRTF renderer hoa5: no tables file (s_hrtfData)\n" );
		return qfalse;
	}
	if ( frameSize <= 0 || frameSize % SND_FIR_CHUNK || frameSize > HOA_MAX_BLOCK ) {
		Com_Printf( S_COLOR_YELLOW "HRTF renderer hoa5: %i-frame blocks are not a multiple of %i up to %i\n", frameSize, SND_FIR_CHUNK, HOA_MAX_BLOCK );
		return qfalse;
	}
	error = HOA_Load( path, rate );
	if ( error ) {
		Com_Printf( S_COLOR_YELLOW "HRTF renderer hoa5: %s: %s\n", path, error );
		HOA_Shutdown();
		return qfalse;
	}

	hoa.rate = rate;
	hoa.block = frameSize;
	Com_sprintf( hoa.desc, sizeof( hoa.desc ), "order-5 Ambisonics renderer, %s: %i channels, %i-tap decoder, %i samples late, %i Hz, %i-frame blocks",
		COM_SkipPath( (char *)path ), HOA_CHANNELS, hoa.taps, hoa.latency, rate, frameSize );
	Com_Printf( "%s\n", hoa.desc );
	return qtrue;
}


static const char *HOA_Describe( void ) {
	return hoa.dec ? hoa.desc : "off";
}


const sndRenderer_t sr_hoa5 = {
	"hoa5",
	HOA_Init,
	HOA_Shutdown,
	HOA_Describe,
	HOA_CreateVoice,
	HOA_ReleaseVoice,
	HOA_ResetVoice,
	HOA_Process,
	HOA_Tail,
	HOA_CreateBus,
	HOA_ReleaseBus,
	HOA_MixBus
};
