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
 * snd_fft.c -- real FFTs, four signals at a time (see snd_fft.h)
 *
 * A real transform of n samples is a complex one of n / 2 points: sample
 * 2m is point m's real part and sample 2m + 1 its imaginary part, and the
 * spectrum is split into the even and odd samples' afterwards (Brigham,
 * "The Fast Fourier Transform and its Applications", 1988; the inverse
 * undoes it first). The complex transform is Stockham's autosort form (Van
 * Loan, "Computational Frameworks for the Fast Fourier Transform", 1992),
 * decimation in frequency, in radix-4 passes with a last radix-2 pass when
 * log2 of the points is odd. It reads and writes each pass in natural
 * order, so no bit reversal is needed and every access is a run of whole
 * vectors. The inverse is the forward transform with the real and
 * imaginary parts swapped on the way in and out, which in split form costs
 * nothing.
 *
 * The four signals sit in the four lanes of each vector: SSE2 on x86 and
 * x86-64, NEON on arm64, and plain C elsewhere (or with FFT_SCALAR defined).
 * All three do the same operations in the same order on each lane, with no
 * fused multiply-add, so they give the same answers bit for bit. Twiddle
 * factors are computed in double precision and rounded once.
 */

#include "snd_fft.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#if !defined( FFT_SCALAR ) && ( defined( __SSE2__ ) || defined( _M_X64 ) || ( defined( _M_IX86_FP ) && _M_IX86_FP >= 2 ) )
#define FFT_SSE
#include <emmintrin.h>
#elif !defined( FFT_SCALAR ) && ( defined( __aarch64__ ) || defined( _M_ARM64 ) )
#define FFT_NEON
#include <arm_neon.h>
#endif

#ifdef _MSC_VER
#define FFT_INLINE	__inline
#else
#define FFT_INLINE	inline
#endif

#define FFT_TWO_PI		6.28318530717958647692
#define FFT_MAX_PASSES	8		// radix-4 passes over FFT_MAX_SIZE / 2 points, and a radix-2 one

typedef struct {
	int			len;		// points in each transform this pass splits
	int			radix;		// 4 or 2
	const float	*tw;		// radix 4 with len > 4: [len / 4][w^p, w^2p, w^3p: re, im][FFT_LANES]; else NULL (all 1)
} fftPass_t;

struct fftPlan_s {
	int			n, half;	// real samples; points of the complex transform
	int			passes;
	fftPass_t	pass[FFT_MAX_PASSES];
	const float	*split;		// [half / 2 + 1][re, im][FFT_LANES]: exp( -2 pi i k / n ) for k = 0 .. half / 2
	float		*mem;
};

static float fft_zero[FFT_MAX_SIZE];	// a NULL lane's samples; never written


/*
 * Four lanes at a time. Each operation is the IEEE one on each lane.
 * FFT_Transpose turns four vectors (rows) into their columns.
 */
#if defined( FFT_SSE )

typedef __m128 fftV;
#define FFT_Load( p )		_mm_loadu_ps( p )
#define FFT_Store( p, a )	_mm_storeu_ps( p, a )
#define FFT_Add( a, b )		_mm_add_ps( a, b )
#define FFT_Sub( a, b )		_mm_sub_ps( a, b )
#define FFT_Mul( a, b )		_mm_mul_ps( a, b )
#define FFT_Transpose( r0, r1, r2, r3 )	_MM_TRANSPOSE4_PS( r0, r1, r2, r3 )

#elif defined( FFT_NEON )

typedef float32x4_t fftV;
#define FFT_Load( p )		vld1q_f32( p )
#define FFT_Store( p, a )	vst1q_f32( p, a )
#define FFT_Add( a, b )		vaddq_f32( a, b )
#define FFT_Sub( a, b )		vsubq_f32( a, b )
#define FFT_Mul( a, b )		vmulq_f32( a, b )
#define FFT_Transpose( r0, r1, r2, r3 ) do { \
	const float32x4x2_t t01 = vtrnq_f32( r0, r1 ), t23 = vtrnq_f32( r2, r3 ); \
	r0 = vcombine_f32( vget_low_f32( t01.val[0] ), vget_low_f32( t23.val[0] ) ); \
	r1 = vcombine_f32( vget_low_f32( t01.val[1] ), vget_low_f32( t23.val[1] ) ); \
	r2 = vcombine_f32( vget_high_f32( t01.val[0] ), vget_high_f32( t23.val[0] ) ); \
	r3 = vcombine_f32( vget_high_f32( t01.val[1] ), vget_high_f32( t23.val[1] ) ); \
} while ( 0 )

