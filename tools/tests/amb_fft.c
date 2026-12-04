/* gcc -O2 -ffp-contract=off -Wall -DFFT_SCALAR_COPY -c tools/tests/amb_fft.c -o /tmp/fft-scalar.o
 * gcc -O2 -ffp-contract=off -Wall tools/tests/amb_fft.c /tmp/fft-scalar.o code/client/snd_sh.c -lm -o /tmp/amb-fft-test
 * /tmp/amb-fft-test
 *
 * The Ambisonics decode by uniformly partitioned FFT convolution
 * (code/client/snd_ambisonics.c and snd_fft.c, #194) against the direct FIR
 * it replaces:
 *
 * - the real FFT against a DFT in double precision, at every size: the
 *   forward transform on noise, and the inverse on an arbitrary spectrum at
 *   every first sample;
 * - SSE2 or NEON against plain C (FFT_SCALAR), bit for bit;
 * - AMB_Partition never picks a partition a bus refuses, however long the
 *   filter or the block;
 * - the decode both ways on the same input, for 4, 9, 16 and 36 channels,
 *   filters of 33 to 256 taps, blocks of 64 to 256 frames, the partition
 *   AMB_Partition picks and smaller ones, both ears and each alone, with
 *   silences long enough for the bus to stop filtering and start again. The
 *   largest difference must stay within AMB_TOLERANCE of the output's peak,
 *   and a block the direct FIR leaves silent must be silent.
 */
#ifdef FFT_SCALAR_COPY

// the plain C build, under other names
#define FFT_SCALAR
#define FFT_NewPlan			FFTScalar_NewPlan
#define FFT_FreePlan		FFTScalar_FreePlan
#define FFT_Size			FFTScalar_Size
#define FFT_WorkFloats		FFTScalar_WorkFloats
#define FFT_Forward			FFTScalar_Forward
#define FFT_Inverse			FFTScalar_Inverse
#define FFT_MulAdd			FFTScalar_MulAdd
#define FFT_FilterSpectra	FFTScalar_FilterSpectra
#include "../../code/client/snd_fft.c"

#else

#include "../../code/client/snd_fft.c"
#include "../../code/client/snd_fir.c"
#include "../../code/client/snd_ambisonics.c"
#include <stdio.h>

fftPlan_t	*FFTScalar_NewPlan( int n );
void		FFTScalar_FreePlan( fftPlan_t **plan );
void		FFTScalar_Forward( const fftPlan_t *plan, const float *const in[FFT_LANES], float *re, float *im, float *work );
void		FFTScalar_Inverse( const fftPlan_t *plan, const float *re, const float *im, float *const out[FFT_LANES], int first, float *work );
void		FFTScalar_MulAdd( const fftPlan_t *plan, const float *xr, const float *xi, const float *hr, const float *hi, float *yr, float *yi );

// what snd_ambisonics.c calls outside the decode, which this test doesn't use
const char *HD_Open( hrtfData_t *file, const char *path, int rate ) { return "not in this test"; }
void HD_Close( hrtfData_t *file ) {}
const byte *HD_Chunk( const hrtfData_t *file, const char *id, unsigned type, unsigned ndim, unsigned *dims ) { return NULL; }
void HD_CopyFloats( float *dst, const byte *src, int count ) {}
void HD_CopyInts( int *dst, const byte *src, int count ) {}
float SR_PinkResponse( srBlockFn_t render, void *ctx, int frameSize ) { return 0.0f; }
const char *QDECL va( const char *format, ... ) {
	static char text[512];
	va_list ap;
	va_start( ap, format );
	vsnprintf( text, sizeof( text ), format, ap );
	va_end( ap );
	return text;
}

#define AMB_TOLERANCE	2e-6		// of the output's peak
#define FFT_TOLERANCE	1e-6		// of sqrt( n ), the spectrum's RMS for unit samples (and about the signal's for unit bins)
#define BLOCKS			48

static unsigned rs = 1;
static float Rand( void ) {
	rs ^= rs << 13;
	rs ^= rs >> 17;
	rs ^= rs << 5;
	return ( rs >> 8 ) * ( 2.0f / 16777216.0f ) - 1.0f;
}

static int failed;

static void Check( int ok, const char *what ) {
	if ( !ok ) {
		printf( "FAIL %s\n", what );
		failed = 1;
	}
}


