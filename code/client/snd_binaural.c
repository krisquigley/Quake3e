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
 * snd_binaural.c -- the engine's own binaural renderer ("voice", #9)
 *
 * Renders each voice with the HRTF tables that tools/audio/hrtf_cook.py
 * writes (.hrtf; the layout is in tools/audio/README.md):
 * - per block, the HRIRs and per-ear delays at the block's end direction
 *   are a barycentric blend of the three measured directions around it
 *   (Gamper 2013). The triangle comes from a walk over the triangulation,
 *   from the voice's last triangle or from the file's cell table;
 * - each ear reads the voice's mono input through a fractional delay
 *   (Kaiser-windowed sinc, snd_sinc.c) that moves per sample from the
 *   block's start delay to its end delay (Laakso et al. 1996), so the time
 *   difference between the ears follows the direction with no steps;
 * - each ear's delayed signal goes through a direct-form FIR with its
 *   blended minimum-phase HRIR. When the HRIR changed over the block, the
 *   outputs of the start and end HRIRs are crossfaded, which equals moving
 *   the coefficients linearly across the block; otherwise it is filtered
 *   once;
 * - a voice nearer than the set's measurement distance (#13) has each ear
 *   shelved for its distance (snd_nearfield.c).
 * Needs no other library. The delay kernel's half-width (SB_DELAY_HALF
 * samples) adds to the tables' delays, whose smallest is 0.
 *
 * Inner loops run over SND_FIR_CHUNK frames, with the taps outside, so each
 * output sums in a fixed order and GCC, Clang and MSVC vectorise them
 * without reordering floating-point additions (snd_fir.c).
 */

#include "snd_renderer.h"
#include "snd_hrtfdata.h"
#include "snd_nearfield.h"
#include "snd_fir.h"
#include "snd_sinc.h"
#include "../qcommon/qcommon.h"

#define SB_AZ_CELLS			360
#define SB_EL_CELLS			180
#define SB_INSIDE			1e-4f		// inside a triangle: every weight at least -SB_INSIDE (hrtf_grid.py)
#define SB_MAX_WALK			64
#define SB_MAX_TAPS			1024
#define SB_MAX_BLOCK		1024
#define SB_MAX_DELAY_MS		10.0f		// a file with a longer per-ear delay is refused
#define SB_DELAY_HALF		SND_FD_HALF		// delay kernel taps each side: its latency in samples
#define SB_DELAY_PHASES		SND_FD_PHASES	// fractional positions of the kernel (snd_sinc.h)

typedef struct {
	int			tri;			// last triangle, where the next walk starts; -1 none
	qboolean	primed;			// h, d and dir hold the last block's end
	vec3_t		dir;
	float		distance;		// the pose's, at the last block's end (#13)
	nfVoice_t	near;			// its ears' shelves (#13)
	float		d[2];			// per-ear delay at dir, in samples
	float		*h;				// [2][taps] HRIRs at dir
	float		*next;			// [2][taps] HRIRs at the end of the block being rendered
	float		*mono;			// [hist + block] input: history, then this block
	float		*ear[2];		// [taps - 1 + block] delayed input: history, then this block
	float		*fade;			// [block] scratch for the crossfade
	int			tailLeft;		// output frames still to come after the input stopped
} sbVoice_t;

static struct {
	int			rate, block;
	int			numDirs, taps, numTris;
	int			hist;			// input history a voice keeps, in frames
	nfTable_t	nf;				// the near-field shelves; none if the tables have none
	float		*hrir;			// [numDirs][2][taps]
	float		*delay;			// [numDirs][2]
	int			*tris, *nbr;	// [numTris][3]
	float		*inv;			// [numTris][3][3]
	int			*cells;			// [SB_EL_CELLS][SB_AZ_CELLS]
	float		maxDelay;
	void		*mem;
	const float	*kernel;		// SND_FracDelayKernel
	char		desc[256];
} sb;

static const float sb_zero[SB_MAX_BLOCK];


// =======================================================================
// Loading
// =======================================================================