#else

typedef struct { float f[FFT_LANES]; } fftV;
#define FFT_LANEWISE( op )	int i; for ( i = 0; i < FFT_LANES; i++ ) { op; }
static FFT_INLINE fftV FFT_Load( const float *p ) { fftV r; FFT_LANEWISE( r.f[i] = p[i] ) return r; }
static FFT_INLINE void FFT_Store( float *p, fftV a ) { FFT_LANEWISE( p[i] = a.f[i] ) }
static FFT_INLINE fftV FFT_Add( fftV a, fftV b ) { fftV r; FFT_LANEWISE( r.f[i] = a.f[i] + b.f[i] ) return r; }
static FFT_INLINE fftV FFT_Sub( fftV a, fftV b ) { fftV r; FFT_LANEWISE( r.f[i] = a.f[i] - b.f[i] ) return r; }
static FFT_INLINE fftV FFT_Mul( fftV a, fftV b ) { fftV r; FFT_LANEWISE( r.f[i] = a.f[i] * b.f[i] ) return r; }
static FFT_INLINE void FFT_TransposeV( fftV *r0, fftV *r1, fftV *r2, fftV *r3 ) {
	fftV *r[4];
	float m[4][4];
	int i, j;
	r[0] = r0; r[1] = r1; r[2] = r2; r[3] = r3;
	for ( i = 0; i < 4; i++ ) {
		for ( j = 0; j < 4; j++ )
			m[i][j] = r[i]->f[j];
	}
	for ( i = 0; i < 4; i++ ) {
		for ( j = 0; j < 4; j++ )
			r[i]->f[j] = m[j][i];
	}
}
#define FFT_Transpose( r0, r1, r2, r3 )	FFT_TransposeV( &( r0 ), &( r1 ), &( r2 ), &( r3 ) )

#endif


// =======================================================================
// Plans
// =======================================================================

// exp( -2 pi i k / n ), exact at each quarter turn: the angle is reduced to
// within one quarter before the sine and cosine
static void FFT_Twiddle( long k, long n, double *re, double *im ) {
	const long quarter = ( 4 * ( k % n ) ) / n, rest = 4 * ( k % n ) - quarter * n;
	const double a = FFT_TWO_PI * rest / ( 4.0 * n ), c = cos( a ), s = sin( a );
	double cr, ci;		// exp( +i angle )
	switch ( quarter ) {
	case 0:		cr = c;		ci = s;		break;
	case 1:		cr = -s;	ci = c;		break;
	case 2:		cr = -c;	ci = -s;	break;
	default:	cr = s;		ci = -c;	break;
	}
	*re = cr;
	*im = -ci;
}

static float *FFT_Broadcast( float *f, double x ) {
	int l;
	for ( l = 0; l < FFT_LANES; l++ )
		*f++ = (float)x;
	return f;
}


fftPlan_t *FFT_NewPlan( int n ) {
	fftPlan_t *plan;
	size_t floats = 0;
	float *f;
	int len, i, p, k;

	if ( n < FFT_MIN_SIZE || n > FFT_MAX_SIZE || ( n & ( n - 1 ) ) )
		return NULL;
	plan = calloc( 1, sizeof( *plan ) );
	if ( !plan )
		return NULL;
	plan->n = n;
	plan->half = n / 2;
	for ( len = plan->half; len > 1; len /= plan->pass[plan->passes - 1].radix ) {
		fftPass_t *pass = &plan->pass[plan->passes++];
		pass->len = len;
		pass->radix = ( len == 2 ) ? 2 : 4;
		if ( len > 4 )
			floats += (size_t)( len / 4 ) * 6 * FFT_LANES;
	}
	floats += (size_t)( plan->half / 2 + 1 ) * 2 * FFT_LANES;

	plan->mem = f = malloc( floats * sizeof( float ) );
	if ( !f ) {
		free( plan );
		return NULL;
	}
	for ( i = 0; i < plan->passes; i++ ) {
		fftPass_t *pass = &plan->pass[i];
		if ( pass->len <= 4 )
			continue;		// all its twiddle factors are 1
		pass->tw = f;
		for ( p = 0; p < pass->len / 4; p++ ) {
			for ( k = 1; k <= 3; k++ ) {
				double re, im;
				FFT_Twiddle( (long)k * p, pass->len, &re, &im );
				f = FFT_Broadcast( f, re );
				f = FFT_Broadcast( f, im );
			}
		}
	}
	plan->split = f;
	for ( k = 0; k <= plan->half / 2; k++ ) {
		double re, im;
		FFT_Twiddle( k, n, &re, &im );
		f = FFT_Broadcast( f, re );
		f = FFT_Broadcast( f, im );
	}
	return plan;
}


