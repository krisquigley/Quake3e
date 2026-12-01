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
SR_FrontResponse

How loud the renderer makes a sound straight ahead: the average per-ear
RMS of the output divided by the RMS of the input, for pink noise (game
audio has most of its energy in the low and mid range). Datasets and
renderers are normalised differently, so the mixer uses this to keep
loudness consistent. Deterministic.
================
*/
float SR_FrontResponse( const sndRenderer_t *r, int frameSize ) {
	const int blocks = 64, warmup = 4, n = frameSize;
	const vec3_t front = { 1.0f, 0.0f, 0.0f };
	sndPinkNoise_t pink;
	double inSum = 0.0, outSum = 0.0;
	float *in, *l, *rr;
	void *voice, *bus = NULL;
	int b, i;

	if ( !r || n <= 0 )
		return 0.0f;

	if ( r->CreateBus ) {
		bus = r->CreateBus();
		if ( !bus )
			return 0.0f;
	}
	voice = r->CreateVoice( bus );
	if ( !voice ) {
		if ( bus )
			r->ReleaseBus( &bus );
		return 0.0f;
	}

	in = malloc( n * 3 * sizeof( float ) );
	l = in + n;
	rr = l + n;
	SND_PinkNoiseInit( &pink, 12345 );

	for ( b = 0; b < blocks; b++ ) {
		SND_PinkNoiseFill( &pink, in, n );
		if ( b >= warmup ) {
			for ( i = 0; i < n; i++ )
				inSum += in[i] * in[i];
		}
		r->Process( voice, in, front, front, l, rr );
		if ( bus )
			r->MixBus( bus, l, rr );
		if ( b >= warmup ) {
			for ( i = 0; i < n; i++ )
				outSum += 0.5 * ( l[i] * l[i] + rr[i] * rr[i] );
		}
	}

	free( in );
	r->ReleaseVoice( &voice );
	if ( bus )
		r->ReleaseBus( &bus );

	return ( inSum > 0.0 ) ? (float)sqrt( outSum / inSum ) : 0.0f;
}
