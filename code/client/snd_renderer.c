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
	void				*voice, *bus;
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


// =======================================================================
// Width (#88)
// =======================================================================

#define SR_WIDTH_DIRS		32		// sources of the level measurement
#define SR_WIDTH_WARMUP		8		// blocks before measuring
#define SR_WIDTH_BLOCKS		128		// blocks measured

typedef struct {
	const sndRenderer_t	*r;
	int					n;			// frames per block
	void				*bus;
	int					count;
	void				*voice[SR_WIDTH_DIRS];
	sndPinkNoise_t		pink[SR_WIDTH_DIRS];
	srPose_t			pose[SR_WIDTH_DIRS];
	float				*in, *l, *r1, *sumL, *sumR;	// in: [SR_WIDTH_DIRS][n]
} srWidthSet_t;


static void SR_FreeWidthSet( srWidthSet_t *s ) {
	int v;
	for ( v = 0; v < s->count; v++ )
		s->r->ReleaseVoice( &s->voice[v] );
	if ( s->bus )
		s->r->ReleaseBus( &s->bus );
	free( s->in );
	s->in = NULL;
	s->count = 0;
}


// count voices with their own pink noise, NULL poses; qfalse on failure
static qboolean SR_InitWidthSet( srWidthSet_t *s, const sndRenderer_t *r, int frameSize, int count ) {
	int v;
	Com_Memset( s, 0, sizeof( *s ) );
	s->r = r;
	s->n = frameSize;
	if ( r->CreateBus && !( s->bus = r->CreateBus() ) )
		return qfalse;
	s->in = malloc( ( SR_WIDTH_DIRS + 4 ) * frameSize * sizeof( float ) );
	if ( !s->in ) {
		SR_FreeWidthSet( s );
		return qfalse;
	}
	s->l = s->in + SR_WIDTH_DIRS * frameSize;
	s->r1 = s->l + frameSize;
	s->sumL = s->r1 + frameSize;
	s->sumR = s->sumL + frameSize;
	for ( v = 0; v < count; v++ ) {
		s->voice[v] = r->CreateVoice( s->bus );
		if ( !s->voice[v] ) {
			SR_FreeWidthSet( s );
			return qfalse;
		}
		s->count++;
		SND_PinkNoiseInit( &s->pink[v], 2000 + v );
	}
	return qtrue;
}


// one block of every voice, summed into sumL and sumR; returns the input power
static double SR_WidthBlock( srWidthSet_t *s ) {
	const int n = s->n;
	double inSum = 0.0;
	int v, i;

	Com_Memset( s->sumL, 0, n * sizeof( float ) );
	Com_Memset( s->sumR, 0, n * sizeof( float ) );
	for ( v = 0; v < s->count; v++ ) {
		float *in = s->in + v * n;
		SND_PinkNoiseFill( &s->pink[v], in, n );
		for ( i = 0; i < n; i++ )
			inSum += in[i] * in[i];
		s->r->Process( s->voice[v], in, &s->pose[v], &s->pose[v], s->l, s->r1 );
		for ( i = 0; i < n; i++ ) {
			s->sumL[i] += s->l[i];
			s->sumR[i] += s->r1[i];
		}
	}
	if ( s->bus ) {
		s->r->MixBus( s->bus, s->l, s->r1 );
		for ( i = 0; i < n; i++ ) {
			s->sumL[i] += s->l[i];
			s->sumR[i] += s->r1[i];
		}
	}
	return inSum;
}


/*
================
SR_WidthResponse

level: SR_WIDTH_DIRS sources on a Fibonacci lattice, each with its own
pink noise, so their powers add. iacc: the largest |normalised cross-
correlation| of the ears within 1 ms of lag, the range of the interaural
time difference. Deterministic.
================
*/
qboolean SR_WidthResponse( const sndRenderer_t *r, int rate, int frameSize, float width, float *level, float *iacc ) {
	const int n = frameSize, maxLag = rate / 1000, len = SR_WIDTH_BLOCKS * frameSize;
	srWidthSet_t s;
	double inSum = 0.0, outSum = 0.0, ll = 0.0, rr = 0.0, best = 0.0;
	float *earL, *earR;
	int v, b, i, lag;

	*level = *iacc = 0.0f;
	if ( !r || n <= 0 || !SR_InitWidthSet( &s, r, frameSize, SR_WIDTH_DIRS ) )
		return qfalse;
	for ( v = 0; v < SR_WIDTH_DIRS; v++ ) {
		const double z = 1.0 - 2.0 * ( v + 0.5 ) / SR_WIDTH_DIRS, rho = sqrt( 1.0 - z * z );
		const double phi = v * M_PI * ( 3.0 - sqrt( 5.0 ) );	// the golden angle
		VectorSet( s.pose[v].dir, (float)( rho * cos( phi ) ), (float)( rho * sin( phi ) ), (float)z );
		s.pose[v].width = width;
	}
	for ( b = 0; b < SR_WIDTH_WARMUP + SR_WIDTH_BLOCKS; b++ ) {
		const double in = SR_WidthBlock( &s );
		if ( b < SR_WIDTH_WARMUP )
			continue;
		inSum += in;
		for ( i = 0; i < n; i++ )
			outSum += 0.5 * ( s.sumL[i] * s.sumL[i] + s.sumR[i] * s.sumR[i] );
	}
	SR_FreeWidthSet( &s );
	*level = inSum > 0.0 ? (float)sqrt( outSum / inSum ) : 0.0f;

	if ( !SR_InitWidthSet( &s, r, frameSize, 1 ) )
		return qfalse;
	earL = malloc( 2 * len * sizeof( float ) );
	if ( !earL ) {
		SR_FreeWidthSet( &s );
		return qfalse;
	}
	earR = earL + len;
	VectorSet( s.pose[0].dir, 1.0f, 0.0f, 0.0f );
	s.pose[0].width = width;
	for ( b = 0; b < SR_WIDTH_WARMUP + SR_WIDTH_BLOCKS; b++ ) {
		SR_WidthBlock( &s );
		if ( b >= SR_WIDTH_WARMUP ) {
			Com_Memcpy( earL + ( b - SR_WIDTH_WARMUP ) * n, s.sumL, n * sizeof( float ) );
			Com_Memcpy( earR + ( b - SR_WIDTH_WARMUP ) * n, s.sumR, n * sizeof( float ) );
		}
	}
	SR_FreeWidthSet( &s );
	for ( i = 0; i < len; i++ ) {
		ll += earL[i] * earL[i];
		rr += earR[i] * earR[i];
	}
	for ( lag = -maxLag; lag <= maxLag; lag++ ) {
		double c = 0.0;
		for ( i = MAX( 0, -lag ); i < len && i + lag < len; i++ )
			c += earL[i] * earR[i + lag];
		if ( fabs( c ) > best )
			best = fabs( c );
	}
	free( earL );
	*iacc = ( ll > 0.0 && rr > 0.0 ) ? (float)( best / sqrt( ll * rr ) ) : 0.0f;
	return qtrue;
}