void FFT_FreePlan( fftPlan_t **plan ) {
	if ( *plan )
		free( ( *plan )->mem );
	free( *plan );
	*plan = NULL;
}


int FFT_Size( const fftPlan_t *plan ) {
	return plan->n;
}


// two buffers of the complex transform, each [re, im][half][FFT_LANES]
int FFT_WorkFloats( const fftPlan_t *plan ) {
	return 2 * 2 * plan->half * FFT_LANES;
}


// =======================================================================
// The complex transform
// =======================================================================

/*
One radix-4 pass: s transforms of len points each, point p of transform q at
q + s p (in vectors), become 4 s transforms of len / 4 points. With
m = len / 4 and w = exp( -2 pi i / len ), point p's four inputs a0 to a3 at
p, p + m, p + 2m and p + 3m give, at 4p to 4p + 3,

	b0 = ( a0 + a2 ) + ( a1 + a3 )
	b1 = ( ( a0 - a2 ) - i ( a1 - a3 ) ) w^p
	b2 = ( ( a0 + a2 ) - ( a1 + a3 ) ) w^2p
	b3 = ( ( a0 - a2 ) + i ( a1 - a3 ) ) w^3p

so that each new transform holds every fourth frequency of the old one, and
after the last pass point k is frequency k.
*/
static void FFT_Pass4( const fftPass_t *pass, int s, const float *xr, const float *xi, float *yr, float *yi ) {
	const int m = pass->len / 4, step = s * FFT_LANES, quarter = m * step;
	const float *tw = pass->tw;
	int p, q;

	for ( p = 0; p < m; p++, tw += 6 * FFT_LANES ) {
		const float *ar = xr + p * step, *ai = xi + p * step;
		float *br = yr + 4 * p * step, *bi = yi + 4 * p * step;
		const fftV w1r = FFT_Load( tw ), w1i = FFT_Load( tw + FFT_LANES );
		const fftV w2r = FFT_Load( tw + 2 * FFT_LANES ), w2i = FFT_Load( tw + 3 * FFT_LANES );
		const fftV w3r = FFT_Load( tw + 4 * FFT_LANES ), w3i = FFT_Load( tw + 5 * FFT_LANES );
		for ( q = 0; q < step; q += FFT_LANES ) {
			const fftV a0r = FFT_Load( ar + q ), a0i = FFT_Load( ai + q );
			const fftV a1r = FFT_Load( ar + q + quarter ), a1i = FFT_Load( ai + q + quarter );
			const fftV a2r = FFT_Load( ar + q + 2 * quarter ), a2i = FFT_Load( ai + q + 2 * quarter );
			const fftV a3r = FFT_Load( ar + q + 3 * quarter ), a3i = FFT_Load( ai + q + 3 * quarter );
			const fftV t0r = FFT_Add( a0r, a2r ), t0i = FFT_Add( a0i, a2i );
			const fftV t1r = FFT_Sub( a0r, a2r ), t1i = FFT_Sub( a0i, a2i );
			const fftV t2r = FFT_Add( a1r, a3r ), t2i = FFT_Add( a1i, a3i );
			const fftV dr = FFT_Sub( a1r, a3r ), di = FFT_Sub( a1i, a3i );
			// -i d is ( di, -dr )
			const fftV c1r = FFT_Add( t1r, di ), c1i = FFT_Sub( t1i, dr );
			const fftV c2r = FFT_Sub( t0r, t2r ), c2i = FFT_Sub( t0i, t2i );
			const fftV c3r = FFT_Sub( t1r, di ), c3i = FFT_Add( t1i, dr );
			FFT_Store( br + q, FFT_Add( t0r, t2r ) );
			FFT_Store( bi + q, FFT_Add( t0i, t2i ) );
			FFT_Store( br + q + step, FFT_Sub( FFT_Mul( c1r, w1r ), FFT_Mul( c1i, w1i ) ) );
			FFT_Store( bi + q + step, FFT_Add( FFT_Mul( c1r, w1i ), FFT_Mul( c1i, w1r ) ) );
			FFT_Store( br + q + 2 * step, FFT_Sub( FFT_Mul( c2r, w2r ), FFT_Mul( c2i, w2i ) ) );
			FFT_Store( bi + q + 2 * step, FFT_Add( FFT_Mul( c2r, w2i ), FFT_Mul( c2i, w2r ) ) );
			FFT_Store( br + q + 3 * step, FFT_Sub( FFT_Mul( c3r, w3r ), FFT_Mul( c3i, w3i ) ) );
			FFT_Store( bi + q + 3 * step, FFT_Add( FFT_Mul( c3r, w3i ), FFT_Mul( c3i, w3r ) ) );
		}
	}
}

