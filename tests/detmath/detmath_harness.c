/*
 * Exercises the deterministic maths (DM_* in code/qcommon/q_math.c) over a
 * fixed set of inputs and prints, per function, a hash of every result's bits
 * and the largest error against libm in float ulps. run_detmath.py builds this
 * with several compilers and flags; the hashes must match across all builds.
 */
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../code/qcommon/q_shared.h"

/* q_math.c refers to these; the harness doesn't need them to work */
void QDECL Com_Error( errorParm_t level, const char *fmt, ... ) { (void)level; (void)fmt; for ( ;; ) {} }
void QDECL Com_Printf( const char *fmt, ... ) { (void)fmt; }

static uint32_t rng = 12345u;
static uint32_t next( void ) { rng = rng * 1664525u + 1013904223u; return rng; }

/* a float from raw bits, finite only */
static float random_float( float maxabs ) {
	for ( ;; ) {
		floatint_t fi;
		fi.u = next();
		if ( fi.f == fi.f && fabsf( fi.f ) <= maxabs )
			return fi.f;
	}
}

static float uniform( float lo, float hi ) {
	return lo + ( hi - lo ) * (float)( next() >> 8 ) / 16777216.0f;
}

typedef struct {
	const char *name;
	uint64_t hash;
	double maxulp;		/* game-sized inputs */
	double maxulpWide;	/* raw-bit inputs */
	long count;
} stat_t;

static void add( stat_t *s, float got, double want, int wide ) {
	floatint_t fi;
	double ulp, err;
	int i;
	fi.f = got;
	for ( i = 0; i < 4; i++ ) {
		s->hash ^= fi.b[i];
		s->hash *= 0x100000001b3ULL;
	}
	s->count++;
	if ( want != want || got != got )
		return;
	ulp = nextafterf( (float)fabs( want ), INFINITY ) - (float)fabs( want );
	if ( ulp == 0 || ulp != ulp )
		return;
	err = fabs( (double)got - want ) / ulp;
	if ( wide ) {
		if ( err > s->maxulpWide )
			s->maxulpWide = err;
	} else if ( err > s->maxulp ) {
		s->maxulp = err;
	}
}

