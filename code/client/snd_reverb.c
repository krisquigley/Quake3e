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
 * snd_reverb.c -- the late tail (see snd_reverb.h)
 *
 * RVB_LINES delay lines of prime lengths between 20 and 60 ms feed back
 * through a Hadamard matrix scaled to be orthogonal, so the network loses
 * nothing but what each line's filter takes. That filter's gain in band b
 * is g = 10^(-3 L / (T fs)) for a line of L samples, so every path through
 * the network falls by 60 dB in T seconds. It is the middle band's gain
 * times a low shelf at SND_XOVER_LOW and a high shelf at SND_XOVER_HIGH,
 * second-order with the steepest slope that has no bump (Bristow-Johnson's
 * audio EQ cookbook, shelf slope S = 1). Each shelf's gain moves
 * monotonically from 0 Hz to Nyquist, so the filter's gain never exceeds
 * its largest band's, which is below 1, and the network is stable at every
 * setting.
 *
 * The send goes into every line, with signs and scaled by
 * 1 / sqrt( RVB_LINES ), through the same kind of filter, whose gain per
 * band sets the level. With the lines' outputs uncorrelated and of equal
 * power, the matrix spreads each line's power
 * evenly over its outputs, and the steady mean square of each output over
 * the send's is
 *
 *     E = mean( g^2 ) / sum( 1 - g^2 )
 *
 * over the lines, so an input gain of sqrt( level / E ) gives the level.
 * The tail's outputs are four of the matrix's: rows 0 to 3 of a Hadamard
 * matrix are orthogonal, so W, X, Y and Z are uncorrelated and of equal
 * power.
 */

#include "snd_reverb.h"

#define RVB_LINES		16			// a power of 2, for the Hadamard matrix
#define RVB_NORM		0.25f		// 1 / sqrt( RVB_LINES ): the matrix's scale, and the send's into each line
#define RVB_GLIDE_TIME	0.25f		// s
#define RVB_MIN_GAIN	1e-4f		// a band's gain over the largest band's, at least (-80 dB): a shelf can't reach 0
#define RVB_SILENCE		1e-12f		// mean square of the lines (-120 dB) below which a tail with no send has ended
#define RVB_MAX_XOVER	0.45f		// of the rate: the high shelf's corner, at most

// the lines' lengths in ms, spread geometrically from 20 to 60 ms, each
// made the next prime number of samples at the rate, so no two share a factor
static const float rvb_lineMs[RVB_LINES] = {
	20.0f, 21.5f, 23.2f, 24.9f, 26.8f, 28.8f, 31.0f, 33.4f, 35.9f, 38.7f, 41.6f, 44.8f, 48.2f, 51.8f, 55.8f, 60.0f
};
// the send's sign into each line
static const float rvb_sendSign[RVB_LINES] = {
	1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f, -1.0f, -1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f
};

// a biquad, transposed direct form II
typedef struct {
	float	b0, b1, b2, a1, a2;
	float	z1, z2;
} rvbShelf_t;

// where a shelf turns: cos( w0 ), and alpha for a slope of 1
typedef struct {
	float	cosine, alpha;
} rvbCorner_t;

// a gain per band: the middle band's, times a low shelf and a high shelf
// whose gains at 0 Hz and at Nyquist are the outer bands' over the middle's
typedef struct {
	float		mid;
	rvbShelf_t	low, high;
} rvbBands_t;

struct rvbTail_s {
	float		rate;
	rvbCorner_t	cornerLow, cornerHigh;
	int			length[RVB_LINES];
	int			longest;
	int			pos[RVB_LINES];
	float		*line[RVB_LINES];
	rvbBands_t	loss[RVB_LINES];			// each line's gain per pass
	rvbBands_t	send;						// the send's gain into the lines
	float		sendMid;					// send.mid reached at the end of the last block
	rvbParams_t	target, current;
	qboolean	ringing;
	int			quiet;						// samples since the last send
};


static int RVB_NextPrime( int n ) {
	int d;
	for ( ;; n++ ) {
		for ( d = 2; d * d <= n; d++ ) {
			if ( n % d == 0 )
				break;
		}
		if ( d * d > n )
			return n;
	}
}


static void RVB_Corner( rvbCorner_t *c, float freq, float rate ) {
	const float w0 = 2.0f * M_PI * freq / rate;
	c->cosine = cosf( w0 );
	c->alpha = sinf( w0 ) * 0.70710678f;		// sin( w0 ) / 2 * sqrt( 2 ), for S = 1
}


// the shelf's coefficients over a0 (keeps its state)
static void RVB_SetShelf( rvbShelf_t *s, float b0, float b1, float b2, float a0, float a1, float a2 ) {
	s->b0 = b0 / a0;
	s->b1 = b1 / a0;
	s->b2 = b2 / a0;
	s->a1 = a1 / a0;
	s->a2 = a2 / a0;
}