// the last radix-4 pass, when log2 of the points is even: s transforms of
// 4 points, whose twiddle factors are all 1
static void FFT_Pass4Last( int s, const float *xr, const float *xi, float *yr, float *yi ) {
	const int step = s * FFT_LANES;
	int q;
	for ( q = 0; q < step; q += FFT_LANES ) {
		const fftV a0r = FFT_Load( xr + q ), a0i = FFT_Load( xi + q );
		const fftV a1r = FFT_Load( xr + q + step ), a1i = FFT_Load( xi + q + step );
		const fftV a2r = FFT_Load( xr + q + 2 * step ), a2i = FFT_Load( xi + q + 2 * step );
		const fftV a3r = FFT_Load( xr + q + 3 * step ), a3i = FFT_Load( xi + q + 3 * step );
		const fftV t0r = FFT_Add( a0r, a2r ), t0i = FFT_Add( a0i, a2i );
		const fftV t1r = FFT_Sub( a0r, a2r ), t1i = FFT_Sub( a0i, a2i );
		const fftV t2r = FFT_Add( a1r, a3r ), t2i = FFT_Add( a1i, a3i );
		const fftV dr = FFT_Sub( a1r, a3r ), di = FFT_Sub( a1i, a3i );
		FFT_Store( yr + q, FFT_Add( t0r, t2r ) );
		FFT_Store( yi + q, FFT_Add( t0i, t2i ) );
		FFT_Store( yr + q + step, FFT_Add( t1r, di ) );
		FFT_Store( yi + q + step, FFT_Sub( t1i, dr ) );
		FFT_Store( yr + q + 2 * step, FFT_Sub( t0r, t2r ) );
		FFT_Store( yi + q + 2 * step, FFT_Sub( t0i, t2i ) );
		FFT_Store( yr + q + 3 * step, FFT_Sub( t1r, di ) );
		FFT_Store( yi + q + 3 * step, FFT_Add( t1i, dr ) );
	}
}

// the last pass when log2 of the points is odd: s transforms of 2 points
static void FFT_Pass2( int s, const float *xr, const float *xi, float *yr, float *yi ) {
	const int step = s * FFT_LANES;
	int q;
	for ( q = 0; q < step; q += FFT_LANES ) {
		const fftV a0r = FFT_Load( xr + q ), a0i = FFT_Load( xi + q );
		const fftV a1r = FFT_Load( xr + q + step ), a1i = FFT_Load( xi + q + step );
		FFT_Store( yr + q, FFT_Add( a0r, a1r ) );
		FFT_Store( yi + q, FFT_Add( a0i, a1i ) );
		FFT_Store( yr + q + step, FFT_Sub( a0r, a1r ) );
		FFT_Store( yi + q + step, FFT_Sub( a0i, a1i ) );
	}
}

// the transform of the points in ( ar, ai ), with ( br, bi ) to work in;
// the result is in the pair *outR, *outI points to
static void FFT_Complex( const fftPlan_t *plan, float *ar, float *ai, float *br, float *bi, float **outR, float **outI ) {
	int i;
	for ( i = 0; i < plan->passes; i++ ) {
		const fftPass_t *pass = &plan->pass[i];
		const int s = plan->half / pass->len;
		float *t;
		if ( pass->tw )
			FFT_Pass4( pass, s, ar, ai, br, bi );
		else if ( pass->radix == 4 )
			FFT_Pass4Last( s, ar, ai, br, bi );
		else
			FFT_Pass2( s, ar, ai, br, bi );
		t = ar; ar = br; br = t;
		t = ai; ai = bi; bi = t;
	}
	*outR = ar;
	*outI = ai;
}


// =======================================================================
// Real transforms
// =======================================================================