int main( void ) {
	stat_t st[8] = {
		{ "sin", 0xcbf29ce484222325ULL, 0, 0, 0 }, { "cos", 0xcbf29ce484222325ULL, 0, 0, 0 },
		{ "atan2", 0xcbf29ce484222325ULL, 0, 0, 0 }, { "acos", 0xcbf29ce484222325ULL, 0, 0, 0 },
		{ "sqrt", 0xcbf29ce484222325ULL, 0, 0, 0 }, { "anglevectors", 0xcbf29ce484222325ULL, 0, 0, 0 },
		{ "exp", 0xcbf29ce484222325ULL, 0, 0, 0 }, { "log10", 0xcbf29ce484222325ULL, 0, 0, 0 },
	};
	const float specials[] = { 0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 1.5707964f, 3.1415927f, -3.1415927f,
		6.2831855f, 1e-30f, -1e-30f, 1e30f, -1e30f, INFINITY, -INFINITY, NAN };
	int i, j;
	long rangeErrors = 0;

	/* sin, cos of every magnitude: [-1, 1] up to the reduction limit, NaN beyond */
	for ( i = 0; i < 200000; i++ ) {
		float x = random_float( 3e38f );
		float s = DM_Sin( x ), c = DM_Cos( x );
		if ( fabsf( x ) <= 1.6e6f ? !( s >= -1.0f && s <= 1.0f && c >= -1.0f && c <= 1.0f ) : !( s != s && c != c ) )
			rangeErrors++;
	}

	/* sin, cos: game-sized angles, random bits up to 1e6, specials */
	for ( i = 0; i < 200000; i++ ) {
		float x = i < 100000 ? uniform( -100.0f, 100.0f ) : random_float( 1e6f );
		add( &st[0], DM_Sin( x ), sin( (double)x ), i >= 100000 );
		add( &st[1], DM_Cos( x ), cos( (double)x ), i >= 100000 );
	}
	for ( i = 0; i < (int)( sizeof( specials ) / sizeof( specials[0] ) ); i++ ) {
		add( &st[0], DM_Sin( specials[i] ), NAN, 1 );
		add( &st[1], DM_Cos( specials[i] ), NAN, 1 );
	}

	/* atan2: random pairs over game ranges and raw bits, every special pair */
	for ( i = 0; i < 200000; i++ ) {
		float y = i < 100000 ? uniform( -4096.0f, 4096.0f ) : random_float( 1e30f );
		float x = i < 100000 ? uniform( -4096.0f, 4096.0f ) : random_float( 1e30f );
		add( &st[2], DM_Atan2( y, x ), atan2( (double)y, (double)x ), i >= 100000 );
	}
	for ( i = 0; i < (int)( sizeof( specials ) / sizeof( specials[0] ) ); i++ )
		for ( j = 0; j < (int)( sizeof( specials ) / sizeof( specials[0] ) ); j++ )
			add( &st[2], DM_Atan2( specials[i], specials[j] ), atan2( (double)specials[i], (double)specials[j] ), 1 );

	/* acos over [-1.1, 1.1] (clamped outside [-1, 1] like Q_acos) */
	for ( i = 0; i < 200000; i++ ) {
		float c = uniform( -1.1f, 1.1f );
		double cc = c > 1.0f ? 1.0 : c < -1.0f ? -1.0 : c;
		add( &st[3], DM_Acos( c ), acos( cc ), 0 );
	}

	/* sqrt */
	for ( i = 0; i < 200000; i++ ) {
		float x = i < 100000 ? uniform( 0.0f, 1e6f ) : fabsf( random_float( 1e38f ) );
		add( &st[4], DM_Sqrt( x ), sqrt( (double)x ), i >= 100000 );
	}
	for ( i = 0; i < (int)( sizeof( specials ) / sizeof( specials[0] ) ); i++ )
		add( &st[4], DM_Sqrt( specials[i] ), NAN, 1 );

	/* exp: game-sized (the tracer's air: -20 to 0, and up to 20), then float's whole range and past it */
	for ( i = 0; i < 200000; i++ ) {
		float x = i < 100000 ? uniform( -20.0f, 20.0f ) : uniform( -120.0f, 100.0f );
		add( &st[6], DM_Exp( x ), exp( (double)x ), i >= 100000 );
	}
	for ( i = 0; i < (int)( sizeof( specials ) / sizeof( specials[0] ) ); i++ )
		add( &st[6], DM_Exp( specials[i] ), exp( (double)specials[i] ), 1 );

	/* log10: game-sized is the tracer's decay curve (TR_Decay), levels in (0, 1] from
	   random bits, so of every exponent, subnormals included; then random positive
	   floats across every exponent, up to 3.4e38 */
	for ( i = 0; i < 200000; i++ ) {
		float x = fabsf( i < 100000 ? random_float( 1.0f ) : random_float( 3.4e38f ) );
		add( &st[7], DM_Log10( x ), log10( (double)x ), i >= 100000 );
	}
	for ( i = 0; i < (int)( sizeof( specials ) / sizeof( specials[0] ) ); i++ )
		add( &st[7], DM_Log10( specials[i] ), log10( (double)specials[i] ), 1 );

	/* AngleVectors: hash only (reference would need the same float rounding) */
	for ( i = 0; i < 50000; i++ ) {
		vec3_t a, f, r, u;
		a[0] = uniform( -90.0f, 90.0f ); a[1] = uniform( -360.0f, 360.0f ); a[2] = uniform( -180.0f, 180.0f );
		DM_AngleVectors( a, f, r, u );
		for ( j = 0; j < 3; j++ ) {
			add( &st[5], f[j], NAN, 0 ); add( &st[5], r[j], NAN, 0 ); add( &st[5], u[j], NAN, 0 );
		}
	}

	printf( "{" );
	for ( i = 0; i < 8; i++ )
		printf( "%s\"%s\": {\"hash\": \"%016llx\", \"max_ulp\": %.3f, \"max_ulp_wide\": %.3g, \"count\": %ld}", i ? ", " : "",
			st[i].name, (unsigned long long)st[i].hash, st[i].maxulp, st[i].maxulpWide < 1e300 ? st[i].maxulpWide : 1e300, st[i].count );
	printf( ", \"range_errors\": %ld}\n", rangeErrors );
	return 0;
}
