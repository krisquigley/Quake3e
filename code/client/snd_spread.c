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
 * snd_spread.c -- the diffuse share of wide sources (see snd_spread.h)
 *
 * Per wide voice and sample the cost is one multiply-add per direction its
 * cap and taper reach. Per block, while any voice has added within the
 * decorrelators' length, each of the SPR_DIRS directions costs its pulses
 * (about 30) and SPR_CHANNELS multiply-adds per sample, and the order-3
 * decoder costs 16 channels by 2 ears by its taps; with no wide voice the
 * bus writes silence without filtering.
 */

#include "snd_spread.h"
#include "snd_ambisonics.h"
#include "snd_hrtfdata.h"
#include "snd_noise.h"
#include "snd_fir.h"
#include "../qcommon/qcommon.h"

#define SPR_ORDER		3
#define SPR_CHANNELS	SND_SH_CHANNELS( SPR_ORDER )
#define SPR_DIRS		24			// directions of the bus, a Fibonacci lattice
#define SPR_DECOR_MS	30.0		// length of each decorrelator
#define SPR_DENSITY		1000.0		// velvet-noise pulses per second
#define SPR_DECAY_DB	30.0		// fall of the decorrelators' envelope over their length
#define SPR_CROSSOVER_HZ	500.0	// below it a wide source stays in the direct share
#define SPR_FADE		0.05		// seconds over which s_widthDiffuse fades a voice's split out or in
#define SPR_MAX_PULSES	64
#define SPR_MAX_BLOCK	1024

typedef struct {
	int		count;
	int		pos[SPR_MAX_PULSES];	// samples of delay
	float	gain[SPR_MAX_PULSES];
} sprDecorrelator_t;

static struct {
	int					rate, block;
	int					hist;					// samples of input each decorrelator remembers
	float				fadeStep;				// of sprVoice_t.off per block: SPR_FADE's
	ambDecoder_t		dec;
	vec3_t				dir[SPR_DIRS];
	float				enc[SPR_DIRS][SPR_CHANNELS];	// Y at each direction
	float				taper;					// radians past a cap's edge that still get a share
	// the crossover: per band a first-order section, y = b ( x +- x1 ) - a y1,
	// then a second-order one with Q = 1 (third-order Butterworth)
	float				xo1Lp, xo1Hp, xo1A;
	float				xo2Lp[3], xo2Hp[3], xo2A[2];
	const sndRenderer_t	*calibrated;			// the renderer calScale is for
	float				calScale;
	sprDecorrelator_t	decor[SPR_DIRS];
	char				desc[256];
} spr;

struct sprBus_s {
	ambBus_t	*amb;
	float		scale;					// of the diffuse share (SPR_Calibrate)
	int			idle;					// samples mixed since the last SPR_Split added
	qboolean	clear;					// sig holds only zeros
	float		*sig[SPR_DIRS];			// spr.hist samples of history, then this block
	float		*y;						// one direction's decorrelated block
};


// =======================================================================
// Decorrelators
// =======================================================================

// uniform in [0, 1), from a 32-bit xorshift
static double SPR_Random( unsigned int *state ) {
	unsigned int x = *state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;
	return ( x >> 8 ) * ( 1.0 / 16777216.0 );
}