/*
FFT_Inverse against an inverse DFT in double precision, on an arbitrary
spectrum (each bin's re and im at random, DC and Nyquist real), at every
first: the round trip alone can't catch an error in the inverse split that
the forward split cancels. FFT_Inverse gives n times the signal, the sum
over all n bins of X[k] exp( 2 pi i k t / n ). Returns the largest error.
*/
static double TestInverse( const fftPlan_t *plan, float *work ) {
	const int n = FFT_Size( plan ), half = n / 2, count = half * FFT_LANES;
	float *re = malloc( sizeof( float ) * 2 * count ), *im = re + count;
	double *ref = malloc( sizeof( double ) * n * FFT_LANES ), worst = 0.0;
	int l, k, t, first;

	for ( k = 0; k < 2 * count; k++ )
		re[k] = Rand();
	for ( t = 0; t < n; t++ ) {
		double *r = ref + t * FFT_LANES;
		for ( l = 0; l < FFT_LANES; l++ )
			r[l] = re[l] + ( ( t & 1 ) ? -im[l] : im[l] );		// DC and Nyquist
		for ( k = 1; k < half; k++ ) {
			const double a = FFT_TWO_PI * (double)( ( (long)k * t ) % n ) / n, c = cos( a ), s = sin( a );
			for ( l = 0; l < FFT_LANES; l++ )
				r[l] += 2.0 * ( re[k * FFT_LANES + l] * c - im[k * FFT_LANES + l] * s );
		}
	}
	for ( first = 0; first < n; first += 4 ) {
		float *y[FFT_LANES];
		for ( l = 0; l < FFT_LANES; l++ )
			y[l] = malloc( sizeof( float ) * ( n - first ) );		// no more than it writes
		FFT_Inverse( plan, re, im, y, first, work );
		for ( l = 0; l < FFT_LANES; l++ ) {
			for ( t = first; t < n; t++ )
				worst = MAX( worst, fabs( y[l][t - first] - ref[t * FFT_LANES + l] ) );
			free( y[l] );
		}
	}
	free( re );
	free( ref );
	return worst;
}


// the FFT against a DFT in double precision, and the SIMD build against plain C
static void TestFFT( void ) {
	int n;
	for ( n = FFT_MIN_SIZE; n <= FFT_MAX_SIZE; n *= 2 ) {
		const int half = n / 2, count = half * FFT_LANES;
		fftPlan_t *plan = FFT_NewPlan( n ), *scalar = FFTScalar_NewPlan( n );
		float *x[FFT_LANES], *y[FFT_LANES], *ys[FFT_LANES];
		float *re = malloc( sizeof( float ) * 6 * count ), *im = re + count, *rs2 = re + 2 * count, *is2 = re + 3 * count;
		float *hr = re + 4 * count, *hi = re + 5 * count;
		float *work = malloc( sizeof( float ) * FFT_WorkFloats( plan ) );
		double worst = 0.0, round = 0.0, inverse;
		int l, k, t, same;

		for ( l = 0; l < FFT_LANES; l++ ) {
			x[l] = malloc( sizeof( float ) * n );
			y[l] = malloc( sizeof( float ) * n );
			ys[l] = malloc( sizeof( float ) * n );
			for ( t = 0; t < n; t++ )
				x[l][t] = Rand();
		}
		FFT_Forward( plan, (const float *const *)x, re, im, work );
		for ( l = 0; l < FFT_LANES; l++ ) {
			for ( k = 0; k <= half; k++ ) {
				double sr = 0.0, si = 0.0, gr, gi;
				for ( t = 0; t < n; t++ ) {
					const double a = -FFT_TWO_PI * (double)( ( (long)k * t ) % n ) / n;
					sr += x[l][t] * cos( a );
					si += x[l][t] * sin( a );
				}
				// the forward transform gives twice the spectrum
				gr = ( k == 0 ) ? re[l] : ( k == half ) ? im[l] : re[k * FFT_LANES + l];
				gi = ( k == 0 || k == half ) ? 0.0 : im[k * FFT_LANES + l];
				worst = MAX( worst, hypot( gr / 2.0 - sr, gi / 2.0 - si ) );
			}
		}
		FFT_Inverse( plan, re, im, y, 0, work );
		for ( l = 0; l < FFT_LANES; l++ ) {
			for ( t = 0; t < n; t++ )
				round = MAX( round, fabs( y[l][t] / ( 2.0 * n ) - x[l][t] ) );
		}
		inverse = TestInverse( plan, work );
		Check( worst <= FFT_TOLERANCE * sqrt( n ), va( "FFT %i: forward" , n ) );
		Check( inverse <= FFT_TOLERANCE * sqrt( n ), va( "FFT %i: inverse" , n ) );
		Check( round <= FFT_TOLERANCE, va( "FFT %i: round trip", n ) );

		// plain C, bit for bit
		FFTScalar_Forward( scalar, (const float *const *)x, rs2, is2, work );
		same = !memcmp( re, rs2, sizeof( float ) * count ) && !memcmp( im, is2, sizeof( float ) * count );
		for ( k = 0; k < count; k++ ) {
			hr[k] = Rand();
			hi[k] = Rand();
		}
		// x + x h, each build
		FFT_MulAdd( plan, re, im, hr, hi, re, im );
		FFTScalar_MulAdd( scalar, rs2, is2, hr, hi, rs2, is2 );
		same = same && !memcmp( re, rs2, sizeof( float ) * count ) && !memcmp( im, is2, sizeof( float ) * count );
		FFT_Inverse( plan, re, im, y, 4, work );
		FFTScalar_Inverse( scalar, re, im, ys, 4, work );
		for ( l = 0; l < FFT_LANES; l++ )
			same = same && !memcmp( y[l], ys[l], sizeof( float ) * ( n - 4 ) );
		Check( same, va( "FFT %i: SIMD and plain C differ", n ) );
		printf( "FFT %4i: largest error %.2e of sqrt( n ) forward, %.2e inverse, %.2e round trip; SIMD and plain C %s\n",
			n, worst / sqrt( n ), inverse / sqrt( n ), round, same ? "agree" : "DIFFER" );

		for ( l = 0; l < FFT_LANES; l++ ) {
			free( x[l] );
			free( y[l] );
			free( ys[l] );
		}
		free( re );
		free( work );
		FFT_FreePlan( &plan );
		FFTScalar_FreePlan( &scalar );
	}
}