// gain g at 0 Hz, 1 at Nyquist and sqrt( g ) at the corner
static void RVB_LowShelf( rvbShelf_t *s, float g, const rvbCorner_t *c ) {
	const float A = sqrtf( g ), p = A + 1.0f, m = A - 1.0f, k = 2.0f * sqrtf( A ) * c->alpha;
	RVB_SetShelf( s, A * ( p - m * c->cosine + k ), 2.0f * A * ( m - p * c->cosine ), A * ( p - m * c->cosine - k ),
		p + m * c->cosine + k, -2.0f * ( m + p * c->cosine ), p + m * c->cosine - k );
}


// gain 1 at 0 Hz, g at Nyquist and sqrt( g ) at the corner
static void RVB_HighShelf( rvbShelf_t *s, float g, const rvbCorner_t *c ) {
	const float A = sqrtf( g ), p = A + 1.0f, m = A - 1.0f, k = 2.0f * sqrtf( A ) * c->alpha;
	RVB_SetShelf( s, A * ( p + m * c->cosine + k ), -2.0f * A * ( m + p * c->cosine ), A * ( p + m * c->cosine - k ),
		p - m * c->cosine + k, 2.0f * ( m - p * c->cosine ), p - m * c->cosine - k );
}


static ID_INLINE float RVB_Shelf( rvbShelf_t *s, float x ) {
	const float y = s->b0 * x + s->z1;
	s->z1 = s->b1 * x - s->a1 * y + s->z2;
	s->z2 = s->b2 * x - s->a2 * y;
	return y;
}


// sets f to the gains g per band (keeps the shelves' states)
static void RVB_SetBands( const rvbTail_t *t, rvbBands_t *f, const float *g ) {
	const float top = MAX( MAX( g[0], g[1] ), g[2] );
	float least, mid;
	if ( top <= 0.0f ) {
		f->mid = 0.0f;
		RVB_LowShelf( &f->low, 1.0f, &t->cornerLow );
		RVB_HighShelf( &f->high, 1.0f, &t->cornerHigh );
		return;
	}
	least = RVB_MIN_GAIN * top;
	mid = MAX( g[1], least );
	f->mid = mid;
	RVB_LowShelf( &f->low, MAX( g[0], least ) / mid, &t->cornerLow );
	RVB_HighShelf( &f->high, MAX( g[2], least ) / mid, &t->cornerHigh );
}


// the lines' and the send's filters for the current parameters
static void RVB_SetFilters( rvbTail_t *t ) {
	float loss[RVB_LINES][SND_BANDS], send[SND_BANDS];
	int i, b;

	for ( b = 0; b < SND_BANDS; b++ ) {
		double kept = 0.0, lost = 0.0;
		for ( i = 0; i < RVB_LINES; i++ ) {
			const float g = powf( 10.0f, -3.0f * t->length[i] / ( t->current.decay[b] * t->rate ) );
			loss[i][b] = g;
			kept += g * g;
			lost += 1.0 - g * g;
		}
		// the level over E, the network's steady gain (see the top of the file)
		send[b] = t->current.level[b] > 0.0f ? sqrtf( t->current.level[b] * lost / ( kept / RVB_LINES ) ) : 0.0f;
	}
	for ( i = 0; i < RVB_LINES; i++ )
		RVB_SetBands( t, &t->loss[i], loss[i] );
	RVB_SetBands( t, &t->send, send );
}


// x moved a share of the way to target, and onto it once within 0.01%
static float RVB_Toward( float x, float target, float share ) {
	x += share * ( target - x );
	return fabsf( target - x ) <= 1e-4f * fabsf( target ) + 1e-9f ? target : x;
}


// the next block's parameters, gliding towards the target over n samples
static void RVB_Glide( rvbTail_t *t, int n ) {
	const float share = 1.0f - expf( -n / ( t->rate * RVB_GLIDE_TIME ) );
	int b;
	if ( !memcmp( &t->current, &t->target, sizeof( t->current ) ) )
		return;
	for ( b = 0; b < SND_BANDS; b++ ) {
		t->current.decay[b] = RVB_Toward( t->current.decay[b], t->target.decay[b], share );
		t->current.level[b] = RVB_Toward( t->current.level[b], t->target.level[b], share );
	}
	RVB_SetFilters( t );
}


// in place: the Hadamard transform of v, scaled to be orthogonal
static ID_INLINE void RVB_Hadamard( float *v ) {
	int h, i, j;
	for ( h = 1; h < RVB_LINES; h <<= 1 ) {
		for ( i = 0; i < RVB_LINES; i += 2 * h ) {
			for ( j = i; j < i + h; j++ ) {
				const float a = v[j], b = v[j + h];
				v[j] = a + b;
				v[j + h] = a - b;
			}
		}
	}
	for ( i = 0; i < RVB_LINES; i++ )
		v[i] *= RVB_NORM;
}