/*
================
SPR_DesignDecorrelators

Velvet noise (Karjalainen and Jarvelainen 2007), as Alary, Politis and
Valimaki (2017) use it to decorrelate: one pulse of random sign at a
random place in each segment of rate / SPR_DENSITY samples, under an
exponential envelope that falls SPR_DECAY_DB over SPR_DECOR_MS, scaled to
unit energy so a direction keeps its power. The first pulse falls in the
first segment, so the share starts within 1 ms. Each direction has its own
sequence; the seed is fixed, so the output is repeatable.
================
*/
static void SPR_DesignDecorrelators( void ) {
	const double seg = spr.rate / SPR_DENSITY;
	const int len = spr.hist + 1;
	const double tau = len / ( SPR_DECAY_DB / 20.0 * log( 10.0 ) );	// amplitude exp( -n / tau )
	unsigned int state = 0x2545f491u;
	int k, p;

	for ( k = 0; k < SPR_DIRS; k++ ) {
		sprDecorrelator_t *d = &spr.decor[k];
		double energy = 0.0, scale;
		d->count = 0;
		for ( p = 0; p < SPR_MAX_PULSES; p++ ) {
			const int pos = (int)( p * seg + SPR_Random( &state ) * ( seg - 1.0 ) );
			const float sign = SPR_Random( &state ) < 0.5 ? -1.0f : 1.0f;
			if ( pos >= len )
				break;
			d->pos[d->count] = pos;
			d->gain[d->count] = sign * (float)exp( -pos / tau );
			energy += (double)d->gain[d->count] * d->gain[d->count];
			d->count++;
		}
		scale = energy > 0.0 ? 1.0 / sqrt( energy ) : 0.0;
		for ( p = 0; p < d->count; p++ )
			d->gain[p] = (float)( d->gain[p] * scale );
	}
}


// =======================================================================
// The module
// =======================================================================

// sources spread evenly over the sphere: a Fibonacci lattice
static void SPR_LatticeDir( int v, int count, vec3_t dir ) {
	const double z = 1.0 - 2.0 * ( v + 0.5 ) / count, rho = sqrt( 1.0 - z * z );
	const double phi = v * M_PI * ( 3.0 - sqrt( 5.0 ) );	// the golden angle
	VectorSet( dir, (float)( rho * cos( phi ) ), (float)( rho * sin( phi ) ), (float)z );
}


void SPR_Shutdown( void ) {
	AMB_FreeDecoder( &spr.dec );
	Com_Memset( &spr, 0, sizeof( spr ) );
}


qboolean SPR_Init( int rate, int frameSize ) {
	const char *path = HD_Path();
	const char *error;
	int k;

	SPR_Shutdown();
	if ( !path[0] ) {
		Com_Printf( "spread: no tables file (s_hrtfData); wide sources play only their direct share\n" );
		return qfalse;
	}
	if ( frameSize <= 0 || frameSize > SPR_MAX_BLOCK || frameSize % SND_FIR_CHUNK ) {
		Com_Printf( S_COLOR_YELLOW "spread: %i-frame blocks are not a multiple of %i up to %i\n", frameSize, SND_FIR_CHUNK, SPR_MAX_BLOCK );
		return qfalse;
	}
	error = AMB_LoadDecoder( &spr.dec, path, rate, SPR_ORDER );
	if ( error ) {
		Com_Printf( S_COLOR_YELLOW "spread: %s: %s\n", path, error );
		SPR_Shutdown();
		return qfalse;
	}
	spr.rate = rate;
	spr.block = frameSize;
	spr.fadeStep = (float)frameSize / (float)( SPR_FADE * rate );
	spr.hist = (int)( SPR_DECOR_MS * 0.001 * rate ) - 1;

	for ( k = 0; k < SPR_DIRS; k++ ) {
		SPR_LatticeDir( k, SPR_DIRS, spr.dir[k] );
		SND_RealSH( SPR_ORDER, spr.dir[k], spr.enc[k] );
	}
	// a cap holding one direction on average has half-angle acos( 1 - 2 / SPR_DIRS );
	// a taper twice that reaches the neighbours of any direction
	spr.taper = 2.0f * acosf( 1.0f - 2.0f / SPR_DIRS );
	{
		// (s + 1)(s^2 + s + 1) by the bilinear transform s = (1 - z^-1) / ( K (1 + z^-1) )
		const double K = tan( M_PI * SPR_CROSSOVER_HZ / rate ), norm = 1.0 / ( 1.0 + K + K * K );
		spr.xo1Lp = (float)( K / ( 1.0 + K ) );
		spr.xo1Hp = (float)( 1.0 / ( 1.0 + K ) );
		spr.xo1A = (float)( ( K - 1.0 ) / ( K + 1.0 ) );
		spr.xo2Lp[0] = spr.xo2Lp[2] = (float)( K * K * norm );
		spr.xo2Lp[1] = (float)( 2.0 * K * K * norm );
		spr.xo2Hp[0] = spr.xo2Hp[2] = (float)norm;
		spr.xo2Hp[1] = (float)( -2.0 * norm );
		spr.xo2A[0] = (float)( 2.0 * ( K * K - 1.0 ) * norm );
		spr.xo2A[1] = (float)( ( 1.0 - K + K * K ) * norm );
	}
	SPR_DesignDecorrelators();

	Com_sprintf( spr.desc, sizeof( spr.desc ), "spread bus: %i directions, order-%i decoder of %s (%i taps), velvet-noise decorrelators of %.0f ms",
		SPR_DIRS, SPR_ORDER, COM_SkipPath( (char *)path ), spr.dec.taps, SPR_DECOR_MS );
	Com_Printf( "%s\n", spr.desc );
	return qtrue;
}