/*
AMB_Partition never picks a partition that AMB_CreateBusPartitioned refuses,
for filters and blocks up to four times the FFT's largest size, so a bus
always falls back on the direct FIR rather than failing. And the case that
needs the cap: a filter one tap longer than FFT_MAX_SIZE / 2 at a block of
FFT_MAX_SIZE frames.
*/
static void TestPartition( void ) {
	static const int channels[] = { 1, 3, 4, 36 };
	ambDecoder_t d;
	ambBus_t *bus;
	int c, taps, block, refused = 0, i;

	for ( c = 0; c < (int)ARRAY_LEN( channels ); c++ ) {
		for ( taps = 1; taps <= 4 * FFT_MAX_SIZE; taps++ ) {
			for ( block = SND_FIR_CHUNK; block <= 4 * FFT_MAX_SIZE; block += SND_FIR_CHUNK ) {
				const int p = AMB_Partition( taps, channels[c], block );
				if ( p && ( ( p & ( p - 1 ) ) || block % p || 2 * p < FFT_MIN_SIZE || 2 * p > FFT_MAX_SIZE ) )
					refused++;
			}
		}
	}
	Check( !refused, va( "AMB_Partition: %i partitions a bus would refuse", refused ) );

	Com_Memset( &d, 0, sizeof( d ) );
	d.channels = FFT_LANES;
	d.taps = FFT_MAX_SIZE / 2 + 1;
	d.h = malloc( sizeof( float ) * d.channels * 2 * d.taps );
	for ( i = 0; i < d.channels * 2 * d.taps; i++ )
		d.h[i] = Rand();
	bus = AMB_CreateBus( &d, FFT_MAX_SIZE );
	Check( bus != NULL, va( "no bus for %i taps at %i frames", d.taps, FFT_MAX_SIZE ) );
	printf( "partition: %i that a bus refuses; %i taps at %i frames: partition %i, %s\n", refused, d.taps, FFT_MAX_SIZE,
		AMB_Partition( d.taps, d.channels, FFT_MAX_SIZE ), bus ? "a bus" : "NO BUS" );
	AMB_FreeBus( &bus );
	AMB_FreeDecoder( &d );
}


