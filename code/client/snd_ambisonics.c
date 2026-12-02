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
 * snd_ambisonics.c -- binaural decoders, buses and rotations (see
 * snd_ambisonics.h)
 *
 * A decoder's output for one ear is the sum over channels of the channel
 * through that channel's direct-form FIR (snd_fir.c): no partitioning, so
 * it adds no delay at any block size beyond the decoder's own DLAT.
 */

#include "snd_ambisonics.h"
#include "snd_hrtfdata.h"
#include "snd_fir.h"
#include "snd_renderer.h"
#include "snd_noise.h"
#include "../qcommon/qcommon.h"

#define AMB_MAX_TAPS	1024

struct ambBus_s {
	const ambDecoder_t	*dec;
	int					block, hist;
	float				*sig[AMB_MAX_CHANNELS];	// [hist + block]: history, then this block
	float				*tmp;					// [block]
	qboolean			fed;					// something was added to this block
	int					ringing;				// output frames that earlier blocks still owe
};


// =======================================================================
// Decoders
// =======================================================================

const char *AMB_LoadDecoder( ambDecoder_t *d, const char *path, int rate, int order ) {
	unsigned dd[3], dl[1];
	const byte *dec, *lat;
	hrtfData_t file;
	const char *error;

	Com_Memset( d, 0, sizeof( *d ) );
	if ( order < 0 || order > SND_SH_MAX_ORDER )
		return va( "no order-%i decoder in the engine", order );
	error = HD_Open( &file, path, rate );
	if ( error )
		return error;
	dec = HD_Chunk( &file, va( "DEC%i", order ), HD_FLOAT, 3, dd );
	lat = HD_Chunk( &file, "DLAT", HD_INT, 1, dl );
	if ( !dec || !lat ) {
		HD_Close( &file );
		return va( "no order-%i decoder (DEC%i, DLAT); cook the file again with tools/audio/hrtf_cook.py", order, order );
	}
	if ( dd[0] != (unsigned)SND_SH_CHANNELS( order ) || dd[1] != 2 || dd[2] < 1 || dd[2] > AMB_MAX_TAPS || dl[0] != 1 ) {
		HD_Close( &file );
		return "misshapen decoder chunks";
	}
	d->order = order;
	d->channels = SND_SH_CHANNELS( order );
	d->taps = (int)dd[2];
	d->h = malloc( sizeof( float ) * d->channels * 2 * d->taps );
	if ( !d->h ) {
		HD_Close( &file );
		return "out of memory";
	}
	HD_CopyFloats( d->h, dec, d->channels * 2 * d->taps );
	HD_CopyInts( &d->latency, lat, 1 );
	HD_Close( &file );
	return NULL;
}


void AMB_FreeDecoder( ambDecoder_t *d ) {
	free( d->h );
	Com_Memset( d, 0, sizeof( *d ) );
}


typedef struct {
	ambBus_t	*bus;
	float		y[AMB_MAX_CHANNELS];
} ambFront_t;

static void AMB_FrontBlock( void *ctx, const float *in, float *outL, float *outR ) {
	ambFront_t *f = ctx;
	const int n = f->bus->block;
	int c, i;
	for ( c = 0; c < f->bus->dec->channels; c++ ) {
		float *x = AMB_BusInput( f->bus, c );
		for ( i = 0; i < n; i++ )
			x[i] += f->y[c] * in[i];
	}
	AMB_Decode( f->bus, outL, outR );
}


float AMB_FrontResponse( const ambDecoder_t *d, int block ) {
	const float front[3] = { 1.0f, 0.0f, 0.0f };
	ambFront_t f;
	float response;

	f.bus = AMB_CreateBus( d, block );
	if ( !f.bus )
		return 0.0f;
	SND_RealSH( d->order, front, f.y );
	response = SR_PinkResponse( AMB_FrontBlock, &f, block );
	AMB_FreeBus( &f.bus );
	return response;
}


/*
================
AMB_DegreePower

The power of a filter h for pink noise is the sum over taps j, k of
h[j] h[k] R(j - k), with R the noise's autocorrelation, estimated here
from the engine's pink noise (SND_PinkNoiseFill). The high degrees of a
binaural decoder carry far less power than degree 0 (DEC5 of SADIE II D1:
28 dB less at degree 5), so a width that moves energy between degrees
changes the loudness unless the gains follow these powers (#88).
================
*/
#define AMB_PINK_LEN	65536