const char *SPR_Describe( void ) {
	return spr.dec.h ? spr.desc : "off";
}


// =======================================================================
// Buses
// =======================================================================

static sprBus_t *SPR_NewBus( float scale ) {
	const int span = spr.hist + spr.block;
	sprBus_t *bus;
	float *f;
	int k;

	if ( !spr.dec.h )
		return NULL;
	bus = calloc( 1, sizeof( *bus ) + sizeof( float ) * ( (size_t)SPR_DIRS * span + spr.block ) );
	if ( !bus )
		return NULL;
	bus->amb = AMB_CreateBus( &spr.dec, spr.block );
	if ( !bus->amb ) {
		free( bus );
		return NULL;
	}
	bus->scale = scale;
	bus->idle = span;
	bus->clear = qtrue;
	f = (float *)( bus + 1 );
	for ( k = 0; k < SPR_DIRS; k++, f += span )
		bus->sig[k] = f;
	bus->y = f;
	return bus;
}


void SPR_FreeBus( sprBus_t **bus ) {
	if ( !*bus )
		return;
	AMB_FreeBus( &( *bus )->amb );
	free( *bus );
	*bus = NULL;
}


// the share of each direction for a source at pose: 1 inside the cap, a
// cos^2 taper over spr.taper past its edge, normalised so the squares sum to 1
static void SPR_Weights( const srPose_t *pose, float *w ) {
	const float edge = pose->width;
	double sum = 0.0;
	int k;

	for ( k = 0; k < SPR_DIRS; k++ ) {
		const float a = acosf( Com_Clamp( -1.0f, 1.0f, DotProduct( pose->dir, spr.dir[k] ) ) );
		float f = 0.0f;
		if ( a <= edge ) {
			f = 1.0f;
		} else if ( a < edge + spr.taper ) {
			const float t = cosf( 0.5f * (float)M_PI * ( a - edge ) / spr.taper );
			f = t * t;
		}
		w[k] = f;
		sum += f;
	}
	for ( k = 0; k < SPR_DIRS; k++ )
		w[k] = sum > 0.0 ? (float)sqrt( w[k] / sum ) : 0.0f;
}


// one second-order section in transposed direct form II
static ID_INLINE float SPR_Biquad( const float *b, const float *a, float *s, float x ) {
	const float y = b[0] * x + s[0];
	s[0] = b[1] * x - a[0] * y + s[1];
	s[1] = b[2] * x - a[1] * y;
	return y;
}


// n samples of x into the crossover's two bands
static void SPR_Crossover( sprCrossover_t *v, const float *x, float *lp, float *hp, int n ) {
	int i;
	for ( i = 0; i < n; i++ ) {
		const float l = spr.xo1Lp * ( x[i] + v->x1 ) - spr.xo1A * v->lp1;
		const float h = spr.xo1Hp * ( x[i] - v->x1 ) - spr.xo1A * v->hp1;
		v->x1 = x[i];
		v->lp1 = l;
		v->hp1 = h;
		lp[i] = SPR_Biquad( spr.xo2Lp, spr.xo2A, v->lp2, l );
		hp[i] = SPR_Biquad( spr.xo2Hp, spr.xo2A, v->hp2, h );
	}
}


