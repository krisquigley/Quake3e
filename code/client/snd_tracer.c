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
 * snd_tracer.c -- the engine's own diffuse ray tracer (#17, step 1); see
 * snd_tracer.h
 *
 * The listener's rays leave along a Fibonacci sphere, so every trace uses
 * the same directions. At a hit, a source the surface faces and can see
 * receives, back along the ray, the energy
 *
 *   (4 pi / rays) * 1 / ( 4 pi d^2 ) * BRDF * ( 1 - absorption ) * carried * exp( -air L )
 *
 * with d the hit's distance to the source in metres (at least minDistance),
 * BRDF = scattering cos / pi + ( 1 - scattering ) ( n + 2 ) / ( 8 pi )
 * ( h . normal )^n, the normalised Blinn-Phong lobe round the mirror
 * direction (h halfway between the shadow ray and the reversed ray), and
 * carried the product of ( 1 - absorption ) over the hits before, and L the
 * path's length from the listener to the source. The ray
 * then goes on, diffusely (cosine-weighted) with the scattering's
 * probability and specularly otherwise, from a generator seeded per ray.
 */

#include "snd_tracer.h"

struct trScene_s {
	bvhTree_t	*bvh;
	vec3_t		*normals;			// per triangle, unit
	byte		*materials;			// per triangle
	int			numTris;
	int			numMaterials;
	float		(*reflect)[SND_BANDS];	// 1 - absorption, per material
	float		*scattering;
};


trScene_t *TR_BuildScene( const vec3_t *verts, const int (*tris)[3], const int *materials, int numTris,
		const float (*absorption)[SND_BANDS], const float *scattering, int numMaterials ) {
	trScene_t *s;
	int i, b;

	if ( numTris <= 0 || numMaterials <= 0 || numMaterials > 256 )
		return NULL;
	s = calloc( 1, sizeof( *s ) );
	s->bvh = BVH_Build( verts, tris, numTris );
	s->normals = malloc( numTris * sizeof( *s->normals ) );
	s->materials = malloc( numTris );
	s->reflect = malloc( numMaterials * sizeof( *s->reflect ) );
	s->scattering = malloc( numMaterials * sizeof( *s->scattering ) );
	if ( !s->bvh || !s->normals || !s->materials || !s->reflect || !s->scattering ) {
		TR_FreeScene( &s );
		return NULL;
	}
	s->numTris = numTris;
	s->numMaterials = numMaterials;
	for ( i = 0; i < numTris; i++ ) {
		vec3_t e1, e2;
		VectorSubtract( verts[tris[i][1]], verts[tris[i][0]], e1 );
		VectorSubtract( verts[tris[i][2]], verts[tris[i][0]], e2 );
		CrossProduct( e1, e2, s->normals[i] );
		VectorNormalize( s->normals[i] );
		s->materials[i] = (byte)( materials[i] >= 0 && materials[i] < numMaterials ? materials[i] : 0 );
	}
	for ( i = 0; i < numMaterials; i++ ) {
		for ( b = 0; b < SND_BANDS; b++ )
			s->reflect[i][b] = 1.0f - absorption[i][b];
		s->scattering[i] = scattering[i];
	}
	return s;
}


void TR_FreeScene( trScene_t **scene ) {
	trScene_t *s = *scene;
	if ( !s )
		return;
	BVH_Free( &s->bvh );
	free( s->normals );
	free( s->materials );
	free( s->reflect );
	free( s->scattering );
	free( s );
	*scene = NULL;
}


size_t TR_SceneBytes( const trScene_t *s ) {
	if ( !s )
		return 0;
	return sizeof( *s ) + BVH_Bytes( s->bvh ) + s->numTris * ( sizeof( *s->normals ) + sizeof( *s->materials ) )
		+ s->numMaterials * ( sizeof( *s->reflect ) + sizeof( *s->scattering ) );
}


int TR_SceneTris( const trScene_t *s ) {
	return s ? s->numTris : 0;
}


qboolean TR_FieldAlloc( trField_t *f, int order, float duration ) {
	Com_Memset( f, 0, sizeof( *f ) );
	if ( order < 0 || order > TR_MAX_ORDER || duration <= 0.0f )
		return qfalse;
	f->order = order;
	f->channels = ( order + 1 ) * ( order + 1 );
	f->bins = (int)ceilf( duration / TR_BIN_SECONDS - 1e-3f );
	f->data = calloc( (size_t)f->channels * SND_BANDS * f->bins, sizeof( float ) );
	return f->data != NULL;
}