void AMB_DegreePower( const ambDecoder_t *d, float *power ) {
	const int taps = d->taps;
	sndPinkNoise_t pink;
	double *R;
	float *x;
	int n, c, e, i, j, lag;

	for ( n = 0; n <= d->order; n++ )
		power[n] = 1.0f;
	x = malloc( AMB_PINK_LEN * sizeof( float ) );
	R = malloc( taps * sizeof( double ) );
	if ( !x || !R ) {
		free( x );
		free( R );
		return;
	}
	SND_PinkNoiseInit( &pink, 12345 );
	SND_PinkNoiseFill( &pink, x, AMB_PINK_LEN );
	for ( lag = 0; lag < taps; lag++ ) {
		double sum = 0.0;
		for ( i = 0; i + lag < AMB_PINK_LEN; i++ )
			sum += (double)x[i] * x[i + lag];
		R[lag] = sum / ( AMB_PINK_LEN - lag );
	}

	for ( n = 0; n <= d->order; n++ ) {
		double sum = 0.0;
		for ( c = n * n; c < ( n + 1 ) * ( n + 1 ); c++ ) {
			for ( e = 0; e < 2; e++ ) {
				const float *h = d->h + ( c * 2 + e ) * taps;
				for ( j = 0; j < taps; j++ ) {
					double cross = 0.0;
					for ( i = j + 1; i < taps; i++ )
						cross += h[i] * R[i - j];
					sum += h[j] * ( h[j] * R[0] + 2.0 * cross );
				}
			}
		}
		power[n] = (float)( sum / ( 2 * n + 1 ) );
	}
	free( x );
	free( R );
}


/*
================
AMB_WidthGains

A source of gains g_n at direction d is the signal times g_n Y_nm(d). The
Y_nm are orthogonal over the sphere, so averaged over directions it
decodes to the sum over n of (2n + 1) g_n^2 power[n]; the scale makes that
equal to a point source's, where every g_n is 1.
================
*/
void AMB_WidthGains( int order, const float *power, float width, float *g ) {
	double point = 0.0, wide = 0.0, scale;
	int n;

	SND_CapGains( order, width, g );
	for ( n = 0; n <= order; n++ ) {
		point += ( 2 * n + 1 ) * (double)power[n];
		wide += ( 2 * n + 1 ) * (double)power[n] * g[n] * g[n];
	}
	scale = wide > 0.0 ? sqrt( point / wide ) : 1.0;
	for ( n = 0; n <= order; n++ )
		g[n] = (float)( g[n] * scale );
}


// =======================================================================
// Buses
// =======================================================================

ambBus_t *AMB_CreateBus( const ambDecoder_t *d, int block ) {
	const int hist = d->taps - 1;
	ambBus_t *bus;
	float *f;
	int c;
	if ( !d->h || block <= 0 || block % SND_FIR_CHUNK )
		return NULL;
	bus = calloc( 1, sizeof( *bus ) + sizeof( float ) * ( (size_t)d->channels * ( hist + block ) + block ) );
	if ( !bus )
		return NULL;
	bus->dec = d;
	bus->block = block;
	bus->hist = hist;
	f = (float *)( bus + 1 );
	for ( c = 0; c < d->channels; c++, f += hist + block )
		bus->sig[c] = f;
	bus->tmp = f;
	return bus;
}


void AMB_FreeBus( ambBus_t **bus ) {
	free( *bus );
	*bus = NULL;
}


float *AMB_BusInput( ambBus_t *bus, int c ) {
	bus->fed = qtrue;
	return bus->sig[c] + bus->hist;
}


void AMB_Decode( ambBus_t *bus, float *outL, float *outR ) {
	const ambDecoder_t *d = bus->dec;
	const int n = bus->block, hist = bus->hist;
	float *out[2];
	int c, e, i;

	out[0] = outL;
	out[1] = outR;
	for ( e = 0; e < 2; e++ ) {
		if ( out[e] )
			Com_Memset( out[e], 0, n * sizeof( float ) );
	}
	if ( !bus->fed && bus->ringing <= 0 )
		return;		// every channel's history and block are silent

	for ( c = 0; c < d->channels; c++ ) {
		const float *x = bus->sig[c] + hist;
		for ( e = 0; e < 2; e++ ) {
			if ( !out[e] )
				continue;
			SND_FIR( d->h + ( c * 2 + e ) * d->taps, d->taps, x, bus->tmp, n );
			for ( i = 0; i < n; i++ )
				out[e][i] += bus->tmp[i];
		}
		memmove( bus->sig[c], bus->sig[c] + n, hist * sizeof( float ) );
		Com_Memset( bus->sig[c] + hist, 0, n * sizeof( float ) );
	}
	bus->ringing = bus->fed ? hist : bus->ringing - n;
	bus->fed = qfalse;
}