static qboolean SB_InRange( const int *v, int count, int limit ) {
	int i;
	for ( i = 0; i < count; i++ ) {
		if ( v[i] < 0 || v[i] >= limit )
			return qfalse;
	}
	return qtrue;
}


/*
================
SB_Load

Reads and checks the tables file. Returns an error message, or NULL.
================
*/
static const char *SB_Load( const char *path, int rate ) {
	unsigned dh[3], dd[2], dt[2], dn[2], di[3], dc[2];
	const byte *hrir, *delay, *tris, *nbr, *inv, *cells;
	hrtfData_t file;
	const char *error;
	int i;
	size_t bytes;

	error = HD_Open( &file, path, rate );
	if ( error )
		return error;
	hrir = HD_Chunk( &file, "HRIR", HD_FLOAT, 3, dh );
	delay = HD_Chunk( &file, "DLAY", HD_FLOAT, 2, dd );
	tris = HD_Chunk( &file, "TRIS", HD_INT, 2, dt );
	nbr = HD_Chunk( &file, "TNBR", HD_INT, 2, dn );
	inv = HD_Chunk( &file, "TINV", HD_FLOAT, 3, di );
	cells = HD_Chunk( &file, "CELL", HD_INT, 2, dc );
	if ( !hrir || !delay || !tris || !nbr || !inv || !cells
		|| dh[1] != 2 || dh[2] < 1 || dh[2] > SB_MAX_TAPS || dh[0] < 3
		|| dd[0] != dh[0] || dd[1] != 2
		|| dt[1] != 3 || dn[0] != dt[0] || dn[1] != 3 || di[0] != dt[0] || di[1] != 3 || di[2] != 3
		|| dc[0] != SB_EL_CELLS || dc[1] != SB_AZ_CELLS ) {
		HD_Close( &file );
		return "missing or misshapen chunks";
	}

	sb.numDirs = (int)dh[0];
	sb.taps = (int)dh[2];
	sb.numTris = (int)dt[0];
	bytes = sizeof( float ) * ( (size_t)sb.numDirs * 2 * sb.taps + sb.numDirs * 2 + sb.numTris * 9 )
		+ sizeof( int ) * ( (size_t)sb.numTris * 6 + SB_EL_CELLS * SB_AZ_CELLS );
	sb.mem = malloc( bytes );
	if ( !sb.mem ) {
		HD_Close( &file );
		return "out of memory";
	}
	sb.hrir = sb.mem;
	sb.delay = sb.hrir + sb.numDirs * 2 * sb.taps;
	sb.inv = sb.delay + sb.numDirs * 2;
	sb.tris = (int *)( sb.inv + sb.numTris * 9 );
	sb.nbr = sb.tris + sb.numTris * 3;
	sb.cells = sb.nbr + sb.numTris * 3;
	HD_CopyFloats( sb.hrir, hrir, sb.numDirs * 2 * sb.taps );
	HD_CopyFloats( sb.delay, delay, sb.numDirs * 2 );
	HD_CopyFloats( sb.inv, inv, sb.numTris * 9 );
	HD_CopyInts( sb.tris, tris, sb.numTris * 3 );
	HD_CopyInts( sb.nbr, nbr, sb.numTris * 3 );
	HD_CopyInts( sb.cells, cells, SB_EL_CELLS * SB_AZ_CELLS );
	HD_Close( &file );

	if ( !SB_InRange( sb.tris, sb.numTris * 3, sb.numDirs ) || !SB_InRange( sb.nbr, sb.numTris * 3, sb.numTris )
		|| !SB_InRange( sb.cells, SB_EL_CELLS * SB_AZ_CELLS, sb.numTris ) )
		return "triangle or direction numbers out of range";
	sb.maxDelay = 0.0f;
	for ( i = 0; i < sb.numDirs * 2; i++ ) {
		if ( !( sb.delay[i] >= 0.0f && sb.delay[i] <= SB_MAX_DELAY_MS * 0.001f * rate ) )
			return va( "a per-ear delay of %g samples", sb.delay[i] );
		if ( sb.delay[i] > sb.maxDelay )
			sb.maxDelay = sb.delay[i];
	}
	return NULL;
}


// =======================================================================
// Directions
// =======================================================================