// the direct share r of a source of this width: SND_CapGains's g_1
static float SPR_DirectShare( float width ) {
	float g[2];
	SND_CapGains( 1, width, g );
	return g[1];
}


void SPR_Split( sprBus_t *bus, sprVoice_t *v, qboolean diffuse, const float *mono, const srPose_t *start,
		const srPose_t *end, float *direct, srPose_t *directStart, srPose_t *directEnd ) {
	const int n = spr.block;
	const float step = 1.0f / n;
	const float target = diffuse ? 0.0f : 1.0f;
	float lp[SPR_MAX_BLOCK], hp[SPR_MAX_BLOCK], w0[SPR_DIRS], w1[SPR_DIRS], r0 = 1.0f, r1 = 1.0f, dr, off0;
	srPose_t s = *start, e = *end;		// the poses the split works at
	qboolean wide;
	int k, i;

	// s_widthDiffuse hands the width between the split and the renderer over
	// SPR_FADE: switched off, the split works at the width's share 1 - off,
	// as if the source turned narrow, and the renderer plays the direct share
	// at the share off (hoa5's cap weights); switched on, the reverse. A new
	// voice starts as the cvar is.
	if ( !v->started ) {
		v->off = target;
		v->started = qtrue;
	}
	off0 = v->off;
	if ( v->off < target )
		v->off = MIN( target, v->off + spr.fadeStep );
	else if ( v->off > target )
		v->off = MAX( target, v->off - spr.fadeStep );
	s.width *= 1.0f - off0;
	e.width *= 1.0f - v->off;
	wide = s.width > 0.0f || e.width > 0.0f;

	*directStart = *start;
	*directEnd = *end;
	if ( !wide && !v->wide ) {
		// whole, at the voice's own width: 0 while s_widthDiffuse is on, the
		// renderer's (hoa5's cap weights) while it is off
		if ( direct != mono )
			Com_Memcpy( direct, mono, n * sizeof( float ) );
		v->splitWidth = 0.0f;
		v->directWidth = end->width;
		return;
	}
	// split: the direct share at the renderer's share of the width, a point
	// while s_widthDiffuse is on
	directStart->width = off0 * start->width;
	directEnd->width = v->off * end->width;
	v->splitWidth = e.width;
	v->directWidth = directEnd->width;
	if ( !v->wide )
		Com_Memset( &v->xo, 0, sizeof( v->xo ) );	// turning wide: the crossover starts from rest
	SPR_Crossover( &v->xo, mono, lp, hp, n );

	if ( wide ) {
		// turning wide, the diffuse share fades in with the crossfade below
		float d0, d1;
		r0 = SPR_DirectShare( s.width );
		r1 = SPR_DirectShare( e.width );
		d0 = v->wide ? sqrtf( MAX( 0.0f, 1.0f - r0 * r0 ) ) * bus->scale : 0.0f;
		d1 = sqrtf( MAX( 0.0f, 1.0f - r1 * r1 ) ) * bus->scale;
		SPR_Weights( &s, w0 );
		SPR_Weights( &e, w1 );
		for ( k = 0; k < SPR_DIRS; k++ ) {
			const float a0 = d0 * w0[k], a1 = d1 * w1[k], da = ( a1 - a0 ) * step;
			float *x = bus->sig[k] + spr.hist;
			if ( a0 == 0.0f && a1 == 0.0f )
				continue;
			for ( i = 0; i < n; i++ )
				x[i] += hp[i] * ( a0 + da * ( i + 1 ) );
		}
		bus->idle = 0;
		bus->clear = qfalse;
	}

	// the direct share: all below the crossover, r of the rest
	dr = ( r1 - r0 ) * step;
	if ( wide && v->wide ) {
		for ( i = 0; i < n; i++ )
			direct[i] = lp[i] + ( r0 + dr * ( i + 1 ) ) * hp[i];
	} else {
		// turning wide or narrow: the bands sum to an allpass, so crossfade
		// between the input and the split over the block
		const float t0 = wide ? 0.0f : 1.0f, dt = wide ? step : -step;
		for ( i = 0; i < n; i++ ) {
			const float split = lp[i] + ( r0 + dr * ( i + 1 ) ) * hp[i];
			direct[i] = mono[i] + ( t0 + dt * ( i + 1 ) ) * ( split - mono[i] );
		}
	}
	v->wide = wide;
}