// =======================================================================
// Rotations
// =======================================================================

void AMB_InitRotator( ambRotator_t *r, int order ) {
	double a[AMB_MAX_CHANNELS][2 * AMB_MAX_CHANNELS];	// [channels][channels | channels]: Y Y^T, then its inverse
	float y[2 * AMB_MAX_CHANNELS][AMB_MAX_CHANNELS];	// [points][channels]
	const double golden = M_PI * ( 3.0 - sqrt( 5.0 ) );
	int n, i, j, k;

	Com_Memset( r, 0, sizeof( *r ) );
	r->order = order;
	r->channels = n = SND_SH_CHANNELS( order );
	r->points = 2 * n;

	// a Fibonacci sphere: well spread, so Y Y^T is well conditioned
	for ( j = 0; j < r->points; j++ ) {
		const double z = 1.0 - ( 2.0 * j + 1.0 ) / r->points, s = sqrt( 1.0 - z * z );
		r->dirs[j][0] = (float)( s * cos( golden * j ) );
		r->dirs[j][1] = (float)( s * sin( golden * j ) );
		r->dirs[j][2] = (float)z;
		SND_RealSH( order, r->dirs[j], y[j] );
	}

	// pinv = Y^T (Y Y^T)^-1, with Y channels x points; Gauss-Jordan on Y Y^T
	for ( i = 0; i < n; i++ ) {
		for ( k = 0; k < n; k++ ) {
			double sum = 0.0;
			for ( j = 0; j < r->points; j++ )
				sum += (double)y[j][i] * y[j][k];
			a[i][k] = sum;
			a[i][n + k] = ( i == k );
		}
	}
	for ( i = 0; i < n; i++ ) {
		int pivot = i;
		double p;
		for ( k = i + 1; k < n; k++ ) {
			if ( fabs( a[k][i] ) > fabs( a[pivot][i] ) )
				pivot = k;
		}
		if ( pivot != i ) {
			for ( k = 0; k < 2 * n; k++ ) {
				const double t = a[i][k];
				a[i][k] = a[pivot][k];
				a[pivot][k] = t;
			}
		}
		p = a[i][i];
		for ( k = 0; k < 2 * n; k++ )
			a[i][k] /= p;
		for ( j = 0; j < n; j++ ) {
			const double f = a[j][i];
			if ( j == i || f == 0.0 )
				continue;
			for ( k = 0; k < 2 * n; k++ )
				a[j][k] -= f * a[i][k];
		}
	}
	for ( j = 0; j < r->points; j++ ) {
		for ( k = 0; k < n; k++ ) {
			double sum = 0.0;
			for ( i = 0; i < n; i++ )
				sum += (double)y[j][i] * a[i][n + k];
			r->pinv[j][k] = sum;
		}
	}
}


void AMB_Rotation( const ambRotator_t *r, const float m[3][3], float *R ) {
	float yr[2 * AMB_MAX_CHANNELS][AMB_MAX_CHANNELS];
	const int n = r->channels;
	int c, j, k;

	for ( j = 0; j < r->points; j++ ) {
		const float *d = r->dirs[j];
		float md[3];
		for ( k = 0; k < 3; k++ )
			md[k] = m[k][0] * d[0] + m[k][1] * d[1] + m[k][2] * d[2];
		SND_RealSH( r->order, md, yr[j] );
	}
	for ( c = 0; c < n; c++ ) {
		for ( k = 0; k < n; k++ ) {
			double sum = 0.0;
			for ( j = 0; j < r->points; j++ )
				sum += yr[j][c] * r->pinv[j][k];
			R[c * n + k] = (float)sum;
		}
	}
}


void AMB_Rotate( int channels, const float *R0, const float *R1, const float *const *in, float *const *out, int n ) {
	const float step = 1.0f / n;
	int c, k, i;
	for ( c = 0; c < channels; c++ ) {
		float *__restrict o = out[c];
		for ( i = 0; i < n; i++ )
			o[i] = 0.0f;
		for ( k = 0; k < channels; k++ ) {
			const float a = R0[c * channels + k], d = ( R1[c * channels + k] - a ) * step;
			const float *x = in[k];
			if ( a == 0.0f && d == 0.0f )
				continue;
			for ( i = 0; i < n; i++ )
				o[i] += x[i] * ( a + d * ( i + 1 ) );
		}
	}
}