void FFT_Forward( const fftPlan_t *plan, const float *const in[FFT_LANES], float *re, float *im, float *work ) {
	const int half = plan->half, count = half * FFT_LANES;
	const float *x0 = in[0] ? in[0] : fft_zero, *x1 = in[1] ? in[1] : fft_zero;
	const float *x2 = in[2] ? in[2] : fft_zero, *x3 = in[3] ? in[3] : fft_zero;
	float *zr = work, *zi = work + count;
	int m, k;

	// point m of lane l is sample 2m + i sample 2m + 1
	for ( m = 0; m < half; m += 2 ) {
		fftV r0 = FFT_Load( x0 + 2 * m ), r1 = FFT_Load( x1 + 2 * m );
		fftV r2 = FFT_Load( x2 + 2 * m ), r3 = FFT_Load( x3 + 2 * m );
		FFT_Transpose( r0, r1, r2, r3 );
		FFT_Store( zr + m * FFT_LANES, r0 );
		FFT_Store( zi + m * FFT_LANES, r1 );
		FFT_Store( zr + ( m + 1 ) * FFT_LANES, r2 );
		FFT_Store( zi + ( m + 1 ) * FFT_LANES, r3 );
	}
	FFT_Complex( plan, zr, zi, work + 2 * count, work + 3 * count, &zr, &zi );

	/*
	The split, for k and j = half - k together, with W = exp( -2 pi i k / n ):
	S = Z[k] + conj Z[j] and D = Z[k] - conj Z[j] are twice the even and
	odd samples' spectra (the odd times i), so with T = -i W D,
	X[k] = ( S + T ) / 2 and X[j] = conj( S - T ) / 2. The halves are left
	to FFT_FilterSpectra's scale.
	*/
	{
		const fftV a = FFT_Load( zr ), b = FFT_Load( zi );
		const fftV dc = FFT_Add( a, b ), ny = FFT_Sub( a, b );
		FFT_Store( re, FFT_Add( dc, dc ) );
		FFT_Store( im, FFT_Add( ny, ny ) );
	}
	for ( k = 1; k <= half / 2; k++ ) {
		const int ko = k * FFT_LANES, jo = ( half - k ) * FFT_LANES;
		const fftV wr = FFT_Load( plan->split + 2 * ko ), wi = FFT_Load( plan->split + 2 * ko + FFT_LANES );
		const fftV zkr = FFT_Load( zr + ko ), zki = FFT_Load( zi + ko );
		const fftV zjr = FFT_Load( zr + jo ), zji = FFT_Load( zi + jo );
		const fftV sr = FFT_Add( zkr, zjr ), si = FFT_Sub( zki, zji );
		const fftV dr = FFT_Sub( zkr, zjr ), di = FFT_Add( zki, zji );
		const fftV tr = FFT_Add( FFT_Mul( wr, di ), FFT_Mul( wi, dr ) );
		const fftV ti = FFT_Sub( FFT_Mul( wi, di ), FFT_Mul( wr, dr ) );
		FFT_Store( re + ko, FFT_Add( sr, tr ) );
		FFT_Store( im + ko, FFT_Add( si, ti ) );
		FFT_Store( re + jo, FFT_Sub( sr, tr ) );
		FFT_Store( im + jo, FFT_Sub( ti, si ) );
	}
}