/*
The decode both ways. The filters are noise under a decaying envelope, as a
decoder's are; the input is noise in bursts, each channel at its own level,
with silences of 0 to 3 blocks between. Returns the largest difference over
the output's peak.
*/
static double TestDecode( int channels, int taps, int block, int partition, int ears, int *silentOk ) {
	ambDecoder_t d;
	ambBus_t *fir, *fft;
	float *outF[2], *outP[2], gain[AMB_MAX_CHANNELS];
	double peak = 0.0, worst = 0.0;
	int c, t, i, e, blk, quiet = 0;

	*silentOk = 1;
	Com_Memset( &d, 0, sizeof( d ) );
	d.order = 0;
	d.channels = channels;
	d.taps = taps;
	d.h = malloc( sizeof( float ) * channels * 2 * taps );
	for ( c = 0; c < channels * 2; c++ ) {
		for ( t = 0; t < taps; t++ )
			d.h[c * taps + t] = Rand() * expf( -4.0f * t / taps );
	}
	for ( c = 0; c < channels; c++ )
		gain[c] = 0.1f + 0.9f * fabsf( Rand() );
	fir = AMB_CreateBusPartitioned( &d, block, 0 );
	fft = AMB_CreateBusPartitioned( &d, block, partition );
	if ( !fir || !fft ) {
		Check( 0, va( "buses for %i channels, %i taps, %i frames, partition %i", channels, taps, block, partition ) );
		return 1.0;
	}
	for ( e = 0; e < 2; e++ ) {
		outF[e] = malloc( sizeof( float ) * block );
		outP[e] = malloc( sizeof( float ) * block );
	}

	for ( blk = 0; blk < BLOCKS; blk++ ) {
		float *const f[2] = { ( ears & 1 ) ? outF[0] : NULL, ( ears & 2 ) ? outF[1] : NULL };
		float *const p[2] = { ( ears & 1 ) ? outP[0] : NULL, ( ears & 2 ) ? outP[1] : NULL };
		if ( quiet > 0 ) {
			quiet--;
		} else {
			for ( c = 0; c < channels; c++ ) {
				float *a = AMB_BusInput( fir, c ), *b = AMB_BusInput( fft, c );
				for ( i = 0; i < block; i++ )
					a[i] = b[i] = gain[c] * Rand();
			}
			if ( ( rs & 7 ) == 0 )
				quiet = rs >> 30;		// 0 to 3 blocks
		}
		AMB_Decode( fir, f[0], f[1] );
		AMB_Decode( fft, p[0], p[1] );
		for ( e = 0; e < 2; e++ ) {
			int silent = 1;
			if ( !f[e] )
				continue;
			for ( i = 0; i < block; i++ ) {
				peak = MAX( peak, fabs( outF[e][i] ) );
				worst = MAX( worst, fabs( outP[e][i] - outF[e][i] ) );
				silent = silent && outF[e][i] == 0.0f;
			}
			for ( i = 0; silent && i < block; i++ )
				*silentOk = *silentOk && outP[e][i] == 0.0f;
		}
	}

	for ( e = 0; e < 2; e++ ) {
		free( outF[e] );
		free( outP[e] );
	}
	AMB_FreeBus( &fir );
	AMB_FreeBus( &fft );
	AMB_FreeDecoder( &d );
	return peak > 0.0 ? worst / peak : 1.0;
}


int main( void ) {
	static const int channels[] = { 4, 9, 16, 36 };
	static const int taps[] = { 33, 100, 128, 256 };
	static const int blocks[] = { 64, 128, 256 };
	static const char *earNames[] = { "", "left", "right", "both" };
	double worstAll = 0.0;
	int c, t, b, ears, shrink;

	TestFFT();
	TestPartition();

	for ( c = 0; c < (int)ARRAY_LEN( channels ); c++ ) {
		for ( t = 0; t < (int)ARRAY_LEN( taps ); t++ ) {
			for ( b = 0; b < (int)ARRAY_LEN( blocks ); b++ ) {
				const int chosen = AMB_Partition( taps[t], channels[c], blocks[b] );
				double worst = 0.0;
				int silentOk = 1, top = 1;
				// the chosen partition (where the rule keeps the FIR, the one
				// that holds the taps), then down to a quarter of it (more parts)
				while ( top < taps[t] && top < blocks[b] )
					top *= 2;
				if ( chosen )
					top = chosen;
				for ( shrink = 1; shrink <= 4 && top / shrink * 2 >= FFT_MIN_SIZE; shrink *= 2 ) {
					for ( ears = 1; ears <= 3; ears++ ) {
						int ok;
						const double err = TestDecode( channels[c], taps[t], blocks[b], top / shrink, ears, &ok );
						Check( err <= AMB_TOLERANCE, va( "decode, %i channels, %i taps, %i frames, partition %i, %s: %.2e of the peak",
							channels[c], taps[t], blocks[b], top / shrink, earNames[ears], err ) );
						Check( ok, va( "decode, %i channels, %i taps, %i frames, partition %i, %s: not silent where the FIR is",
							channels[c], taps[t], blocks[b], top / shrink, earNames[ears] ) );
						worst = MAX( worst, err );
						silentOk = silentOk && ok;
					}
				}
				printf( "decode: %2i channels, %3i taps, %3i frames: %s %3i, largest difference %.2e of the peak%s\n",
					channels[c], taps[t], blocks[b], chosen ? "partition" : "the direct FIR's; tested at", top, worst,
					silentOk ? "" : ", NOT SILENT" );
				worstAll = MAX( worstAll, worst );
			}
		}
	}
	printf( "%s: the FFT decode within %.2e of the direct FIR's peak (limit %.0e)\n", failed ? "FAIL" : "pass", worstAll, AMB_TOLERANCE );
	return failed;
}

#endif
