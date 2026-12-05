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
 * with d the hit's distance to the source in metres (none within minDistance),
 * BRDF = scattering cos / pi + ( 1 - scattering ) ( n + 2 ) / ( 8 pi )
 * ( h . normal )^n, the normalised Blinn-Phong lobe round the mirror
 * direction (h halfway between the shadow ray and the reversed ray), and
 * carried the product of ( 1 - absorption ) over the hits before, and L how
 * much longer the path is than the direct one. As Steam Audio's, a ray ends
 * at a surface within TR_SPHERE_RADIUS of where it left, and after its
 * first hit on passing that near the listener or a source. The ray
 * then goes on, diffusely (cosine-weighted) with the scattering's
 * probability and specularly otherwise, from a generator seeded per ray.
 *
 * The directions' sines and cosines, the air's exp and TR_Decay's log10 are
 * the engine's deterministic DM_Sin, DM_Cos, DM_Exp and DM_Log10, not libm's
 * (#352, #362): libm's differ between C libraries, and clang fuses sinf and
 * cosf into a sincos that differs again. TR_PI is a double, as M_PI is in
 * glibc's and Apple's math.h but not in q_shared.h's fallback (MSVC). So the
 * field is the same bits with gcc and clang at any -O level, on x86-64 (SSE2)
 * and arm64, at -ffp-contract=off as the engine builds.
 *
 * Not under -ffast-math or with x87 maths, so this file, snd_sp_bvh.c and
 * snd_geometry.c (the scene's triangles) are built strict wherever the rest
 * is not (#357): -fno-fast-math -ffp-contract=off, with -msse2 -mfpmath=sse
 * on 32-bit x86 (the Makefile's SKEL_CFLAGS, as skel.c; /fp:precise
 * /arch:SSE2 in the MSVC projects and CMake). For that, the vectors it
 * normalises are this file's TR_Normalize and TR_Perpendicular, the same
 * sums as q_math.c's VectorNormalize and PerpendicularVector, which the
 * engine builds with its own flags (-ffast-math on MinGW, x87 on 32-bit).
 * DM_Sin, DM_Cos, DM_Exp and DM_Log10 stay in q_math.c: its pragmas undo
 * -ffast-math for them, but on 32-bit x86 they run on x87, whose wider
 * doubles (MinGW's default) could, rarely, round a float result the other
 * way; the test scene's fields match there. A rotated mover's triangles are
 * as exact as its axes, which come from libm's sin and cos (AnglesToAxis).
 */

#include "snd_tracer.h"
#include "snd_thread.h"

#define TR_PI	3.14159265358979323846	// double everywhere (see above)

// q_math.c's VectorNormalize, in this file's maths (see above)
static float TR_Normalize( vec3_t v ) {
	float length, ilength;
	length = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
	if ( length ) {
		ilength = 1 / (float)sqrt( length );
		length *= ilength;
		v[0] *= ilength;
		v[1] *= ilength;
		v[2] *= ilength;
	}
	return length;
}

// q_math.c's PerpendicularVector (its ProjectPointOnPlane inline): a unit
// vector perpendicular to unit src
static void TR_Perpendicular( vec3_t dst, const vec3_t src ) {
	int pos = 0, i;
	float minelem = 1.0f, inv_denom, d;
	vec3_t tempvec, n;
	for ( i = 0; i < 3; i++ ) {
		if ( fabs( src[i] ) < minelem ) {
			pos = i;
			minelem = fabs( src[i] );
		}
	}
	tempvec[0] = tempvec[1] = tempvec[2] = 0.0f;
	tempvec[pos] = 1.0f;
	inv_denom = 1.0f / DotProduct( src, src );
	d = DotProduct( src, tempvec ) * inv_denom;
	n[0] = src[0] * inv_denom;
	n[1] = src[1] * inv_denom;
	n[2] = src[2] * inv_denom;
	dst[0] = tempvec[0] - d * n[0];
	dst[1] = tempvec[1] - d * n[1];
	dst[2] = tempvec[2] - d * n[2];
	TR_Normalize( dst );
}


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
	if ( !s )
		return NULL;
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
		TR_Normalize( s->normals[i] );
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


const bvhTree_t *TR_SceneTree( const trScene_t *s ) {
	return s->bvh;
}


const float *TR_SceneNormal( const trScene_t *s, int tri ) {
	return s->normals[tri];
}


int TR_SceneMaterial( const trScene_t *s, int tri ) {
	return s->materials[tri];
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
	if ( order < 3 )
		return;
	// order 3 (#344): the early fill's direction
	y[9] = 0.59004359f * yy * ( 3.0f * x * x - yy * yy );
	y[10] = 2.89061144f * x * yy * z;
	y[11] = 0.45704580f * yy * ( 5.0f * z * z - 1.0f );
	y[12] = 0.37317633f * z * ( 5.0f * z * z - 3.0f );
	y[13] = 0.45704580f * x * ( 5.0f * z * z - 1.0f );
	y[14] = 1.44530572f * z * ( x * x - yy * yy );
	y[15] = 0.59004359f * x * ( x * x - 3.0f * yy * yy );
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


// x^TR_SPECULAR_EXP (100) by squaring: x^64 x^32 x^4
static ID_INLINE float TR_Pow100( float x ) {
	const float x2 = x * x, x4 = x2 * x2, x8 = x4 * x4, x16 = x8 * x8, x32 = x16 * x16;
	return x32 * x32 * x32 * x4;
}




// a cosine-weighted direction about unit normal n
static void TR_Diffuse( const vec3_t n, unsigned *rng, vec3_t out ) {
	const float u1 = TR_Random( rng ), u2 = TR_Random( rng );
	const float r = sqrtf( u1 ), phi = 2.0f * TR_PI * u2;
	const float a = r * DM_Cos( phi ), b = r * DM_Sin( phi ), c = sqrtf( MAX( 0.0f, 1.0f - u1 ) );
	vec3_t t, s;
	TR_Perpendicular( t, n );
	CrossProduct( n, t, s );
	out[0] = a * t[0] + b * s[0] + c * n[0];
	out[1] = a * t[1] + b * s[1] + c * n[1];
	out[2] = a * t[2] + b * s[2] + c * n[2];
	TR_Normalize( out );
}


// whether the segment from start along unit dir for len units passes within
// TR_SPHERE_RADIUS of the listener or a source (one further off than that from the listener)
static qboolean TR_PassesNear( const vec3_t start, const vec3_t dir, float len, const vec3_t listener,
		const vec3_t *sources, int numSources ) {
	const float r = TR_SPHERE_RADIUS * SND_UNITS_PER_METRE;
	int k;
	for ( k = -1; k < numSources; k++ ) {
		const float *c = k < 0 ? listener : sources[k];
		vec3_t to;
		float along, off;
		if ( k >= 0 && Distance( listener, c ) <= r )
			continue;
		VectorSubtract( c, start, to );
		along = DotProduct( to, dir );
		if ( along < 0.0f || along > len )
			continue;
		off = DotProduct( to, to ) - along * along;
		if ( off <= r * r )
			return qtrue;
	}
	return qfalse;
}


/*
 * The rays are traced in chunks of TR_CHUNK_RAYS, each into a field of its
 * own, and the chunks' fields are added to the result in the chunks' order.
 * Workers take chunks as they come free, but the sums are the same for any
 * number of them, so the field is too. A trace in parts (TR_TraceRays)
 * whose parts start on chunks' starts adds the same chunks in the same order.
 */

// what one trace shares between its workers
typedef struct {
	const trScene_t		*scene;
	const trScene_t		*over;			// a second scene, or NULL (TR_TraceOver)
	const trSettings_t	*set;
	const float			*listener;
	const vec3_t		*sources;
	int					numSources;
	trField_t			*fields;
	float				direct[TR_MAX_SOURCES];		// m from the listener to each source
	int					channels, bins;
	int					size;			// floats of one source's field
	int					firstRay, lastRay;	// the rays traced: firstRay to lastRay - 1 of set->rays
	int					numChunks;		// the chunks up to lastRay's, the first counted from ray 0
	sndAtomic_t			next;			// the next chunk to take
	sndMutex_t			lock;			// over the rest
	int					committed;		// the chunks added to fields so far
	float				**done;			// per chunk: its field, until it's added
	int					**doneSlot;		// and the slot that holds it, freed once added
} trWork_t;

// a worker, with two chunks' fields: one can wait to be added while the other is filled
typedef struct {
	trWork_t	*work;
	float		*buf[2];
	int			slot[2];		// the chunk in each, -1 for none
	trStats_t	stats;
	sndTask_t	task;
	sndThread_t	thread;
	qboolean	started;
} trWorker_t;


// one ray from the listener, its hits sending energy into field (sources' fields one after another)
static void TR_Ray( const trWork_t *w, int r, float *field, trStats_t *stats ) {
	const trScene_t *scene = w->scene;
	const trSettings_t *set = w->set;
	const vec3_t *sources = w->sources;
	const int numSources = w->numSources;
	const float upm = SND_UNITS_PER_METRE;
	const float budget = set->duration * SND_SPEED_OF_SOUND;		// m of path
	const float scalar = 4.0f * TR_PI / MAX( set->rays, 1 );
	const float lobeNorm = ( TR_SPECULAR_EXP + 2.0f ) / ( 8.0f * TR_PI );
	const float minDist = MAX( set->minDistance, 1e-3f );
	// the r-th direction of a Fibonacci sphere
	const float z = 1.0f - ( 2.0f * r + 1.0f ) / set->rays;
	const float rad = sqrtf( MAX( 0.0f, 1.0f - z * z ) );
	const float phi = r * 2.39996323f;		// the golden angle
	float carried[SND_BANDS], harm[TR_MAX_CHANNELS], path = 0.0f;
	unsigned rng = TR_Seed( set->seed, r );
	vec3_t dir, start;
	int bounce, b, k;

	dir[0] = rad * DM_Cos( phi );
	dir[1] = rad * DM_Sin( phi );
	dir[2] = z;
	TR_Harmonics( dir, set->order, harm );
	VectorCopy( w->listener, start );
	for ( b = 0; b < SND_BANDS; b++ )
		carried[b] = 1.0f;

	for ( bounce = 0; bounce < set->bounces; bounce++ ) {
		const float reach = MIN( budget - path, 2048.0f ) * upm;	// units
		vec3_t end, hit, normal;
		const trScene_t *hitScene;
		const float *refl;
		float frac, dist, scat;
		int tri, mat;

		if ( reach <= 0.0f )
			break;
		VectorMA( start, reach, dir, end );
		frac = BVH_TraceTri( scene->bvh, start, end, &tri );
		stats->casts++;
		hitScene = scene;
		if ( w->over ) {
			// the nearer of the two scenes' hits
			int overTri;
			const float overFrac = BVH_TraceTri( w->over->bvh, start, end, &overTri );
			if ( overTri >= 0 && ( tri < 0 || overFrac < frac ) ) {
				frac = overFrac;
				tri = overTri;
				hitScene = w->over;
			}
		}
		if ( tri < 0 )
			break;		// out of the level
		dist = frac * reach / upm;
		if ( dist <= TR_SPHERE_RADIUS )
			break;		// against a surface
		if ( bounce > 0 && TR_PassesNear( start, dir, frac * reach, w->listener, sources, numSources ) )
			break;		// through the listener or a source
		VectorCopy( hitScene->normals[tri], normal );
		if ( DotProduct( normal, dir ) > 0.0f )
			VectorNegate( normal, normal );		// either side reflects
		VectorMA( start, frac * reach, dir, hit );
		VectorMA( hit, TR_SURFACE_OFFSET * upm, normal, hit );
		mat = hitScene->materials[tri];
		refl = hitScene->reflect[mat];
		scat = hitScene->scattering[mat];
		path += dist;
		stats->hits++;

		// diffuse rain: what reaches each source from here, back along the ray
		for ( k = 0; k < numSources; k++ ) {
			float *f = field + k * w->size;
			vec3_t toSrc, half;
			float d, cosS, brdf, spec, e, delay;
			int bin, c;

			VectorSubtract( sources[k], hit, toSrc );
			cosS = DotProduct( toSrc, normal );
			if ( cosS <= 0.0f )
				continue;		// behind the surface
			d = VectorLength( toSrc );
			if ( d < 1e-3f )
				continue;
			stats->casts++;
			if ( BVH_Blocked( scene->bvh, hit, sources[k], 0.1f ) || ( w->over && BVH_Blocked( w->over->bvh, hit, sources[k], 0.1f ) ) )
				continue;
			VectorScale( toSrc, 1.0f / d, toSrc );
			cosS /= d;
			d /= upm;
			if ( d <= minDist )
				continue;		// as Steam Audio: too near to count
			delay = ( path + d - w->direct[k] ) / SND_SPEED_OF_SOUND;
			if ( delay < 0.0f )
				continue;		// ahead of the direct sound (by the surface offset): as Steam Audio, not counted
			bin = (int)( delay / TR_BIN_SECONDS );
			if ( bin >= w->bins )
				continue;
			VectorSubtract( toSrc, dir, half );
			TR_Normalize( half );
			spec = DotProduct( half, normal );
			brdf = scat * cosS / TR_PI + ( spec > 0.0f && bounce >= set->specularFrom ? ( 1.0f - scat ) * lobeNorm * TR_Pow100( spec ) : 0.0f );
			e = scalar * brdf / ( 4.0f * TR_PI * d * d );
			for ( b = 0; b < SND_BANDS; b++ ) {
				const float air = set->air[b] > 0.0f ? DM_Exp( -set->air[b] * delay * SND_SPEED_OF_SOUND ) : 1.0f;
				const float eb = e * refl[b] * carried[b] * air;
				for ( c = 0; c < w->channels; c++ )
					f[( c * SND_BANDS + b ) * w->bins + bin] += harm[c] * eb;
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
			TR_Normalize( dir );
		}
	}
}


// adds the chunks that are done to the fields, in order; under the lock
static void TR_Commit( trWork_t *w ) {
	while ( w->committed < w->numChunks && w->done[w->committed] ) {
		const float *src = w->done[w->committed];
		int k, i;
		for ( k = 0; k < w->numSources; k++ ) {
			float *dst = w->fields[k].data;
			for ( i = 0; i < w->size; i++ )
				dst[i] += src[i];
			src += w->size;
		}
		*w->doneSlot[w->committed] = -1;		// its buffer is free
		w->done[w->committed] = NULL;
		w->committed++;
	}
}


static void TR_Work( void *arg ) {
	trWorker_t *me = (trWorker_t *)arg;
	trWork_t *w = me->work;
	trStats_t stats;		// its own, off the shared cache lines

	Com_Memset( &stats, 0, sizeof( stats ) );
	for ( ;; ) {
		const int chunk = Snd_AtomicAdd( &w->next, 1 );
		int s = -1, r, last;

		if ( chunk >= w->numChunks )
			break;
		// a free buffer: both may wait for an earlier chunk another worker has
		while ( s < 0 ) {
			Snd_Lock( &w->lock );
			if ( me->slot[0] < 0 )
				s = 0;
			else if ( me->slot[1] < 0 )
				s = 1;
			if ( s >= 0 )
				me->slot[s] = chunk;
			Snd_Unlock( &w->lock );
			if ( s < 0 )
				Snd_SleepMs( 0 );
		}
		Com_Memset( me->buf[s], 0, (size_t)w->numSources * w->size * sizeof( float ) );
		last = MIN( w->lastRay, ( chunk + 1 ) * TR_CHUNK_RAYS );
		for ( r = MAX( w->firstRay, chunk * TR_CHUNK_RAYS ); r < last; r++ )
			TR_Ray( w, r, me->buf[s], &stats );

		Snd_Lock( &w->lock );
		w->done[chunk] = me->buf[s];
		w->doneSlot[chunk] = &me->slot[s];
		TR_Commit( w );
		Snd_Unlock( &w->lock );
	}
	me->stats = stats;
}


int TR_DefaultThreads( void ) {
	return (int)Com_Clamp( 1, TR_MAX_THREADS, Snd_NumCPUs() / 2 );
}


void TR_Trace( const trScene_t *scene, const trSettings_t *set, const vec3_t listener,
		const vec3_t *sources, int numSources, trField_t *fields, trStats_t *stats ) {
	TR_TraceOver( scene, NULL, set, listener, sources, numSources, fields, stats );
}


void TR_TraceOver( const trScene_t *scene, const trScene_t *over, const trSettings_t *set, const vec3_t listener,
		const vec3_t *sources, int numSources, trField_t *fields, trStats_t *stats ) {
	trTrace_t *trace = TR_TraceStart( scene, over, set, listener, sources, numSources, fields );
	TR_TraceRays( trace, 0, set->rays, stats );
	TR_TraceEnd( &trace );
}


// a trace in parts: its work, and its workers with their chunks' fields, made once
struct trTrace_s {
	trWork_t	w;
	trWorker_t	*workers;
	int			numWorkers;		// those with their fields: at most this many trace a part
	int			made;			// workers allocated, to free
};


trTrace_t *TR_TraceStart( const trScene_t *scene, const trScene_t *over, const trSettings_t *set, const vec3_t listener,
		const vec3_t *sources, int numSources, trField_t *fields ) {
	trTrace_t *t;
	trWork_t *w;
	int k, i, numChunks;

	for ( k = 0; k < numSources; k++ )
		TR_FieldClear( &fields[k] );
	if ( !scene || numSources <= 0 || set->rays <= 0 )
		return NULL;
	if ( numSources > TR_MAX_SOURCES ) {
		Com_Printf( S_COLOR_YELLOW "TR_Trace: %i sources, at most %i traced\n", numSources, TR_MAX_SOURCES );
		numSources = TR_MAX_SOURCES;
	}
	for ( k = 1; k < numSources; k++ ) {
		if ( fields[k].channels != fields[0].channels || fields[k].bins != fields[0].bins ) {
			Com_Printf( S_COLOR_YELLOW "TR_Trace: the fields differ in size\n" );
			return NULL;
		}
	}

	t = calloc( 1, sizeof( *t ) );
	if ( !t ) {
		Com_Printf( S_COLOR_YELLOW "TR_Trace: out of memory\n" );
		return NULL;
	}
	w = &t->w;
	Snd_MutexInit( &w->lock );
	w->scene = scene;
	w->over = over;
	w->set = set;
	w->listener = listener;
	w->sources = sources;
	w->numSources = numSources;
	w->fields = fields;
	for ( k = 0; k < numSources; k++ )
		w->direct[k] = Distance( listener, sources[k] ) / SND_UNITS_PER_METRE;
	w->channels = fields[0].channels;
	w->bins = fields[0].bins;
	w->size = w->channels * SND_BANDS * w->bins;
	numChunks = ( set->rays + TR_CHUNK_RAYS - 1 ) / TR_CHUNK_RAYS;
	t->made = (int)Com_Clamp( 1, MIN( TR_MAX_THREADS, numChunks ), set->threads );

	w->done = calloc( numChunks, sizeof( *w->done ) );
	w->doneSlot = calloc( numChunks, sizeof( *w->doneSlot ) );
	t->workers = calloc( t->made, sizeof( *t->workers ) );
	if ( !w->done || !w->doneSlot || !t->workers ) {
		Com_Printf( S_COLOR_YELLOW "TR_Trace: out of memory\n" );
		t->made = 0;
		TR_TraceEnd( &t );
		return NULL;
	}
	for ( i = 0; i < t->made; i++ ) {
		t->workers[i].work = w;
		t->workers[i].slot[0] = t->workers[i].slot[1] = -1;
		t->workers[i].buf[0] = malloc( (size_t)numSources * w->size * sizeof( float ) );
		t->workers[i].buf[1] = malloc( (size_t)numSources * w->size * sizeof( float ) );
		if ( !t->workers[i].buf[0] || !t->workers[i].buf[1] )
			break;		// fewer workers
	}
	t->numWorkers = i;
	if ( t->numWorkers < 1 ) {
		Com_Printf( S_COLOR_YELLOW "TR_Trace: out of memory\n" );
		TR_TraceEnd( &t );
		return NULL;
	}
	return t;
}


void TR_TraceRays( trTrace_t *t, int first, int last, trStats_t *stats ) {
	trWork_t *w;
	trWorker_t *workers;
	int i, numWorkers, firstChunk;

	if ( stats )
		Com_Memset( stats, 0, sizeof( *stats ) );
	if ( !t )
		return;
	w = &t->w;
	workers = t->workers;
	first = MAX( first, 0 );
	last = MIN( last, w->set->rays );
	if ( first >= last )
		return;
	w->firstRay = first;
	w->lastRay = last;
	w->numChunks = ( last + TR_CHUNK_RAYS - 1 ) / TR_CHUNK_RAYS;
	firstChunk = first / TR_CHUNK_RAYS;
	Snd_AtomicSet( &w->next, firstChunk );
	w->committed = firstChunk;		// each part commits every chunk it takes: their fields are free again
	numWorkers = MIN( t->numWorkers, w->numChunks - firstChunk );

	// this thread is the first worker; any that don't start leave their chunks to the others
	for ( i = 1; i < numWorkers; i++ ) {
		workers[i].task.func = TR_Work;
		workers[i].task.arg = &workers[i];
		workers[i].started = Snd_TaskStart( &workers[i].thread, &workers[i].task );
	}
	TR_Work( &workers[0] );
	for ( i = 1; i < numWorkers; i++ ) {
		if ( workers[i].started )
			Snd_ThreadJoin( &workers[i].thread );
	}

	if ( stats ) {
		stats->threads = 1;
		for ( i = 0; i < numWorkers; i++ ) {
			stats->casts += workers[i].stats.casts;
			stats->hits += workers[i].stats.hits;
			if ( i > 0 && workers[i].started )
				stats->threads++;
		}
	}
}


void TR_TraceEnd( trTrace_t **trace ) {
	trTrace_t *t = *trace;
	int i;
	if ( !t )
		return;
	for ( i = 0; i < t->made; i++ ) {
		free( t->workers[i].buf[0] );
		free( t->workers[i].buf[1] );
	}
	Snd_MutexDestroy( &t->w.lock );
	free( t->w.done );
	free( t->w.doneSlot );
	free( t->workers );
	free( t );
	*trace = NULL;
}


// the time the decay curve (dB at the bins' starts) first falls to level,
// linear between bins; the curve starts at 0 dB
static double TR_Crossing( const double *edc, int bins, float binSeconds, double level ) {
	int i;
	if ( level >= 0.0 )
		return 0.0;
	for ( i = 1; i < bins; i++ ) {
		if ( edc[i] <= -999.0 )
			return i * binSeconds;		// nothing after: it falls at the end of the last bin with energy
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
	if ( !edc )
		return;
	for ( i = bins - 1; i >= 0; i-- ) {
		sum += MAX( energy[i], 0.0f );
		edc[i] = sum;
	}
	out->total = (float)sum;
	if ( sum <= 0.0 ) {
		free( edc );
		return;
	}
	// in dB with the engine's deterministic log10, not libm's (#362): the rooms'
	// T60 and EDT come from this. A level below float's range counts as silence
	for ( i = 0; i < bins; i++ ) {
		const float level = (float)( edc[i] / sum );
		edc[i] = level > 0.0f ? 10.0 * DM_Log10( level ) : -1000.0;
	}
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