void TR_FieldFree( trField_t *f ) {
	free( f->data );
	Com_Memset( f, 0, sizeof( *f ) );
}


void TR_FieldClear( trField_t *f ) {
	if ( f->data )
		Com_Memset( f->data, 0, (size_t)f->channels * SND_BANDS * f->bins * sizeof( float ) );
}


size_t TR_FieldBytes( const trField_t *f ) {
	return sizeof( *f ) + (size_t)f->channels * SND_BANDS * f->bins * sizeof( float );
}


void TR_FieldOmni( const trField_t *f, int band, float *energy ) {
	int i;
	for ( i = 0; i < f->bins; i++ )
		energy[i] = TR_FIELD( f, 0, band, i ) / TR_Y00;
}


// real orthonormal spherical harmonics of unit direction d, ACN order
static void TR_Harmonics( const vec3_t d, int order, float *y ) {
	const float x = d[0], yy = d[1], z = d[2];
	y[0] = TR_Y00;
	if ( order < 1 )
		return;
	y[1] = 0.48860251f * yy;
	y[2] = 0.48860251f * z;
	y[3] = 0.48860251f * x;
	if ( order < 2 )
		return;
	y[4] = 1.09254843f * x * yy;
	y[5] = 1.09254843f * yy * z;
	y[6] = 0.31539157f * ( 3.0f * z * z - 1.0f );
	y[7] = 1.09254843f * x * z;
	y[8] = 0.54627422f * ( x * x - yy * yy );
}


// a generator per ray (xorshift32), so a ray's bounces don't depend on the others
static ID_INLINE float TR_Random( unsigned *state ) {
	unsigned x = *state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;
	return ( x >> 8 ) * ( 1.0f / 16777216.0f );
}

static unsigned TR_Seed( unsigned seed, int ray ) {
	unsigned h = seed ^ ( (unsigned)ray * 0x9e3779b9u );
	h ^= h >> 16;
	h *= 0x85ebca6bu;
	h ^= h >> 13;
	h *= 0xc2b2ae35u;
	h ^= h >> 16;
	return h ? h : 0x6d2b79f5u;
}


// a cosine-weighted direction about unit normal n
static void TR_Diffuse( const vec3_t n, unsigned *rng, vec3_t out ) {
	const float u1 = TR_Random( rng ), u2 = TR_Random( rng );
	const float r = sqrtf( u1 ), phi = 2.0f * M_PI * u2;
	const float a = r * cosf( phi ), b = r * sinf( phi ), c = sqrtf( MAX( 0.0f, 1.0f - u1 ) );
	vec3_t t, s;
	PerpendicularVector( t, n );
	CrossProduct( n, t, s );
	out[0] = a * t[0] + b * s[0] + c * n[0];
	out[1] = a * t[1] + b * s[1] + c * n[1];
	out[2] = a * t[2] + b * s[2] + c * n[2];
	VectorNormalize( out );
}