// the cell table's start triangle for unit vector d (as hrtf_grid.cell_of)
static int SB_Cell( const vec3_t d ) {
	const float z = d[2] > 1.0f ? 1.0f : ( d[2] < -1.0f ? -1.0f : d[2] );
	float az = RAD2DEG( atan2f( d[1], d[0] ) );
	const float el = RAD2DEG( asinf( z ) );
	int row, col;
	if ( az < 0.0f )
		az += 360.0f;
	row = (int)floorf( el + 90.0f );
	row = row < 0 ? 0 : ( row >= SB_EL_CELLS ? SB_EL_CELLS - 1 : row );
	col = (int)floorf( az ) % SB_AZ_CELLS;
	if ( col < 0 )
		col += SB_AZ_CELLS;
	return sb.cells[row * SB_AZ_CELLS + col];
}


/*
================
SB_Locate

Walks from triangle tri (or the cell table's, if tri < 0) to the triangle
holding direction d. Writes its barycentric weights to w and returns it.
================
*/
static int SB_Locate( const vec3_t d, int tri, float w[3] ) {
	float g[3], sum;
	int step, k;

	if ( tri < 0 )
		tri = SB_Cell( d );
	for ( step = 0; ; step++ ) {
		const float *m = sb.inv + tri * 9;
		g[0] = m[0] * d[0] + m[1] * d[1] + m[2] * d[2];
		g[1] = m[3] * d[0] + m[4] * d[1] + m[5] * d[2];
		g[2] = m[6] * d[0] + m[7] * d[1] + m[8] * d[2];
		k = ( g[0] <= g[1] ) ? ( g[0] <= g[2] ? 0 : 2 ) : ( g[1] <= g[2] ? 1 : 2 );
		if ( g[k] >= -SB_INSIDE || step == SB_MAX_WALK )
			break;
		tri = sb.nbr[tri * 3 + k];
	}

	// weights of a convex blend; the tolerance lets one be slightly negative
	for ( k = 0; k < 3; k++ ) {
		if ( g[k] < 0.0f )
			g[k] = 0.0f;
	}
	sum = g[0] + g[1] + g[2];
	if ( sum <= 0.0f ) {
		w[0] = 1.0f;
		w[1] = w[2] = 0.0f;
	} else {
		for ( k = 0; k < 3; k++ )
			w[k] = g[k] / sum;
	}
	return tri;
}


// HRIRs (h: [2][taps]) and per-ear delays (d) of triangle tri with weights w
static void SB_Blend( int tri, const float w[3], float *h, float *d ) {
	const int *v = sb.tris + tri * 3;
	const int n = 2 * sb.taps;
	const float *a = sb.hrir + v[0] * n, *b = sb.hrir + v[1] * n, *c = sb.hrir + v[2] * n;
	int i;
	for ( i = 0; i < n; i++ )
		h[i] = w[0] * a[i] + w[1] * b[i] + w[2] * c[i];
	for ( i = 0; i < 2; i++ )
		d[i] = w[0] * sb.delay[v[0] * 2 + i] + w[1] * sb.delay[v[1] * 2 + i] + w[2] * sb.delay[v[2] * 2 + i];
}


// =======================================================================
// Rendering
// =======================================================================

