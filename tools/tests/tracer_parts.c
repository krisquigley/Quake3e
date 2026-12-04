/* gcc -O2 -ffp-contract=off -Wall tools/tests/tracer_parts.c code/client/snd_tracer.c code/client/snd_sp_bvh.c \
 *     code/qcommon/q_shared.c code/qcommon/q_math.c -lm -pthread -o /tmp/tracer-parts-test
 * /tmp/tracer-parts-test
 *
 * The sound tracer (code/client/snd_tracer.c) in parts (#293): the rooms'
 * field model traces a room in slices of rays (TR_TraceRays) so that the
 * early fill can run between them. Parts that start on multiples of
 * TR_CHUNK_RAYS must add up to the whole trace (TR_TraceOver) bit for bit, on
 * one thread and on several, with a second scene over the first (the movers)
 * and with a ray count that ends inside a chunk. Parts that start elsewhere
 * must trace each ray once: the same energy, to rounding.
 *
 * At order 3 too (#344, the early fill's order-3 field): the same parts
 * check, and its terms of orders 0 and 1 must be the order-1 field's bit for
 * bit. Its hash is printed, for setting beside another platform's.
 *
 * The hashes of an order-1 field (a second, the room's) and of the order-3
 * one (the early part) must be TR_HASH_ORDER1 and TR_HASH_ORDER3 on every
 * platform and compiler, at -ffp-contract=off (#352): the tracer's sines,
 * cosines and exp are the engine's deterministic ones. A change to the tracer
 * that moves them updates both here.
 */
#include "../../code/client/snd_tracer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void QDECL Com_Printf( const char *fmt, ... ) { (void)fmt; }
void QDECL Com_Error( errorParm_t level, const char *fmt, ... ) { (void)level; (void)fmt; abort(); }

#define TR_HASH_ORDER1	0x042f5506u
#define TR_HASH_ORDER3	0x97f6b4f9u

static int failed;

static int checkOrder = 1;		// the fields' order for Check

// a box of eight corners, twelve triangles, of one material
static int AddBox( vec3_t *verts, int (*tris)[3], int *mats, int numVerts, int numTris, const vec3_t lo, const vec3_t hi, int mat ) {
	static const int faces[12][3] = {
		{ 0, 2, 1 }, { 1, 2, 3 }, { 4, 5, 6 }, { 5, 7, 6 }, { 0, 1, 4 }, { 1, 5, 4 },
		{ 2, 6, 3 }, { 3, 6, 7 }, { 0, 4, 2 }, { 2, 4, 6 }, { 1, 3, 5 }, { 3, 7, 5 } };
	int i;
	for ( i = 0; i < 8; i++ )
		VectorSet( verts[numVerts + i], ( i & 1 ) ? hi[0] : lo[0], ( i & 2 ) ? hi[1] : lo[1], ( i & 4 ) ? hi[2] : lo[2] );
	for ( i = 0; i < 12; i++ ) {
		tris[numTris + i][0] = numVerts + faces[i][0];
		tris[numTris + i][1] = numVerts + faces[i][1];
		tris[numTris + i][2] = numVerts + faces[i][2];
		mats[numTris + i] = mat;
	}
	return 12;
}

static size_t FieldFloats( const trField_t *f ) {
	return (size_t)f->channels * SND_BANDS * f->bins;
}

static double FieldSum( const trField_t *f ) {
	double sum = 0.0;
	size_t i;
	for ( i = 0; i < FieldFloats( f ); i++ )
		sum += f->data[i];
	return sum;
}

static unsigned FieldHash( const trField_t *f ) {
	unsigned hash = 2166136261u, u;
	size_t i;
	for ( i = 0; i < FieldFloats( f ); i++ ) {
		memcpy( &u, &f->data[i], sizeof( u ) );
		hash = ( hash ^ u ) * 16777619u;
	}
	return hash;
}

static void CheckHash( const char *what, unsigned hash, unsigned want ) {
	printf( "%s the %s field's hash %08x (want %08x)\n", hash == want ? "pass" : "FAIL", what, hash, want );
	if ( hash != want )
		failed = 1;
}

// the trace in parts of part rays, on threads, against the whole on one thread
static void Check( const char *what, const trScene_t *scene, const trScene_t *over, int rays, int part, int threads,
		const vec3_t listener, const vec3_t *sources, int numSources, qboolean exact ) {
	trField_t whole[2], parts[2];
	trSettings_t set;
	trTrace_t *trace;
	int k, first;

	memset( &set, 0, sizeof( set ) );
	set.rays = rays;
	set.bounces = 8;
	set.duration = 1.0f;
	set.order = checkOrder;
	set.minDistance = 1.0f;
	set.air[0] = TR_AIR_LOW;
	set.air[1] = TR_AIR_MID;
	set.air[2] = TR_AIR_HIGH;
	set.seed = 0x5eed2u;
	set.specularFrom = 0;
	for ( k = 0; k < numSources; k++ ) {
		if ( !TR_FieldAlloc( &whole[k], set.order, set.duration ) || !TR_FieldAlloc( &parts[k], set.order, set.duration ) ) {
			printf( "FAIL %s: out of memory\n", what );
			exit( 1 );
		}
	}

	set.threads = 1;
	TR_TraceOver( scene, over, &set, listener, sources, numSources, whole, NULL );
	set.threads = threads;
	trace = TR_TraceStart( scene, over, &set, listener, sources, numSources, parts );
	for ( first = 0; first < rays; first += part )
		TR_TraceRays( trace, first, first + part, NULL );
	TR_TraceEnd( &trace );

	for ( k = 0; k < numSources; k++ ) {
		const double a = FieldSum( &whole[k] ), b = FieldSum( &parts[k] );
		const int same = !memcmp( whole[k].data, parts[k].data, FieldFloats( &whole[k] ) * sizeof( float ) );
		const int ok = exact ? same : ( a > 0.0 && fabs( a - b ) <= 1e-5 * a );
		printf( "%s %s, source %i: %s (energy %.9g, %.9g)\n", ok ? "pass" : "FAIL", what, k,
			same ? "the same bit for bit" : "differs", a, b );
		if ( !ok || a <= 0.0 )
			failed = 1;
		TR_FieldFree( &whole[k] );
		TR_FieldFree( &parts[k] );
	}
}

