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
 * through that ear's filter for the channel. A bus does it in one of two
 * ways, which AMB_Partition chooses:
 *
 * - The direct-form FIR (snd_fir.c), channel by channel.
 * - Uniformly partitioned convolution by FFT, overlap-save (#194): the
 *   filters are cut into partitions of P taps, and each one's spectrum at
 *   2P points is computed once, when the decoder's first bus at P is made.
 *   Every P frames, each channel's last 2P samples are transformed (four
 *   channels at once, snd_fft.c), and kept in a ring of the last
 *   ceil( taps / P ) spectra. Each ear's spectrum is the sum over channels
 *   and partitions of a spectrum from the ring times a filter's, and its
 *   inverse transform's second half is the ear's next P frames: overlap-save
 *   (Oppenheim and Schafer, "Discrete-Time Signal Processing", chapter 8),
 *   with the filter in uniform partitions and a delay line of input spectra
 *   (Kulp, "Digital equalization using Fourier transform techniques", AES
 *   85th Convention, 1988).
 *
 * P divides the block, so each block's output is complete in that block:
 * neither way adds delay beyond the decoder's own DLAT.
 */

#include "snd_ambisonics.h"
#include "snd_hrtfdata.h"
#include "snd_fir.h"
#include "snd_fft.h"
#include "snd_renderer.h"
#include "../qcommon/qcommon.h"

#define AMB_MAX_TAPS	1024

// a decoder's filters as spectra at one partition (AMB_Spectra)
typedef struct ambSpectra_s {
	struct ambSpectra_s	*next;
	int					partition;		// P: frames, and taps of each filter part
	int					parts;			// ceil( taps / P )
	int					batches;		// channels in groups of FFT_LANES, the last padded with silence
	fftPlan_t			*plan;			// real transforms of 2P samples
	float				*h;				// [batches][ears][parts][re, im][P][FFT_LANES]
} ambSpectra_t;