void SPR_Mix( sprBus_t *bus, float *outL, float *outR ) {
	const int n = spr.block, hist = spr.hist;
	int k, c, i, p;

	if ( bus->idle < hist + n ) {
		// input within the decorrelators' memory: filter, encode, slide the history
		for ( k = 0; k < SPR_DIRS; k++ ) {
			const sprDecorrelator_t *d = &spr.decor[k];
			const float *x = bus->sig[k] + hist;
			float *__restrict y = bus->y;
			Com_Memset( y, 0, n * sizeof( float ) );
			for ( p = 0; p < d->count; p++ ) {
				const float g = d->gain[p];
				const float *xs = x - d->pos[p];
				for ( i = 0; i < n; i++ )
					y[i] += g * xs[i];
			}
			for ( c = 0; c < SPR_CHANNELS; c++ ) {
				const float e = spr.enc[k][c];
				float *__restrict in;
				if ( e == 0.0f )
					continue;
				in = AMB_BusInput( bus->amb, c );
				for ( i = 0; i < n; i++ )
					in[i] += e * y[i];
			}
			memmove( bus->sig[k], bus->sig[k] + n, hist * sizeof( float ) );
			Com_Memset( bus->sig[k] + hist, 0, n * sizeof( float ) );
		}
		bus->idle += n;
	} else if ( !bus->clear ) {
		// the last input has left the decorrelators: forget its history
		for ( k = 0; k < SPR_DIRS; k++ )
			Com_Memset( bus->sig[k], 0, ( hist + n ) * sizeof( float ) );
		bus->clear = qtrue;
	}
	AMB_Decode( bus->amb, outL, outR );
}


// =======================================================================
// Calibration and measurement
// =======================================================================

#define SPR_WIDTH_DIRS		32		// sources of the level measurement
#define SPR_WIDTH_WARMUP	8		// blocks before measuring
#define SPR_WIDTH_BLOCKS	128		// blocks measured

typedef struct {
	const sndRenderer_t	*r;
	int					n;			// frames per block
	void				*bus;
	sprBus_t			*spread;	// NULL: the renderer alone
	int					count;
	void				*voice[SPR_WIDTH_DIRS];
	sndPinkNoise_t		pink[SPR_WIDTH_DIRS];
	srPose_t			pose[SPR_WIDTH_DIRS];
	sprVoice_t			split[SPR_WIDTH_DIRS];
	float				*in, *direct, *l, *r1, *sumL, *sumR;	// in: [SPR_WIDTH_DIRS][n]
} sprWidthSet_t;


static void SPR_FreeWidthSet( sprWidthSet_t *s ) {
	int v;
	for ( v = 0; v < s->count; v++ )
		s->r->ReleaseVoice( &s->voice[v] );
	if ( s->bus )
		s->r->ReleaseBus( &s->bus );
	SPR_FreeBus( &s->spread );
	free( s->in );
	s->in = NULL;
	s->count = 0;
}