void TR_Trace( const trScene_t *scene, const trSettings_t *set, const vec3_t listener,
		const vec3_t *sources, int numSources, trField_t *fields, trStats_t *stats ) {
	const float upm = SND_UNITS_PER_METRE;
	const float budget = set->duration * SND_SPEED_OF_SOUND;		// m of path
	const float scalar = 4.0f * M_PI / MAX( set->rays, 1 );
	const float lobeNorm = ( TR_SPECULAR_EXP + 2.0f ) / ( 8.0f * M_PI );
	const float minDist = MAX( set->minDistance, 1e-3f );
	float direct[64];
	int k, r;

	for ( k = 0; k < numSources; k++ )
		TR_FieldClear( &fields[k] );
	if ( stats )
		Com_Memset( stats, 0, sizeof( *stats ) );
	if ( !scene || numSources <= 0 || numSources > ARRAY_LEN( direct ) || set->rays <= 0 )
		return;
	for ( k = 0; k < numSources; k++ )
		direct[k] = Distance( listener, sources[k] ) / upm;

	for ( r = 0; r < set->rays; r++ ) {
		// the r-th direction of a Fibonacci sphere
		const float z = 1.0f - ( 2.0f * r + 1.0f ) / set->rays;
		const float rad = sqrtf( MAX( 0.0f, 1.0f - z * z ) );
		const float phi = r * 2.39996323f;		// the golden angle
		float carried[SND_BANDS], harm[TR_MAX_CHANNELS], path = 0.0f;
		unsigned rng = TR_Seed( set->seed, r );
		vec3_t dir, start;
		int bounce, b;

		dir[0] = rad * cosf( phi );
		dir[1] = rad * sinf( phi );
		dir[2] = z;
		TR_Harmonics( dir, set->order, harm );
		VectorCopy( listener, start );
		for ( b = 0; b < SND_BANDS; b++ )
			carried[b] = 1.0f;

		for ( bounce = 0; bounce < set->bounces; bounce++ ) {
			const float reach = MIN( budget - path, 2048.0f ) * upm;	// units
			vec3_t end, hit, normal;
			const float *refl;
			float frac, dist, scat;
			int tri, mat;

			if ( reach <= 0.0f )
				break;
			VectorMA( start, reach, dir, end );
			frac = BVH_TraceTri( scene->bvh, start, end, &tri );
			if ( stats )
				stats->casts++;
			if ( tri < 0 )
				break;		// out of the level
			dist = frac * reach / upm;
			if ( bounce == 0 && dist <= 0.1f )
				break;		// the listener is against a surface
			VectorCopy( scene->normals[tri], normal );
			if ( DotProduct( normal, dir ) > 0.0f )
				VectorNegate( normal, normal );		// either side reflects
			VectorMA( start, frac * reach, dir, hit );
			VectorMA( hit, TR_SURFACE_OFFSET * upm, normal, hit );
			mat = scene->materials[tri];
			refl = scene->reflect[mat];
			scat = scene->scattering[mat];
			path += dist;
			if ( stats )
				stats->hits++;

			// diffuse rain: what reaches each source from here, back along the ray
			for ( k = 0; k < numSources; k++ ) {
				vec3_t toSrc, half;
				float d, dIrr, cosS, brdf, spec, e, delay;
				int bin, c;

				VectorSubtract( sources[k], hit, toSrc );
				cosS = DotProduct( toSrc, normal );
				if ( cosS <= 0.0f )
					continue;		// behind the surface
				d = VectorLength( toSrc );
				if ( d < 1e-3f )
					continue;
				if ( stats )
					stats->casts++;
				if ( BVH_Blocked( scene->bvh, hit, sources[k], 0.1f ) )
					continue;
				VectorScale( toSrc, 1.0f / d, toSrc );
				cosS /= d;
				d /= upm;
				delay = ( path + d - direct[k] ) / SND_SPEED_OF_SOUND;
				bin = (int)( MAX( delay, 0.0f ) / TR_BIN_SECONDS );
				if ( bin >= fields[k].bins )
					continue;
				VectorSubtract( toSrc, dir, half );
				VectorNormalize( half );
				spec = DotProduct( half, normal );
				dIrr = MAX( d, minDist );
				brdf = scat * cosS / M_PI + ( spec > 0.0f ? ( 1.0f - scat ) * lobeNorm * powf( spec, TR_SPECULAR_EXP ) : 0.0f );
				e = scalar * brdf / ( 4.0f * M_PI * dIrr * dIrr );
				for ( b = 0; b < SND_BANDS; b++ ) {
					const float air = set->air[b] > 0.0f ? expf( -set->air[b] * ( path + d ) ) : 1.0f;
					const float eb = e * refl[b] * carried[b] * air;
					for ( c = 0; c < fields[k].channels; c++ )
						TR_FIELD( &fields[k], c, b, bin ) += harm[c] * eb;
				}
			}

			// on, diffusely or specularly
			for ( b = 0; b < SND_BANDS; b++ )
				carried[b] *= refl[b];
			VectorCopy( hit, start );
			if ( TR_Random( &rng ) < scat ) {
				TR_Diffuse( normal, &rng, dir );
			} else {
				const float dn = 2.0f * DotProduct( dir, normal );
				VectorMA( dir, -dn, normal, dir );
				VectorNormalize( dir );
			}
		}
	}
}


// the time the decay curve (dB at the bins' starts) first falls to level,
// linear between bins; the curve starts at 0 dB
static double TR_Crossing( const double *edc, int bins, float binSeconds, double level ) {
	int i;
	if ( level >= 0.0 )
		return 0.0;
	for ( i = 1; i < bins; i++ ) {
		if ( edc[i] <= level ) {
			const double f = ( edc[i - 1] - level ) / ( edc[i - 1] - edc[i] );
			return ( i - 1 + f ) * binSeconds;
		}
	}
	return bins * binSeconds;
}