struct ambBus_s {
	const ambDecoder_t	*dec;
	const ambSpectra_t	*spec;					// the FFT decode's; NULL: the direct FIR
	int					block, hist;
	float				*sig[AMB_MAX_CHANNELS];	// [hist + block]: history, then this block
	float				*tmp;					// the direct FIR's output, [block]
	qboolean			fed;					// something was added to this block
	int					ringing;				// output frames that earlier blocks still owe
	// the FFT decode
	int					slot;					// the newest input spectra's place in the ring
	qboolean			clear;					// the ring and history hold only silence
	float				*ring;					// [parts][batches][re, im][P][FFT_LANES]
	float				*acc;					// [ears][re, im][P][FFT_LANES]
	float				*work;					// FFT_WorkFloats
	float				*lane[FFT_LANES];		// [P] each: the inverse transform's output
	float				*mem;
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
	ambSpectra_t *sp, *next;
	for ( sp = d->spectra; sp; sp = next ) {
		next = sp->next;
		FFT_FreePlan( &sp->plan );
		free( sp->h );
		free( sp );
	}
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


float AMB_FrontResponse( ambDecoder_t *d, int block ) {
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


// =======================================================================
// Buses
// =======================================================================

/*
The one home of the choice between the decode's two ways: the partition of
the FFT decode in frames, or 0 for the direct FIR.

- No longer than the block, and dividing it: each block's output is then
  complete in that block, and the FFT adds no delay.
- Otherwise the smallest power of two that holds the taps: one partition per
  filter. A block shorter than the taps takes partitions of the block (two
  for 128 taps at 64 frames).
- At most FFT_MAX_SIZE / 2, as each partition's transform is of 2P points:
  a filter longer than that takes more than one partition.
- The direct FIR below AMB_FFT_MIN_TAPS taps or FFT_LANES channels.

Measured on macOS arm64 (#194), per block of 64 to 256 frames: from 64 taps
and 4 channels the FFT is faster everywhere, 1.3 to 4.0 times at 64 taps
and 2.4 to 6.6 times at 128 (one ear or both). At 32 taps it was slower for
one ear with up to 9 channels, and at 16 taps almost everywhere. Fewer
channels than lanes would leave lanes transforming silence. The partition
holding the taps was the fastest, or within 1% of it, at 64 to 256 taps.
*/
#define AMB_FFT_MIN_TAPS		64

int AMB_Partition( int taps, int channels, int block ) {
	int p = 1;
	if ( taps < AMB_FFT_MIN_TAPS || channels < FFT_LANES || block <= 0 )
		return 0;
	while ( p < taps )
		p *= 2;
	while ( 2 * p > FFT_MAX_SIZE )
		p /= 2;
	while ( p > block || block % p )
		p /= 2;
	return ( 2 * p >= FFT_MIN_SIZE ) ? p : 0;
}


// the decoder's filters as spectra at partition P, computed the first time
// a bus asks for them; NULL when out of memory
static const ambSpectra_t *AMB_Spectra( ambDecoder_t *d, int partition ) {
	const int count = partition * FFT_LANES;
	ambSpectra_t *sp;
	int b, e, j, l;

	for ( sp = d->spectra; sp; sp = sp->next ) {
		if ( sp->partition == partition )
			return sp;
	}
	sp = calloc( 1, sizeof( *sp ) );
	if ( !sp )
		return NULL;
	sp->partition = partition;
	sp->parts = ( d->taps + partition - 1 ) / partition;
	sp->batches = ( d->channels + FFT_LANES - 1 ) / FFT_LANES;
	sp->plan = FFT_NewPlan( 2 * partition );
	sp->h = malloc( sizeof( float ) * sp->batches * 2 * sp->parts * 2 * count );
	if ( !sp->plan || !sp->h ) {
		FFT_FreePlan( &sp->plan );
		free( sp->h );
		free( sp );
		return NULL;
	}
	for ( b = 0; b < sp->batches; b++ ) {
		for ( e = 0; e < 2; e++ ) {
			for ( j = 0; j < sp->parts; j++ ) {
				float *h = sp->h + ( ( b * 2 + e ) * sp->parts + j ) * 2 * count;
				const float *part[FFT_LANES];
				for ( l = 0; l < FFT_LANES; l++ ) {
					const int c = b * FFT_LANES + l;
					part[l] = ( c < d->channels ) ? d->h + ( c * 2 + e ) * d->taps + j * partition : NULL;
				}
				if ( !FFT_FilterSpectra( sp->plan, part, MIN( partition, d->taps - j * partition ), h, h + count ) ) {
					FFT_FreePlan( &sp->plan );
					free( sp->h );
					free( sp );
					return NULL;
				}
			}
		}
	}
	sp->next = d->spectra;
	d->spectra = sp;
	return sp;
}


ambBus_t *AMB_CreateBusPartitioned( ambDecoder_t *d, int block, int partition ) {
	const ambSpectra_t *sp = NULL;
	size_t floats;
	ambBus_t *bus;
	float *f;
	int c, l;

	if ( !d->h || block <= 0 || block % SND_FIR_CHUNK )
		return NULL;
	if ( partition ) {
		if ( partition < 0 || block % partition || 2 * partition < FFT_MIN_SIZE || 2 * partition > FFT_MAX_SIZE
			|| ( partition & ( partition - 1 ) ) || !( sp = AMB_Spectra( d, partition ) ) )
			return NULL;
	}
	bus = calloc( 1, sizeof( *bus ) );
	if ( !bus )
		return NULL;
	bus->dec = d;
	bus->spec = sp;
	bus->block = block;
	bus->hist = sp ? partition : d->taps - 1;
	bus->clear = qtrue;
	// each array a whole number of vectors from the start
	floats = (size_t)d->channels * ( ( bus->hist + block + 3 ) & ~3 );
	if ( sp ) {
		const int count = partition * FFT_LANES;
		floats += (size_t)sp->parts * sp->batches * 2 * count + 2 * 2 * count
			+ FFT_WorkFloats( sp->plan ) + FFT_LANES * partition;
	} else {
		floats += block;
	}
	bus->mem = f = calloc( floats, sizeof( float ) );
	if ( !f ) {
		free( bus );
		return NULL;
	}
	for ( c = 0; c < d->channels; c++, f += ( bus->hist + block + 3 ) & ~3 )
		bus->sig[c] = f;
	if ( sp ) {
		const int count = partition * FFT_LANES;
		bus->ring = f;
		f += sp->parts * sp->batches * 2 * count;
		bus->acc = f;
		f += 2 * 2 * count;
		bus->work = f;
		f += FFT_WorkFloats( sp->plan );
		for ( l = 0; l < FFT_LANES; l++, f += partition )
			bus->lane[l] = f;
	} else {
		bus->tmp = f;
	}
	return bus;
}


ambBus_t *AMB_CreateBus( ambDecoder_t *d, int block ) {
	return AMB_CreateBusPartitioned( d, block, AMB_Partition( d->taps, d->channels, block ) );
}


void AMB_FreeBus( ambBus_t **bus ) {
	if ( *bus )
		free( ( *bus )->mem );
	free( *bus );
	*bus = NULL;
}


float *AMB_BusInput( ambBus_t *bus, int c ) {
	bus->fed = qtrue;
	return bus->sig[c] + bus->hist;
}


static void AMB_DecodeFIR( ambBus_t *bus, float *const out[2] ) {
	const ambDecoder_t *d = bus->dec;
	const int n = bus->block, hist = bus->hist;
	int c, e, i;

	for ( c = 0; c < d->channels; c++ ) {
		const float *x = bus->sig[c] + hist;
		for ( e = 0; e < 2; e++ ) {
			if ( !out[e] )
				continue;
			SND_FIR( d->h + ( c * 2 + e ) * d->taps, d->taps, x, bus->tmp, n );
			for ( i = 0; i < n; i++ )
				out[e][i] += bus->tmp[i];
		}
	}
}


/*
Each partition of P frames: the channels' last 2P samples into the ring as
spectra, then each ear's sum of ring spectra times filter spectra. Both
ears share one inverse transform: lanes 0 and 1 carry the left ear's sum of
lanes 0 + 2 and 1 + 3, lanes 2 and 3 the right's. One ear takes all four.

Once the input stops, the samples past the filters' end in the last blocks
this decodes are rounding noise (up to about 1.5e-7 of the peak), where the
direct FIR gives exact zeros. Blocks wholly past the end are still exact
zeros, as AMB_Decode skips them; a test that finds where a tail ends
shouldn't look for the first exact zero.
*/
static void AMB_DecodeFFT( ambBus_t *bus, float *const out[2] ) {
	const ambDecoder_t *d = bus->dec;
	const ambSpectra_t *sp = bus->spec;
	const int P = sp->partition, count = P * FFT_LANES, batchFloats = 2 * count;
	const int slotFloats = sp->batches * batchFloats, earFloats = sp->parts * batchFloats;
	float *accL = bus->acc, *accR = bus->acc + batchFloats;
	int s, b, e, j, l, k, i;

	for ( s = 0; s < bus->block; s += P ) {
		float *x = bus->ring + bus->slot * slotFloats;
		float *const *lane = bus->lane;

		for ( b = 0; b < sp->batches; b++ ) {
			const float *in[FFT_LANES];
			for ( l = 0; l < FFT_LANES; l++ ) {
				const int c = b * FFT_LANES + l;
				in[l] = ( c < d->channels ) ? bus->sig[c] + s : NULL;
			}
			FFT_Forward( sp->plan, in, x + b * batchFloats, x + b * batchFloats + count, bus->work );
		}
		if ( !out[0] && !out[1] ) {
			bus->slot = ( bus->slot + 1 ) % sp->parts;
			continue;
		}

		for ( e = 0; e < 2; e++ ) {
			if ( out[e] )
				Com_Memset( bus->acc + e * batchFloats, 0, batchFloats * sizeof( float ) );
		}
		for ( j = 0; j < sp->parts; j++ ) {
			const float *xj = bus->ring + ( ( bus->slot - j + sp->parts ) % sp->parts ) * slotFloats;
			for ( b = 0; b < sp->batches; b++ ) {
				const float *xb = xj + b * batchFloats;
				for ( e = 0; e < 2; e++ ) {
					const float *h = sp->h + ( b * 2 + e ) * earFloats + j * batchFloats;
					float *y = bus->acc + e * batchFloats;
					if ( out[e] )
						FFT_MulAdd( sp->plan, xb, xb + count, h, h + count, y, y + count );
				}
			}
		}
		bus->slot = ( bus->slot + 1 ) % sp->parts;

		if ( out[0] && out[1] ) {
			for ( k = 0; k < 2 * count; k += FFT_LANES ) {		// re, then im
				const float l0 = accL[k] + accL[k + 2], l1 = accL[k + 1] + accL[k + 3];
				const float r0 = accR[k] + accR[k + 2], r1 = accR[k + 1] + accR[k + 3];
				accL[k] = l0;
				accL[k + 1] = l1;
				accL[k + 2] = r0;
				accL[k + 3] = r1;
			}
			FFT_Inverse( sp->plan, accL, accL + count, lane, P, bus->work );
			for ( i = 0; i < P; i++ ) {
				out[0][s + i] = lane[0][i] + lane[1][i];
				out[1][s + i] = lane[2][i] + lane[3][i];
			}
		} else {
			const int ear = out[0] ? 0 : 1;
			const float *y = bus->acc + ear * batchFloats;
			FFT_Inverse( sp->plan, y, y + count, lane, P, bus->work );
			for ( i = 0; i < P; i++ )
				out[ear][s + i] = ( lane[0][i] + lane[1][i] ) + ( lane[2][i] + lane[3][i] );
		}
	}
}


void AMB_Decode( ambBus_t *bus, float *outL, float *outR ) {
	const ambDecoder_t *d = bus->dec;
	const int n = bus->block, hist = bus->hist;
	float *out[2];
	int c, e;

	out[0] = outL;
	out[1] = outR;
	for ( e = 0; e < 2; e++ ) {
		if ( out[e] )
			Com_Memset( out[e], 0, n * sizeof( float ) );
	}
	if ( !bus->fed && bus->ringing <= 0 ) {
		// every channel's history and block are silent; the FFT decode's
		// ring is emptied once, as silence's spectra are zero
		if ( bus->spec && !bus->clear ) {
			Com_Memset( bus->ring, 0, sizeof( float ) * bus->spec->parts * bus->spec->batches * 2 * bus->spec->partition * FFT_LANES );
			for ( c = 0; c < d->channels; c++ )
				Com_Memset( bus->sig[c], 0, hist * sizeof( float ) );
			bus->clear = qtrue;
		}
		return;
	}

	if ( bus->spec )
		AMB_DecodeFFT( bus, out );
	else
		AMB_DecodeFIR( bus, out );
	for ( c = 0; c < d->channels; c++ ) {
		memmove( bus->sig[c], bus->sig[c] + n, hist * sizeof( float ) );
		Com_Memset( bus->sig[c] + hist, 0, n * sizeof( float ) );
	}
	bus->ringing = bus->fed ? d->taps - 1 : bus->ringing - n;
	bus->clear = qfalse;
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