// count voices with their own pink noise, with a spread bus of spreadScale when it is above 0
static qboolean SPR_InitWidthSet( sprWidthSet_t *s, const sndRenderer_t *r, int frameSize, int count, float spreadScale ) {
	int v;
	Com_Memset( s, 0, sizeof( *s ) );
	s->r = r;
	s->n = frameSize;
	if ( spreadScale > 0.0f && !( s->spread = SPR_NewBus( spreadScale ) ) )
		return qfalse;
	if ( r->CreateBus && !( s->bus = r->CreateBus() ) ) {
		SPR_FreeWidthSet( s );
		return qfalse;
	}
	s->in = malloc( ( SPR_WIDTH_DIRS + 5 ) * frameSize * sizeof( float ) );
	if ( !s->in ) {
		SPR_FreeWidthSet( s );
		return qfalse;
	}
	s->direct = s->in + SPR_WIDTH_DIRS * frameSize;
	s->l = s->direct + frameSize;
	s->r1 = s->l + frameSize;
	s->sumL = s->r1 + frameSize;
	s->sumR = s->sumL + frameSize;
	for ( v = 0; v < count; v++ ) {
		s->voice[v] = r->CreateVoice( s->bus );
		if ( !s->voice[v] ) {
			SPR_FreeWidthSet( s );
			return qfalse;
		}
		s->count++;
		SND_PinkNoiseInit( &s->pink[v], 2000 + v );
	}
	return qtrue;
}


static void SPR_AddInto( const sprWidthSet_t *s ) {
	int i;
	for ( i = 0; i < s->n; i++ ) {
		s->sumL[i] += s->l[i];
		s->sumR[i] += s->r1[i];
	}
}


// one block of every voice, summed into sumL and sumR; returns the input power
static double SPR_WidthBlock( sprWidthSet_t *s ) {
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
		if ( s->spread ) {
			srPose_t ds, de;
			SPR_Split( s->spread, &s->split[v], qtrue, in, &s->pose[v], &s->pose[v], s->direct, &ds, &de );
			s->r->Process( s->voice[v], s->direct, &ds, &de, s->l, s->r1 );
		} else {
			s->r->Process( s->voice[v], in, &s->pose[v], &s->pose[v], s->l, s->r1 );
		}
		SPR_AddInto( s );
	}
	if ( s->bus ) {
		s->r->MixBus( s->bus, s->l, s->r1 );
		SPR_AddInto( s );
	}
	if ( s->spread ) {
		SPR_Mix( s->spread, s->l, s->r1 );
		SPR_AddInto( s );
	}
	return inSum;
}


/*
================
SPR_Calibrate

The diffuse share's scale for renderer r. SPR_WIDTH_DIRS sources all over
the sphere each play their own pink noise. The part of each above the
crossover plays through r as a point source, and through a spread bus of
scale 1 as a source of width 180 degrees. The scale makes the two powers
equal. Kept for r until SPR_Shutdown. 0 if r can't make the voices.
================
*/
static float SPR_Calibrate( const sndRenderer_t *r ) {
	const int n = spr.block;
	static sprCrossover_t xo[SPR_WIDTH_DIRS];
	srPose_t all, ds, de;
	sprWidthSet_t s;
	double direct = 0.0, diffuse = 0.0;
	float lp[SPR_MAX_BLOCK], *hp;
	int v, b, i;

	if ( r == spr.calibrated )
		return spr.calScale;
	if ( !SPR_InitWidthSet( &s, r, n, SPR_WIDTH_DIRS, 1.0f ) )
		return 0.0f;
	hp = s.direct;
	Com_Memset( xo, 0, sizeof( xo ) );
	for ( v = 0; v < SPR_WIDTH_DIRS; v++ ) {
		SPR_LatticeDir( v, SPR_WIDTH_DIRS, s.pose[v].dir );
		s.pose[v].width = 0.0f;
	}
	all.width = (float)M_PI;
	for ( b = 0; b < SPR_WIDTH_WARMUP + SPR_WIDTH_BLOCKS; b++ ) {
		Com_Memset( s.sumL, 0, n * sizeof( float ) );
		Com_Memset( s.sumR, 0, n * sizeof( float ) );
		for ( v = 0; v < SPR_WIDTH_DIRS; v++ ) {
			float *in = s.in + v * n;
			SND_PinkNoiseFill( &s.pink[v], in, n );
			VectorCopy( s.pose[v].dir, all.dir );
			SPR_Split( s.spread, &s.split[v], qtrue, in, &all, &all, lp, &ds, &de );	// its direct share is not used
			SPR_Crossover( &xo[v], in, lp, hp, n );
			r->Process( s.voice[v], hp, &s.pose[v], &s.pose[v], s.l, s.r1 );
			SPR_AddInto( &s );
		}
		if ( s.bus ) {
			r->MixBus( s.bus, s.l, s.r1 );
			SPR_AddInto( &s );
		}
		SPR_Mix( s.spread, s.l, s.r1 );
		if ( b < SPR_WIDTH_WARMUP )
			continue;
		for ( i = 0; i < n; i++ ) {
			direct += s.sumL[i] * s.sumL[i] + s.sumR[i] * s.sumR[i];
			diffuse += s.l[i] * s.l[i] + s.r1[i] * s.r1[i];
		}
	}
	SPR_FreeWidthSet( &s );
	spr.calibrated = r;
	spr.calScale = diffuse > 0.0 ? (float)sqrt( direct / diffuse ) : 0.0f;
	return spr.calScale;
}