void TR_Decay( const float *energy, int bins, float binSeconds, trDecay_t *out ) {
	static const float ranges[3][2] = { { 0.0f, -10.0f }, { -5.0f, -25.0f }, { -5.0f, -35.0f } };
	float *times[3];
	double *edc;
	double sum = 0.0;
	int i, r;

	times[0] = &out->edt;
	times[1] = &out->t20;
	times[2] = &out->t30;
	Com_Memset( out, 0, sizeof( *out ) );
	if ( bins <= 1 )
		return;
	edc = malloc( bins * sizeof( *edc ) );
	for ( i = bins - 1; i >= 0; i-- ) {
		sum += MAX( energy[i], 0.0f );
		edc[i] = sum;
	}
	out->total = (float)sum;
	if ( sum <= 0.0 ) {
		free( edc );
		return;
	}
	for ( i = 0; i < bins; i++ )
		edc[i] = edc[i] > 0.0 ? 10.0 * log10( edc[i] / sum ) : -1000.0;
	for ( r = 0; r < 3; r++ ) {
		double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0, slope;
		int n = 0;
		if ( edc[bins - 1] > ranges[r][1] )
			continue;		// doesn't fall that far
		for ( i = 0; i < bins; i++ ) {
			if ( edc[i] <= ranges[r][0] && edc[i] >= ranges[r][1] ) {
				const double t = i * binSeconds;
				sx += t;
				sy += edc[i];
				sxx += t * t;
				sxy += t * edc[i];
				n++;
			}
		}
		if ( n >= 3 && n * sxx - sx * sx > 0.0 ) {
			slope = ( n * sxy - sx * sy ) / ( n * sxx - sx * sx );
			if ( slope < 0.0 )
				*times[r] = (float)( -60.0 / slope );
		} else {
			// too few bins in the range (a steep fall over 10 ms bins): the
			// times the curve crosses its ends, linear between bins
			const double t0 = TR_Crossing( edc, bins, binSeconds, ranges[r][0] );
			const double t1 = TR_Crossing( edc, bins, binSeconds, ranges[r][1] );
			if ( t1 > t0 )
				*times[r] = (float)( 60.0 * ( t1 - t0 ) / ( ranges[r][0] - ranges[r][1] ) );
		}
	}
	free( edc );
}


// a second-order Butterworth section (Bristow-Johnson's cookbook, Q = 1 / sqrt 2)
typedef struct {
	double b0, b1, b2, a1, a2;
	double x1, x2, y1, y2;
} trBiquad_t;

static void TR_BiquadSet( trBiquad_t *f, double fc, int rate, qboolean high ) {
	const double w = 2.0 * M_PI * fc / rate, cw = cos( w ), alpha = sin( w ) / ( 2.0 * 0.70710678118654752 );
	const double a0 = 1.0 + alpha;
	Com_Memset( f, 0, sizeof( *f ) );
	if ( high ) {
		f->b0 = ( 1.0 + cw ) / 2.0 / a0;
		f->b1 = -( 1.0 + cw ) / a0;
	} else {
		f->b0 = ( 1.0 - cw ) / 2.0 / a0;
		f->b1 = ( 1.0 - cw ) / a0;
	}
	f->b2 = f->b0;
	f->a1 = -2.0 * cw / a0;
	f->a2 = ( 1.0 - alpha ) / a0;
}

static ID_INLINE double TR_Biquad( trBiquad_t *f, double x ) {
	const double y = f->b0 * x + f->b1 * f->x1 + f->b2 * f->x2 - f->a1 * f->y1 - f->a2 * f->y2;
	f->x2 = f->x1;
	f->x1 = x;
	f->y2 = f->y1;
	f->y1 = y;
	return y;
}


void TR_BandEnergy( const float *x, int n, int rate, int binSamples, int bins, float *energy[SND_BANDS] ) {
	// per band, the sections in turn: Linkwitz-Riley is a Butterworth twice
	trBiquad_t f[SND_BANDS][4];
	int b, i, k;

	for ( k = 0; k < 2; k++ ) {
		TR_BiquadSet( &f[0][k], SND_XOVER_LOW, rate, qfalse );
		TR_BiquadSet( &f[1][k], SND_XOVER_LOW, rate, qtrue );
		TR_BiquadSet( &f[1][2 + k], SND_XOVER_HIGH, rate, qfalse );
		TR_BiquadSet( &f[2][k], SND_XOVER_HIGH, rate, qtrue );
	}
	for ( b = 0; b < SND_BANDS; b++ )
		Com_Memset( energy[b], 0, bins * sizeof( float ) );
	for ( i = 0; i < n; i++ ) {
		const int bin = i / binSamples;
		if ( bin >= bins )
			break;
		for ( b = 0; b < SND_BANDS; b++ ) {
			double y = x[i];
			for ( k = 0; k < ( b == 1 ? 4 : 2 ); k++ )
				y = TR_Biquad( &f[b][k], y );
			energy[b][bin] += (float)( y * y );
		}
	}
}
