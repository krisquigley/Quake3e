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
 * snd_renderer.c -- the list of binaural renderers, and what they share
 * (see snd_renderer.h)
 */

#include "snd_renderer.h"
#include "snd_noise.h"
#include "../qcommon/qcommon.h"

static const sndRenderer_t *const sr_providers[] = {
	&sr_steamAudio,
	&sr_voice,
	&sr_hoa5,
};
#define SR_NUM_PROVIDERS ( (int)ARRAY_LEN( sr_providers ) )


const sndRenderer_t *SR_Find( const char *name ) {
	int i;
	for ( i = 0; i < SR_NUM_PROVIDERS; i++ ) {
		if ( !Q_stricmp( name, sr_providers[i]->name ) )
			return sr_providers[i];
	}
	return NULL;
}


const char *SR_Names( void ) {
	static char names[128];
	int i;
	names[0] = '\0';
	for ( i = 0; i < SR_NUM_PROVIDERS; i++ )
		Q_strcat( names, sizeof( names ), va( "%s%s", i ? ", " : "", sr_providers[i]->name ) );
	return names;
}


const sndRenderer_t *SR_Start( const char *name, int rate, int frameSize ) {
	const sndRenderer_t *wanted = SR_Find( name );
	int i;

	if ( !wanted )
		Com_Printf( S_COLOR_YELLOW "s_hrtfRenderer: \"%s\" is not one of %s\n", name, SR_Names() );
	else if ( wanted->Init( rate, frameSize ) )
		return wanted;

	for ( i = 0; i < SR_NUM_PROVIDERS; i++ ) {
		if ( sr_providers[i] != wanted && sr_providers[i]->Init( rate, frameSize ) ) {
			Com_Printf( "HRTF renderer: %s instead\n", sr_providers[i]->name );
			return sr_providers[i];
		}
	}
	return NULL;
}


/*
================
SR_PinkResponse

How loud render makes pink noise (game audio has most of its energy in the
low and mid range): the average per-ear RMS of the output divided by the
RMS of the input, after a few blocks for the filters to fill.
Deterministic.
================
*/
float SR_PinkResponse( srBlockFn_t render, void *ctx, int frameSize ) {
	const int blocks = 64, warmup = 4, n = frameSize;
	sndPinkNoise_t pink;
	double inSum = 0.0, outSum = 0.0;
	float *in, *l, *r;
	int b, i;

	if ( n <= 0 )
		return 0.0f;
	in = malloc( n * 3 * sizeof( float ) );
	if ( !in )
		return 0.0f;
	l = in + n;
	r = l + n;
	SND_PinkNoiseInit( &pink, 12345 );

	for ( b = 0; b < blocks; b++ ) {
		SND_PinkNoiseFill( &pink, in, n );
		render( ctx, in, l, r );
		if ( b >= warmup ) {
			for ( i = 0; i < n; i++ ) {
				inSum += in[i] * in[i];
				outSum += 0.5 * ( l[i] * l[i] + r[i] * r[i] );
			}
		}
	}
	free( in );
	return ( inSum > 0.0 ) ? (float)sqrt( outSum / inSum ) : 0.0f;
}


typedef struct {
	const sndRenderer_t	*r;
	void				*voice;
	srBus_t				*bus;
} srFront_t;

static void SR_FrontBlock( void *ctx, const float *in, float *outL, float *outR ) {
	const srFront_t *f = ctx;
	const srPose_t front = { { 1.0f, 0.0f, 0.0f }, 0.0f };
	f->r->Process( f->voice, in, &front, &front, outL, outR );
	if ( f->bus )
		f->r->MixBus( f->bus, outL, outR );
}


/*
================
SR_FrontResponse

How loud the renderer makes a sound straight ahead (SR_PinkResponse).
Datasets and renderers are normalised differently, so the mixer uses this
to keep loudness consistent.
================
*/
float SR_FrontResponse( const sndRenderer_t *r, int frameSize ) {
	srFront_t f;
	float response;

	if ( !r || frameSize <= 0 )
		return 0.0f;
	f.r = r;
	f.bus = NULL;
	if ( r->CreateBus ) {
		f.bus = r->CreateBus();
		if ( !f.bus )
			return 0.0f;
	}
	f.voice = r->CreateVoice( f.bus );
	if ( !f.voice ) {
		if ( f.bus )
			r->ReleaseBus( &f.bus );
		return 0.0f;
	}
	response = SR_PinkResponse( SR_FrontBlock, &f, frameSize );
	r->ReleaseVoice( &f.voice );
	if ( f.bus )
		r->ReleaseBus( &f.bus );
	return response;
}