rvbTail_t *RVB_Create( float rate ) {
	rvbTail_t *t;
	int lengths[RVB_LINES], total = 0, i;
	float *mem;

	for ( i = 0; i < RVB_LINES; i++ ) {
		lengths[i] = RVB_NextPrime( (int)ceilf( rvb_lineMs[i] * 0.001f * rate ) );
		total += lengths[i];
	}
	t = malloc( sizeof( *t ) );
	mem = malloc( sizeof( float ) * total );
	if ( !t || !mem ) {
		free( t );
		free( mem );
		return NULL;
	}
	Com_Memset( t, 0, sizeof( *t ) );
	t->rate = rate;
	RVB_Corner( &t->cornerLow, SND_XOVER_LOW, rate );
	RVB_Corner( &t->cornerHigh, MIN( SND_XOVER_HIGH, RVB_MAX_XOVER * rate ), rate );
	for ( i = 0; i < RVB_LINES; i++ ) {
		t->length[i] = lengths[i];
		t->longest = MAX( t->longest, lengths[i] );
		t->line[i] = mem;
		mem += lengths[i];
	}
	for ( i = 0; i < SND_BANDS; i++ )
		t->target.decay[i] = RVB_MIN_DECAY;
	RVB_Reset( t );
	return t;
}


void RVB_Free( rvbTail_t **tail ) {
	if ( !*tail )
		return;
	free( ( *tail )->line[0] );
	free( *tail );
	*tail = NULL;
}


void RVB_Set( rvbTail_t *t, const rvbParams_t *p ) {
	int b;
	for ( b = 0; b < SND_BANDS; b++ ) {
		t->target.decay[b] = Com_Clamp( RVB_MIN_DECAY, RVB_MAX_DECAY, p->decay[b] );
		t->target.level[b] = MAX( p->level[b], 0.0f );
	}
	if ( !t->ringing ) {
		t->current = t->target;
		RVB_SetFilters( t );
		t->sendMid = t->send.mid;
	}
}


void RVB_Reset( rvbTail_t *t ) {
	int i;
	for ( i = 0; i < RVB_LINES; i++ ) {
		Com_Memset( t->line[i], 0, sizeof( float ) * t->length[i] );
		t->pos[i] = 0;
	}
	Com_Memset( t->loss, 0, sizeof( t->loss ) );
	Com_Memset( &t->send, 0, sizeof( t->send ) );
	t->current = t->target;
	RVB_SetFilters( t );
	t->sendMid = t->send.mid;
	t->ringing = qfalse;
	t->quiet = 0;
}


qboolean RVB_Ringing( const rvbTail_t *t ) {
	return t->ringing;
}


void RVB_Process( rvbTail_t *t, const float *in, int n, float *const *out ) {
	double sent = 0.0, held = 0.0;
	float mid, step;
	int i, j;

	if ( in && ( t->send.mid > 0.0f || t->sendMid > 0.0f ) ) {		// with no level, a send is silence
		for ( j = 0; j < n; j++ )
			sent += in[j] * in[j];
	}
	if ( !t->ringing ) {
		if ( sent == 0.0 )
			return;
		t->ringing = qtrue;		// from silence: the filters are already at the target
	} else {
		RVB_Glide( t, n );
	}

	mid = t->sendMid;
	step = ( t->send.mid - mid ) / n;
	for ( j = 0; j < n; j++ ) {
		float v[RVB_LINES], x = in ? in[j] : 0.0f;
		mid += step;
		x = RVB_NORM * mid * RVB_Shelf( &t->send.high, RVB_Shelf( &t->send.low, x ) );
		for ( i = 0; i < RVB_LINES; i++ ) {
			const float s = t->line[i][t->pos[i]];
			held += s * s;
			v[i] = t->loss[i].mid * RVB_Shelf( &t->loss[i].high, RVB_Shelf( &t->loss[i].low, s ) );
		}
		RVB_Hadamard( v );
		for ( i = 0; i < RVB_OUTPUTS; i++ )
			out[i][j] += v[i];
		for ( i = 0; i < RVB_LINES; i++ ) {
			t->line[i][t->pos[i]] = v[i] + rvb_sendSign[i] * x;
			if ( ++t->pos[i] == t->length[i] )
				t->pos[i] = 0;
		}
	}
	t->sendMid = t->send.mid;

	// once every sample in the lines has come round since the last send,
	// what they give out is older and louder than what they hold: when
	// that is silent, the tail has ended
	t->quiet = sent > 0.0 ? 0 : t->quiet + n;
	if ( t->quiet >= t->longest && held < RVB_SILENCE * n * RVB_LINES )
		RVB_Reset( t );
}
