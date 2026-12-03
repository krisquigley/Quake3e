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
 * snd_nearfield.c -- near-field shelves (#13); see snd_nearfield.h
 *
 * A shelf is the analog prototype H(s) = G_hi (s + w G_lo / G_hi) / (s + w)
 * of tools/audio/nearfield.py, made digital by the bilinear transform warped
 * at its corner: its gain is G_lo at 0 Hz and G_hi at half the rate. The
 * table is even in log distance and in angle, so a source's shelf is the
 * bilinear blend of the four around it: the gains in dB, the corner in log
 * frequency.
 */

#include "snd_nearfield.h"
#include "../qcommon/qcommon.h"

#define NF_MAX_CORNER	0.45f		// of the rate
#define NF_SPACING_TOLERANCE	1e-3f	// absolute: in natural log distance (0.1%), and times 180 in degrees (0.18 degrees)

static float	nf_maxBoost;		// dB: s_nearFieldMaxBoost, from the render side's settings


const char *NF_Load( nfTable_t *t, const char *path, int rate ) {
	const byte *dist, *ang, *shelf;
	unsigned dd[1], da[1], ds[3];
	hrtfData_t file;
	const char *error;
	int i;

	Com_Memset( t, 0, sizeof( *t ) );
	error = HD_Open( &file, path, rate );
	if ( error )
		return error;
	dist = HD_Chunk( &file, "NFRD", HD_FLOAT, 1, dd );
	ang = HD_Chunk( &file, "NFTH", HD_FLOAT, 1, da );
	shelf = HD_Chunk( &file, "NFLD", HD_FLOAT, 3, ds );
	if ( !dist || !ang || !shelf ) {
		HD_Close( &file );
		return "no near-field shelves (cooked before #13: cook it again)";
	}
	if ( dd[0] < 2 || da[0] < 2 || ds[0] != dd[0] || ds[1] != da[0] || ds[2] != 3 ) {
		HD_Close( &file );
		return "near-field shelves of the wrong size";
	}
	t->distances = dd[0];
	t->angles = da[0];
	t->distance = Z_Malloc( sizeof( float ) * t->distances );
	t->angle = Z_Malloc( sizeof( float ) * t->angles );
	t->shelf = Z_Malloc( sizeof( float ) * t->distances * t->angles * 3 );
	HD_CopyFloats( t->distance, dist, t->distances );
	HD_CopyFloats( t->angle, ang, t->angles );
	HD_CopyFloats( t->shelf, shelf, t->distances * t->angles * 3 );
	HD_Close( &file );
	for ( i = 1; i < t->distances; i++ ) {
		if ( !( t->distance[i] > t->distance[i - 1] ) || t->distance[0] <= 0.0f ) {
			NF_Free( t );
			return "near-field distances not ascending";
		}
	}
	for ( i = 1; i < t->angles; i++ ) {
		if ( !( t->angle[i] > t->angle[i - 1] ) ) {
			NF_Free( t );
			return "near-field angles not ascending";
		}
	}
	// NF_Locate takes the distances as even in log distance and the angles
	// as evenly spaced, as tools/audio/nearfield.py writes them
	for ( i = 1; i < t->distances - 1; i++ ) {
		const float want = logf( t->distance[0] ) + ( logf( t->distance[t->distances - 1] ) - logf( t->distance[0] ) ) * i / ( t->distances - 1 );
		if ( fabsf( logf( t->distance[i] ) - want ) > NF_SPACING_TOLERANCE ) {
			NF_Free( t );
			return "near-field distances not even in log distance";
		}
	}
	for ( i = 1; i < t->angles - 1; i++ ) {
		const float want = t->angle[0] + ( t->angle[t->angles - 1] - t->angle[0] ) * i / ( t->angles - 1 );
		if ( fabsf( t->angle[i] - want ) > NF_SPACING_TOLERANCE * 180.0f ) {
			NF_Free( t );
			return "near-field angles not evenly spaced";
		}
	}
	t->rate = (float)rate;
	return NULL;
}


void NF_Free( nfTable_t *t ) {
	if ( t->distance )
		Z_Free( t->distance );
	if ( t->angle )
		Z_Free( t->angle );
	if ( t->shelf )
		Z_Free( t->shelf );
	Com_Memset( t, 0, sizeof( *t ) );
}


float NF_Reach( const nfTable_t *t ) {
	return t->distances ? t->distance[t->distances - 1] : 0.0f;
}


// a position in a table's axis: the index below and the fraction past it
static int NF_Locate( float v, float first, float last, int count, float *frac ) {
	float x;
	int i;
	if ( v <= first ) {
		*frac = 0.0f;
		return 0;
	}
	if ( v >= last ) {
		*frac = 1.0f;
		return count - 2;
	}
	x = ( v - first ) / ( last - first ) * ( count - 1 );
	i = (int)x;
	if ( i > count - 2 )
		i = count - 2;
	*frac = x - i;
	return i;
}


void NF_SetMaxBoost( float db ) {
	nf_maxBoost = db;
}


static void NF_Shelf( const nfTable_t *t, float distance, float angle, float coef[3] ) {
	const float ld = logf( MAX( distance, t->distance[0] ) );
	float fd, fa, lo = 0.0f, hi = 0.0f, lc = 0.0f, glo, ghi, k;
	int id, ia, i, j;

	id = NF_Locate( ld, logf( t->distance[0] ), logf( t->distance[t->distances - 1] ), t->distances, &fd );
	ia = NF_Locate( angle, t->angle[0], t->angle[t->angles - 1], t->angles, &fa );
	for ( i = 0; i < 2; i++ ) {
		for ( j = 0; j < 2; j++ ) {
			const float w = ( i ? fd : 1.0f - fd ) * ( j ? fa : 1.0f - fa );
			const float *s = t->shelf + ( ( id + i ) * t->angles + ia + j ) * 3;
			lo += w * s[0];
			hi += w * s[1];
			lc += w * logf( MAX( s[2], 1.0f ) );
		}
	}
	lo = MIN( lo, nf_maxBoost );
	hi = MIN( hi, nf_maxBoost );
	glo = powf( 10.0f, lo / 20.0f );
	ghi = powf( 10.0f, hi / 20.0f );
	k = tanf( M_PI * MIN( expf( lc ), NF_MAX_CORNER * t->rate ) / t->rate );
	coef[0] = ( ghi + k * glo ) / ( 1.0f + k );
	coef[1] = ( k * glo - ghi ) / ( 1.0f + k );
	coef[2] = ( k - 1.0f ) / ( 1.0f + k );
}


void NF_Design( const nfTable_t *t, const vec3_t dir, float distance, float coef[2][3] ) {
	int e;
	if ( !t->distances || distance <= 0.0f || distance >= NF_Reach( t ) ) {
		for ( e = 0; e < 2; e++ ) {
			coef[e][0] = 1.0f;
			coef[e][1] = 0.0f;
			coef[e][2] = 0.0f;
		}
		return;
	}
	// the angle from each ear's axis: left is +left, right is -left
	NF_Shelf( t, distance, RAD2DEG( acosf( Com_Clamp( -1.0f, 1.0f, dir[1] ) ) ), coef[0] );
	NF_Shelf( t, distance, RAD2DEG( acosf( Com_Clamp( -1.0f, 1.0f, -dir[1] ) ) ), coef[1] );
}


qboolean NF_Begin( const nfTable_t *t, nfVoice_t *v, const vec3_t dir, float distance, float coef[2][3] ) {
	qboolean flat;
	int e;

	NF_Design( t, dir, distance, coef );
	flat = coef[0][0] == 1.0f && coef[0][1] == 0.0f && coef[0][2] == 0.0f
		&& coef[1][0] == 1.0f && coef[1][1] == 0.0f && coef[1][2] == 0.0f;
	if ( flat ) {
		const qboolean wasOn = v->on;
		v->on = qfalse;
		v->started = qtrue;
		return wasOn;		// one more block, gliding back to flat
	}
	if ( !v->on ) {
		for ( e = 0; e < 2; e++ ) {
			NF_Reset( &v->ear[e] );
			if ( v->started ) {
				// from flat, as the blocks before played; a first block
				// starts at its own coefficients (NF_Process)
				v->ear[e].b0 = 1.0f;
				v->ear[e].primed = qtrue;
			}
		}
		v->on = qtrue;
	}
	v->started = qtrue;
	return qtrue;
}


void NF_Process( nfEar_t *e, const float coef[3], float *x, int n ) {
	float b0, b1, a1, x1 = e->x1, y1 = e->y1;
	float db0, db1, da1;
	int i;

	if ( !e->primed ) {
		e->b0 = coef[0];
		e->b1 = coef[1];
		e->a1 = coef[2];
		e->primed = qtrue;
	}
	b0 = e->b0;
	b1 = e->b1;
	a1 = e->a1;
	db0 = ( coef[0] - b0 ) / n;
	db1 = ( coef[1] - b1 ) / n;
	da1 = ( coef[2] - a1 ) / n;
	for ( i = 0; i < n; i++ ) {
		float y;
		b0 += db0;
		b1 += db1;
		a1 += da1;
		y = b0 * x[i] + b1 * x1 - a1 * y1;
		x1 = x[i];
		y1 = y;
		x[i] = y;
	}
	e->b0 = coef[0];
	e->b1 = coef[1];
	e->a1 = coef[2];
	e->x1 = x1;
	e->y1 = y1;
}


void NF_Reset( nfEar_t *e ) {
	Com_Memset( e, 0, sizeof( *e ) );
}
