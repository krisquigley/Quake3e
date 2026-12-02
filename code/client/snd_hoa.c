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
 * the voice renderer's crossfade does. A source with a width (#88) has each
 * degree n weighted by AMB_WidthGains: the mean over a spherical cap of the
 * width's half-angle, scaled to the decoder so the width keeps the loudness.
 * Once per block the bus goes through
 * the order-5 binaural decoder of the tables file (DEC5, from
 * tools/audio/hrtf_magls.py: least squares below 1.5 kHz, MagLS above;
 * decoded by snd_ambisonics.c). The decoder comes out DLAT samples late
 * (8 by default), as late as the voice renderer's delay kernel makes it.
 *
 * A voice nearer than the set's measurement distance (#13) needs each ear
 * shelved on its own (snd_nearfield.c), which one bus can't do: each ear's
 * shelved copy goes into a bus of that ear's own, decoded for that ear
 * only. At the set's distance the shelves are flat, and every bus decodes
 * with the same filters, so a voice moves between the buses without a step.
 *
 * Per voice and sample the cost is 36 multiply-adds; the decode costs the
 * same for any number of voices. Needs no other library.
 */

#include "snd_renderer.h"
#include "snd_hrtfdata.h"
#include "snd_ambisonics.h"
#include "snd_nearfield.h"
#include "snd_fir.h"
#include "../qcommon/qcommon.h"

#define HOA_ORDER		5
#define HOA_CHANNELS	SND_SH_CHANNELS( HOA_ORDER )
#define HOA_MAX_BLOCK	1024

// a mix's buses: every voice's, and each ear's for near voices
typedef struct {
	ambBus_t	*all;
	ambBus_t	*ear[2];
} hoaBus_t;

typedef struct {
	hoaBus_t	*bus;
	qboolean	primed;				// pose and g hold the last block's end
	srPose_t	pose;
	float		g[HOA_CHANNELS];	// weights at pose
	nfVoice_t	near;				// its ears' shelves (#13)
} hoaVoice_t;

static struct {
	int				rate, block;
	ambDecoder_t	dec;
	nfTable_t		nf;			// the near-field shelves; none if the tables have none
	float			degreePower[HOA_ORDER + 1];	// AMB_DegreePower of dec
	char			desc[256];
} hoa;


// =======================================================================
// Voices: encoding
// =======================================================================

static qboolean HOA_SamePose( const srPose_t *a, const srPose_t *b ) {
	return VectorCompare( a->dir, b->dir ) && a->width == b->width;
}


// the 36 channel weights of a source at pose
static void HOA_Encode( const srPose_t *pose, float *g ) {
	float w[HOA_ORDER + 1];
	int n, c;

	SND_RealSH( HOA_ORDER, pose->dir, g );
	if ( pose->width <= 0.0f )
		return;
	AMB_WidthGains( HOA_ORDER, hoa.degreePower, pose->width, w );
	for ( n = 0, c = 0; n <= HOA_ORDER; n++ ) {
		for ( ; c < ( n + 1 ) * ( n + 1 ); c++ )
			g[c] *= w[n];
	}
}


// adds the block x into the bus, its weights moving from g0 to g1
static void HOA_Add( ambBus_t *bus, const float *g0, const float *g1, const float *x ) {
	const int n = hoa.block;
	const float step = 1.0f / n;
	int c, i;

	for ( c = 0; c < HOA_CHANNELS; c++ ) {
		float *__restrict y = AMB_BusInput( bus, c );
		const float a = g0[c], d = ( g1[c] - g0[c] ) * step;
		if ( d == 0.0f ) {
			for ( i = 0; i < n; i++ )
				y[i] += a * x[i];
		} else {
			for ( i = 0; i < n; i++ )
				y[i] += x[i] * ( a + d * ( i + 1 ) );
		}
	}
}


static void HOA_Process( void *voice, const float *mono, const srPose_t *start, const srPose_t *end, float *outL, float *outR ) {
	hoaVoice_t *v = voice;
	const int n = hoa.block;
	float g0[HOA_CHANNELS], g1[HOA_CHANNELS], coef[2][3];
	int e;

	if ( v->primed && HOA_SamePose( start, &v->pose ) )
		Com_Memcpy( g0, v->g, sizeof( g0 ) );
	else
		HOA_Encode( start, g0 );
	if ( HOA_SamePose( end, start ) )
		Com_Memcpy( g1, g0, sizeof( g1 ) );
	else
		HOA_Encode( end, g1 );

	if ( NF_Begin( &hoa.nf, &v->near, end->dir, end->distance, coef ) ) {
		// near: each ear's shelved copy into that ear's bus
		float x[HOA_MAX_BLOCK];
		for ( e = 0; e < 2; e++ ) {
			Com_Memcpy( x, mono, n * sizeof( float ) );
			NF_Process( &v->near.ear[e], coef[e], x, n );
			HOA_Add( v->bus->ear[e], g0, g1, x );
		}
	} else {
		HOA_Add( v->bus->all, g0, g1, mono );
	}
	// the voice's sound comes out of the bus
	Com_Memset( outL, 0, n * sizeof( float ) );
	Com_Memset( outR, 0, n * sizeof( float ) );

	v->pose = *end;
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
	hoaVoice_t *v = voice;
	v->primed = qfalse;
	Com_Memset( &v->near, 0, sizeof( v->near ) );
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

static void HOA_ReleaseBus( void **bus ) {
	hoaBus_t *b = *bus;
	if ( b ) {
		AMB_FreeBus( &b->all );
		AMB_FreeBus( &b->ear[0] );
		AMB_FreeBus( &b->ear[1] );
		free( b );
	}
	*bus = NULL;
}


static void *HOA_CreateBus( void ) {
	hoaBus_t *b = calloc( 1, sizeof( *b ) );
	void *p = b;
	if ( !b )
		return NULL;
	b->all = AMB_CreateBus( &hoa.dec, hoa.block );
	b->ear[0] = AMB_CreateBus( &hoa.dec, hoa.block );
	b->ear[1] = AMB_CreateBus( &hoa.dec, hoa.block );
	if ( !b->all || !b->ear[0] || !b->ear[1] ) {
		HOA_ReleaseBus( &p );
		return NULL;
	}
	return b;
}


// the ears' buses cost nothing while no near voice has fed them (AMB_Decode)
static void HOA_MixBus( void *bus, float *outL, float *outR ) {
	hoaBus_t *b = bus;
	float ear[HOA_MAX_BLOCK];
	int i;

	AMB_Decode( b->all, outL, outR );
	AMB_Decode( b->ear[0], ear, NULL );
	for ( i = 0; i < hoa.block; i++ )
		outL[i] += ear[i];
	AMB_Decode( b->ear[1], NULL, ear );
	for ( i = 0; i < hoa.block; i++ )
		outR[i] += ear[i];
}


// =======================================================================
// The provider
// =======================================================================

static void HOA_Shutdown( void ) {
	AMB_FreeDecoder( &hoa.dec );
	NF_Free( &hoa.nf );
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

	error = NF_Load( &hoa.nf, path, rate );
	if ( error )
		Com_Printf( "HRTF renderer hoa5: no near field (s_nearField): %s\n", error );
	AMB_DegreePower( &hoa.dec, hoa.degreePower );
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