/*
================
SB_DelayRead

n samples of the input in (in[0] is this block's first sample; negative
indices are history) delayed by SB_DELAY_HALF plus a delay that moves from
d0 to d1 over the block, reaching d1 at the last sample.
================
*/
static void SB_DelayRead( const float *in, float d0, float d1, int n, float *__restrict out ) {
	const int taps = SB_DELAY_HALF * 2;
	int i, j;

	if ( d0 == d1 ) {
		// one kernel for the block: taps outside, so the samples vectorise
		const double pos = -SB_DELAY_HALF - (double)d1;
		int c = (int)floor( pos );
		int ph = (int)( ( pos - c ) * SB_DELAY_PHASES + 0.5 );
		const float *k;
		if ( ph >= SB_DELAY_PHASES ) {
			ph -= SB_DELAY_PHASES;
			c++;
		}
		k = sb.kernel + ph * taps;
		for ( i = 0; i < n; i++ )
			out[i] = 0.0f;
		for ( j = 0; j < taps; j++ ) {
			const float kj = k[j];
			const float *x = in + c - SB_DELAY_HALF + 1 + j;
			for ( i = 0; i < n; i++ )
				out[i] += kj * x[i];
		}
		return;
	}

	for ( i = 0; i < n; i++ ) {
		const float dl = d0 + ( d1 - d0 ) * (float)( i + 1 ) / n;
		const double pos = i - SB_DELAY_HALF - (double)dl;
		int c = (int)floor( pos );
		int ph = (int)( ( pos - c ) * SB_DELAY_PHASES + 0.5 );
		const float *k, *x;
		float acc = 0.0f;
		if ( ph >= SB_DELAY_PHASES ) {
			ph -= SB_DELAY_PHASES;
			c++;
		}
		k = sb.kernel + ph * taps;
		x = in + c - SB_DELAY_HALF + 1 - i;
		for ( j = 0; j < taps; j++ )
			acc += k[j] * x[i + j];
		out[i] = acc;
	}
}


static void SB_Process( void *voice, const float *mono, const srPose_t *start, const srPose_t *end, float *outL, float *outR ) {
	sbVoice_t *v = voice;
	const float *dirStart = start->dir, *dirEnd = end->dir;
	const int n = sb.block, taps = sb.taps;
	float *in = v->mono + sb.hist;
	float *out[2];
	float w[3], dEnd[2], coef[2][3];
	qboolean moves, near;
	int e, i;

	out[0] = outL;
	out[1] = outR;
	Com_Memcpy( in, mono, n * sizeof( float ) );

	// the block's start: the last block's end, unless the caller moved it
	if ( !v->primed || !VectorCompare( dirStart, v->dir ) ) {
		v->tri = SB_Locate( dirStart, v->tri, w );
		SB_Blend( v->tri, w, v->h, v->d );
	}
	moves = !VectorCompare( dirEnd, dirStart );
	if ( moves ) {
		v->tri = SB_Locate( dirEnd, v->tri, w );
		SB_Blend( v->tri, w, v->next, dEnd );
	} else {
		dEnd[0] = v->d[0];
		dEnd[1] = v->d[1];
	}

	near = NF_Begin( &sb.nf, &v->near, dirEnd, end->distance, coef );
	for ( e = 0; e < 2; e++ ) {
		float *x = v->ear[e] + taps - 1;
		SB_DelayRead( in, v->d[e], dEnd[e], n, x );
		SND_FIR( v->h + e * taps, taps, x, out[e], n );
		if ( moves ) {
			// the coefficients move from the start HRIR to the end HRIR
			const float step = 1.0f / n;
			SND_FIR( v->next + e * taps, taps, x, v->fade, n );
			for ( i = 0; i < n; i++ )
				out[e][i] += ( v->fade[i] - out[e][i] ) * ( step * ( i + 1 ) );
		}
		if ( near )
			NF_Process( &v->near.ear[e], coef[e], out[e], n );
		memmove( v->ear[e], v->ear[e] + n, ( taps - 1 ) * sizeof( float ) );
	}
	memmove( v->mono, v->mono + n, sb.hist * sizeof( float ) );

	if ( moves ) {
		float *t = v->h;
		v->h = v->next;
		v->next = t;
		v->d[0] = dEnd[0];
		v->d[1] = dEnd[1];
	}
	VectorCopy( dirEnd, v->dir );
	v->distance = end->distance;
	v->primed = qtrue;
	v->tailLeft = taps - 1 + sb.hist;
}


static qboolean SB_Tail( void *voice, float *outL, float *outR ) {
	sbVoice_t *v = voice;
	srPose_t pose;
	int left;
	if ( !v->primed || v->tailLeft <= 0 ) {
		Com_Memset( outL, 0, sb.block * sizeof( float ) );
		Com_Memset( outR, 0, sb.block * sizeof( float ) );
		return qfalse;
	}
	left = v->tailLeft - sb.block;
	VectorCopy( v->dir, pose.dir );
	pose.width = 0.0f;
	pose.distance = v->distance;
	SB_Process( voice, sb_zero, &pose, &pose, outL, outR );
	v->tailLeft = left;
	return left > 0;
}


