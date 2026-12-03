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
 * tools/audio/hrtf_magls.py: least squares below 1.5 kHz, MagLS above;
 * decoded by snd_ambisonics.c). The decoder comes out DLAT samples late
 * (8 by default), as late as the voice renderer's delay kernel makes it.
 *
 * Per voice and sample the cost is 36 multiply-adds; the decode costs the
 * same for any number of voices. Needs no other library.
 */

#include "snd_renderer.h"
#include "snd_hrtfdata.h"
#include "snd_ambisonics.h"
#include "snd_fir.h"
#include "../qcommon/qcommon.h"

#define HOA_ORDER		5
#define HOA_CHANNELS	SND_SH_CHANNELS( HOA_ORDER )
#define HOA_MAX_BLOCK	1024

typedef struct {
	ambBus_t	*bus;
	qboolean	primed;				// dir and g hold the last block's end
	vec3_t		dir;
	float		g[HOA_CHANNELS];	// weights at dir
} hoaVoice_t;

static struct {
	int				rate, block;
	ambDecoder_t	dec;
	char			desc[256];
} hoa;


// =======================================================================
// Voices: encoding
// =======================================================================

static void HOA_Process( void *voice, const float *mono, const srPose_t *start, const srPose_t *end, float *outL, float *outR ) {
	hoaVoice_t *v = voice;
	const float *dirStart = start->dir, *dirEnd = end->dir;
	const int n = hoa.block;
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
		float *__restrict x = AMB_BusInput( v->bus, c );
		const float a = g0[c], d = ( g1[c] - g0[c] ) * step;
		if ( d == 0.0f ) {
			for ( i = 0; i < n; i++ )
				x[i] += a * mono[i];
		} else {
			for ( i = 0; i < n; i++ )
				x[i] += mono[i] * ( a + d * ( i + 1 ) );
		}
	}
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
	if ( !hoa.dec.h || !bus )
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
	return AMB_CreateBus( &hoa.dec, hoa.block );
}


static void HOA_ReleaseBus( void **bus ) {
	AMB_FreeBus( (ambBus_t **)bus );
}


static void HOA_MixBus( void *bus, float *outL, float *outR ) {
	AMB_Decode( bus, outL, outR );
}


// =======================================================================
// The provider
// =======================================================================

static void HOA_Shutdown( void ) {
	AMB_FreeDecoder( &hoa.dec );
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
	error = AMB_LoadDecoder( &hoa.dec, path, rate, HOA_ORDER );
	if ( error ) {
		Com_Printf( S_COLOR_YELLOW "HRTF renderer hoa5: %s: %s\n", path, error );
		HOA_Shutdown();
		return qfalse;
	}

	hoa.rate = rate;
	hoa.block = frameSize;
	Com_sprintf( hoa.desc, sizeof( hoa.desc ), "order-5 Ambisonics renderer, %s: %i channels, %i-tap decoder, %i samples late, %i Hz, %i-frame blocks",
		COM_SkipPath( (char *)path ), HOA_CHANNELS, hoa.dec.taps, hoa.dec.latency, rate, frameSize );
	Com_Printf( "%s\n", hoa.desc );
	return qtrue;
}


static const char *HOA_Describe( void ) {
	return hoa.dec.h ? hoa.desc : "off";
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