void FFT_Inverse( const fftPlan_t *plan, const float *re, const float *im, float *const out[FFT_LANES], int first, float *work ) {
	const int half = plan->half, count = half * FFT_LANES;
	float *zr = work, *zi = work + count;
	float *o0 = out[0], *o1 = out[1], *o2 = out[2], *o3 = out[3];
	int m, k;

	/*
	The split undone: with S = X[k] + conj X[j], D = X[k] - conj X[j] and
	U = i conj( W ) D, Z[k] = S + U and Z[j] = conj( S - U ) are twice the
	points whose inverse transform is sample 2m + i sample 2m + 1.
	*/
	{
		const fftV dc = FFT_Load( re ), ny = FFT_Load( im );
		FFT_Store( zr, FFT_Add( dc, ny ) );
		FFT_Store( zi, FFT_Sub( dc, ny ) );
	}
	for ( k = 1; k <= half / 2; k++ ) {
		const int ko = k * FFT_LANES, jo = ( half - k ) * FFT_LANES;
		const fftV wr = FFT_Load( plan->split + 2 * ko ), wi = FFT_Load( plan->split + 2 * ko + FFT_LANES );
		const fftV xkr = FFT_Load( re + ko ), xki = FFT_Load( im + ko );
		const fftV xjr = FFT_Load( re + jo ), xji = FFT_Load( im + jo );
		const fftV sr = FFT_Add( xkr, xjr ), si = FFT_Sub( xki, xji );
		const fftV dr = FFT_Sub( xkr, xjr ), di = FFT_Add( xki, xji );
		const fftV ur = FFT_Sub( FFT_Mul( wi, dr ), FFT_Mul( wr, di ) );
		const fftV ui = FFT_Add( FFT_Mul( wr, dr ), FFT_Mul( wi, di ) );
		FFT_Store( zr + ko, FFT_Add( sr, ur ) );
		FFT_Store( zi + ko, FFT_Add( si, ui ) );
		FFT_Store( zr + jo, FFT_Sub( sr, ur ) );
		FFT_Store( zi + jo, FFT_Sub( ui, si ) );
	}

	// the inverse transform: the forward one with re and im swapped
	FFT_Complex( plan, zi, zr, work + 3 * count, work + 2 * count, &zi, &zr );

	// sample 2m into out[l][2m - first], indexed from out[l] itself: a pointer
	// before the start of the caller's array would be undefined behaviour
	for ( m = first / 2; m < half; m += 2 ) {
		const int i = 2 * m - first;
		fftV r0 = FFT_Load( zr + m * FFT_LANES ), r1 = FFT_Load( zi + m * FFT_LANES );
		fftV r2 = FFT_Load( zr + ( m + 1 ) * FFT_LANES ), r3 = FFT_Load( zi + ( m + 1 ) * FFT_LANES );
		FFT_Transpose( r0, r1, r2, r3 );
		FFT_Store( o0 + i, r0 );
		FFT_Store( o1 + i, r1 );
		FFT_Store( o2 + i, r2 );
		FFT_Store( o3 + i, r3 );
	}
}


void FFT_MulAdd( const fftPlan_t *plan, const float *xr, const float *xi, const float *hr, const float *hi, float *yr, float *yi ) {
	const int count = plan->half * FFT_LANES;
	int k;
	// bin 0: DC and Nyquist, each real
	FFT_Store( yr, FFT_Add( FFT_Load( yr ), FFT_Mul( FFT_Load( xr ), FFT_Load( hr ) ) ) );
	FFT_Store( yi, FFT_Add( FFT_Load( yi ), FFT_Mul( FFT_Load( xi ), FFT_Load( hi ) ) ) );
	for ( k = FFT_LANES; k < count; k += FFT_LANES ) {
		const fftV ar = FFT_Load( xr + k ), ai = FFT_Load( xi + k );
		const fftV br = FFT_Load( hr + k ), bi = FFT_Load( hi + k );
		FFT_Store( yr + k, FFT_Add( FFT_Load( yr + k ), FFT_Sub( FFT_Mul( ar, br ), FFT_Mul( ai, bi ) ) ) );
		FFT_Store( yi + k, FFT_Add( FFT_Load( yi + k ), FFT_Add( FFT_Mul( ar, bi ), FFT_Mul( ai, br ) ) ) );
	}
}


/*
FFT_Forward gives twice the spectrum and FFT_Inverse n times the signal, so a
filter's spectrum is scaled by 1 / 2n, a power of two: no rounding. Each bin
is a direct sum over the taps, with the angles from a table of the n turns.
*/
int FFT_FilterSpectra( const fftPlan_t *plan, const float *const h[FFT_LANES], int taps, float *re, float *im ) {
	const int n = plan->n, half = plan->half;
	const double scale = 1.0 / ( 2.0 * n );
	double *c = malloc( sizeof( double ) * 2 * n ), *s;
	int l, k, t;

	memset( re, 0, sizeof( float ) * half * FFT_LANES );
	memset( im, 0, sizeof( float ) * half * FFT_LANES );
	if ( !c )
		return 0;
	s = c + n;
	for ( k = 0; k < n; k++ )
		FFT_Twiddle( k, n, &c[k], &s[k] );
	if ( taps > n )
		taps = n;
	for ( l = 0; l < FFT_LANES; l++ ) {
		if ( !h[l] )
			continue;
		for ( k = 0; k <= half; k++ ) {
			double sr = 0.0, si = 0.0;
			for ( t = 0; t < taps; t++ ) {
				const int a = (int)( ( (long)k * t ) % n );
				sr += h[l][t] * c[a];
				si += h[l][t] * s[a];
			}
			if ( k == 0 ) {
				re[l] = (float)( sr * scale );
			} else if ( k == half ) {
				im[l] = (float)( sr * scale );
			} else {
				re[k * FFT_LANES + l] = (float)( sr * scale );
				im[k * FFT_LANES + l] = (float)( si * scale );
			}
		}
	}
	free( c );
	return 1;
}