// =======================================================================
// Voices and the provider
// =======================================================================

static void SB_ResetVoice( void *voice ) {
	sbVoice_t *v = voice;
	Com_Memset( v->mono, 0, ( sb.hist + sb.block ) * sizeof( float ) );
	Com_Memset( v->ear[0], 0, ( sb.taps - 1 + sb.block ) * sizeof( float ) );
	Com_Memset( v->ear[1], 0, ( sb.taps - 1 + sb.block ) * sizeof( float ) );
	v->tri = -1;
	v->primed = qfalse;
	v->tailLeft = 0;
	v->distance = 0.0f;
	Com_Memset( &v->near, 0, sizeof( v->near ) );
}


static void *SB_CreateVoice( srBus_t *bus ) {
	const size_t floats = 4 * sb.taps + ( sb.hist + sb.block ) + 2 * ( sb.taps - 1 + sb.block ) + sb.block;
	sbVoice_t *v;
	float *f;
	if ( !sb.mem )
		return NULL;
	v = malloc( sizeof( *v ) + floats * sizeof( float ) );
	if ( !v )
		return NULL;
	f = (float *)( v + 1 );
	v->h = f;			f += 2 * sb.taps;
	v->next = f;		f += 2 * sb.taps;
	v->mono = f;		f += sb.hist + sb.block;
	v->ear[0] = f;		f += sb.taps - 1 + sb.block;
	v->ear[1] = f;		f += sb.taps - 1 + sb.block;
	v->fade = f;
	SB_ResetVoice( v );
	return v;
}


static void SB_ReleaseVoice( void **voice ) {
	free( *voice );
	*voice = NULL;
}


static void SB_Shutdown( void ) {
	free( sb.mem );
	NF_Free( &sb.nf );
	Com_Memset( &sb, 0, sizeof( sb ) );
}


static qboolean SB_Init( int rate, int frameSize ) {
	const char *path = HD_Path();
	const char *error;

	SB_Shutdown();
	if ( !path[0] ) {
		Com_Printf( "HRTF renderer voice: no tables file (s_hrtfData)\n" );
		return qfalse;
	}
	if ( frameSize <= 0 || frameSize % SND_FIR_CHUNK || frameSize > SB_MAX_BLOCK ) {
		Com_Printf( S_COLOR_YELLOW "HRTF renderer voice: %i-frame blocks are not a multiple of %i up to %i\n", frameSize, SND_FIR_CHUNK, SB_MAX_BLOCK );
		return qfalse;
	}
	error = SB_Load( path, rate );
	if ( error ) {
		Com_Printf( S_COLOR_YELLOW "HRTF renderer voice: %s: %s\n", path, error );
		SB_Shutdown();
		return qfalse;
	}

	sb.rate = rate;
	sb.block = frameSize;
	sb.hist = (int)ceilf( sb.maxDelay ) + 2 * SB_DELAY_HALF + 2;
	sb.kernel = SND_FracDelayKernel();
	error = NF_Load( &sb.nf, path, rate );
	if ( error )
		Com_Printf( "HRTF renderer voice: no near field (s_nearField): %s\n", error );
	Com_sprintf( sb.desc, sizeof( sb.desc ), "voice renderer, %s: %i directions, %i taps, delays up to %.0f us, %i Hz, %i-frame blocks",
		COM_SkipPath( (char *)path ), sb.numDirs, sb.taps, sb.maxDelay * 1e6f / rate, rate, frameSize );
	Com_Printf( "%s\n", sb.desc );
	return qtrue;
}


static const char *SB_Describe( void ) {
	return sb.mem ? sb.desc : "off";
}


const sndRenderer_t sr_voice = {
	"voice",
	SB_Init,
	SB_Shutdown,
	SB_Describe,
	SB_CreateVoice,
	SB_ReleaseVoice,
	SB_ResetVoice,
	SB_Process,
	SB_Tail,
	NULL,			// no bus: each voice renders on its own
	NULL,
	NULL
};