int main( void ) {
	vec3_t verts[64];
	int tris[64][3], mats[64], numTris = 0;
	vec3_t lo, hi;
	const float absorption[2][SND_BANDS] = { { 0.05f, 0.07f, 0.10f }, { 0.20f, 0.35f, 0.55f } };
	const float scattering[2] = { 0.05f, 0.5f };
	const vec3_t listener = { 96.0f, -64.0f, 64.0f };
	const vec3_t sources[2] = { { -200.0f, 150.0f, 40.0f }, { 300.0f, 100.0f, 120.0f } };
	trScene_t *scene, *over;

	// a hall with a pillar, and a door in it as the second scene (the movers)
	VectorSet( lo, -512, -384, 0 );
	VectorSet( hi, 512, 384, 384 );
	numTris += AddBox( verts, tris, mats, 0, numTris, lo, hi, 0 );
	VectorSet( lo, -64, -64, 0 );
	VectorSet( hi, 64, 64, 384 );
	numTris += AddBox( verts, tris, mats, 8, numTris, lo, hi, 1 );
	scene = TR_BuildScene( (const vec3_t *)verts, (const int (*)[3])tris, mats, numTris, absorption, scattering, 2 );
	VectorSet( lo, 200, -200, 0 );
	VectorSet( hi, 216, -40, 128 );
	numTris = AddBox( verts, tris, mats, 0, 0, lo, hi, 1 );
	over = TR_BuildScene( (const vec3_t *)verts, (const int (*)[3])tris, mats, numTris, absorption, scattering, 2 );
	if ( !scene || !over ) {
		printf( "FAIL: no scene\n" );
		return 1;
	}

	Check( "2048 rays in parts of 256 (the rooms' slices), one thread", scene, over, 2048, 256, 1, listener, sources, 1, qtrue );
	Check( "2048 rays in parts of 256, four threads", scene, over, 2048, 256, 4, listener, sources, 1, qtrue );
	Check( "2000 rays, the last chunk short, in parts of 96, three threads, two sources", scene, over, 2000, 96, 3, listener, sources, 2, qtrue );
	Check( "2048 rays without the movers in parts of 32, one thread", scene, NULL, 2048, 32, 1, listener, sources, 1, qtrue );
	Check( "2048 rays in parts of 100, off the chunks: each ray once", scene, over, 2048, 100, 2, listener, sources, 2, qfalse );

	// order 3 (#344)
	checkOrder = 3;
	Check( "order 3, 2048 rays in parts of 256, four threads", scene, over, 2048, 256, 4, listener, sources, 2, qtrue );
	{
		trField_t f1, f3;
		trSettings_t set;
		int ok;
		memset( &set, 0, sizeof( set ) );
		set.rays = 2048;
		set.bounces = 8;
		set.duration = 0.1f;		// the early part
		set.minDistance = 1.0f;
		set.air[0] = TR_AIR_LOW;
		set.air[1] = TR_AIR_MID;
		set.air[2] = TR_AIR_HIGH;
		set.seed = 0x5eed2u;
		set.specularFrom = 1;		// as the fill traces it
		set.threads = 3;
		set.order = 1;
		if ( !TR_FieldAlloc( &f1, 1, set.duration ) || !TR_FieldAlloc( &f3, 3, set.duration ) ) {
			printf( "FAIL order 3: out of memory\n" );
			return 1;
		}
		TR_TraceOver( scene, over, &set, listener, sources, 1, &f1, NULL );
		set.order = 3;
		TR_TraceOver( scene, over, &set, listener, sources, 1, &f3, NULL );
		// channels 0 to 3 lead both layouts: [channel][band][bin]
		ok = f1.bins == f3.bins && !memcmp( f1.data, f3.data, (size_t)4 * SND_BANDS * f1.bins * sizeof( float ) ) && FieldSum( &f1 ) > 0.0;
		printf( "%s order 3's orders 0 and 1 are the order-1 field's bit for bit\n", ok ? "pass" : "FAIL" );
		if ( !ok )
			failed = 1;
		CheckHash( "order-3 (0.1 s, specular from the first bounce)", FieldHash( &f3 ), TR_HASH_ORDER3 );
		TR_FieldFree( &f1 );
		// the room's: order 1, a second, specular from the start
		set.order = 1;
		set.duration = 1.0f;
		set.specularFrom = 0;
		if ( !TR_FieldAlloc( &f1, 1, set.duration ) ) {
			printf( "FAIL order 1: out of memory\n" );
			return 1;
		}
		TR_TraceOver( scene, over, &set, listener, sources, 1, &f1, NULL );
		CheckHash( "order-1 (1 s)", FieldHash( &f1 ), TR_HASH_ORDER1 );
		TR_FieldFree( &f1 );
		TR_FieldFree( &f3 );
	}

	TR_FreeScene( &scene );
	TR_FreeScene( &over );
	return failed;
}