sprBus_t *SPR_CreateBus( const sndRenderer_t *r ) {
	float scale;
	if ( !spr.dec.h || !r || ( scale = SPR_Calibrate( r ) ) <= 0.0f )
		return NULL;
	return SPR_NewBus( scale );
}


/*
================
SPR_WidthResponse

level: SPR_WIDTH_DIRS sources on a Fibonacci lattice, each with its own
pink noise, so their powers add. iacc: the largest |normalised cross-
correlation| of the ears within 1 ms of lag, the range of the interaural
time difference. Deterministic.
================
*/
qboolean SPR_WidthResponse( const sndRenderer_t *r, int rate, int frameSize, float width, qboolean diffuse, float *level, float *iacc ) {
	const int n = frameSize, maxLag = rate / 1000, len = SPR_WIDTH_BLOCKS * frameSize;
	sprWidthSet_t s;
	double inSum = 0.0, outSum = 0.0, ll = 0.0, rr = 0.0, best = 0.0;
	float *earL, *earR;
	int v, b, i, lag;

	float scale = 0.0f;

	*level = *iacc = 0.0f;
	if ( diffuse && ( !spr.dec.h || frameSize != spr.block || ( scale = SPR_Calibrate( r ) ) <= 0.0f ) )
		return qfalse;
	if ( !r || n <= 0 || !SPR_InitWidthSet( &s, r, frameSize, SPR_WIDTH_DIRS, scale ) )
		return qfalse;
	for ( v = 0; v < SPR_WIDTH_DIRS; v++ ) {
		SPR_LatticeDir( v, SPR_WIDTH_DIRS, s.pose[v].dir );
		s.pose[v].width = width;
	}
	for ( b = 0; b < SPR_WIDTH_WARMUP + SPR_WIDTH_BLOCKS; b++ ) {
		const double in = SPR_WidthBlock( &s );
		if ( b < SPR_WIDTH_WARMUP )
			continue;
		inSum += in;
		for ( i = 0; i < n; i++ )
			outSum += 0.5 * ( s.sumL[i] * s.sumL[i] + s.sumR[i] * s.sumR[i] );
	}
	SPR_FreeWidthSet( &s );
	*level = inSum > 0.0 ? (float)sqrt( outSum / inSum ) : 0.0f;

	if ( !SPR_InitWidthSet( &s, r, frameSize, 1, scale ) )
		return qfalse;
	earL = malloc( 2 * len * sizeof( float ) );
	if ( !earL ) {
		SPR_FreeWidthSet( &s );
		return qfalse;
	}
	earR = earL + len;
	VectorSet( s.pose[0].dir, 1.0f, 0.0f, 0.0f );
	s.pose[0].width = width;
	for ( b = 0; b < SPR_WIDTH_WARMUP + SPR_WIDTH_BLOCKS; b++ ) {
		SPR_WidthBlock( &s );
		if ( b >= SPR_WIDTH_WARMUP ) {
			Com_Memcpy( earL + ( b - SPR_WIDTH_WARMUP ) * n, s.sumL, n * sizeof( float ) );
			Com_Memcpy( earR + ( b - SPR_WIDTH_WARMUP ) * n, s.sumR, n * sizeof( float ) );
		}
	}
	SPR_FreeWidthSet( &s );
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
