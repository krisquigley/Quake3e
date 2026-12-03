/*
Determinism and rollback checks for code/physics (Jolt behind phys_public.h).

Written in C, so it also proves the engine (C) can link the wrapper.

  phys_test hashes <frames>   print the state hash of every frame
  phys_test check             run every check, exit 1 on a failure

The scene is a small arena: a floor and walls, a stack of boxes, two
capsules standing in for players, two kinematic "swords" swinging through
the stack, and a few spheres and hulls thrown in at different times.
Comparing the "hashes" output of builds with different compilers and
optimisation levels checks cross-build determinism (tests/physics/run_physics_tests.py).
*/

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "phys_public.h"

#define FRAME_TIME		( 1.0f / 60.0f )
#define THROWN_INDEX	512

typedef struct {
	physWorld_t	*world;
	physBody_t	swords[2];
	physBody_t	players[2];
	physBody_t	thrown;		/* the last body thrown in */
	int			frame;
} scene_t;

static int failures;

static void Print( const char *msg )
{
	fputs( msg, stderr );
}

static void Check( int ok, const char *what )
{
	printf( "%s: %s\n", ok ? "ok  " : "FAIL", what );
	if ( !ok )
		failures++;
}

static physBody_t AddBox( physWorld_t *w, physMotionType_t motion, float x, float y, float z, float hx, float hy, float hz )
{
	physBodyDesc_t d;

	memset( &d, 0, sizeof( d ) );
	d.shape = PHYS_SHAPE_BOX;
	d.motion = motion;
	d.origin[0] = x; d.origin[1] = y; d.origin[2] = z;
	d.halfExtents[0] = hx; d.halfExtents[1] = hy; d.halfExtents[2] = hz;
	d.friction = 0.6f;
	return Phys_AddBody( w, &d );
}

static void SceneInit( scene_t *s )
{
	physWorldDesc_t wd;
	physBodyDesc_t d;
	int i, j;

	memset( s, 0, sizeof( *s ) );
	memset( &wd, 0, sizeof( wd ) );
	s->world = Phys_CreateWorld( &wd );

	/* floor and four walls, 1024 x 1024 */
	AddBox( s->world, PHYS_MOTION_STATIC, 0, 0, -16, 512, 512, 16 );
	AddBox( s->world, PHYS_MOTION_STATIC, 528, 0, 128, 16, 512, 128 );
	AddBox( s->world, PHYS_MOTION_STATIC, -528, 0, 128, 16, 512, 128 );
	AddBox( s->world, PHYS_MOTION_STATIC, 0, 528, 128, 512, 16, 128 );
	AddBox( s->world, PHYS_MOTION_STATIC, 0, -528, 128, 512, 16, 128 );

	/* a 4 x 4 stack of 16-unit crates */
	for ( i = 0; i < 4; i++ )
		for ( j = 0; j < 4; j++ )
			AddBox( s->world, PHYS_MOTION_DYNAMIC, -48.0f + j * 33.0f, 0, 16.0f + i * 33.0f, 16, 16, 16 );

	/* two players: 15-unit radius, 56 units tall, 80 kg */
	for ( i = 0; i < 2; i++ ) {
		memset( &d, 0, sizeof( d ) );
		d.shape = PHYS_SHAPE_CAPSULE;
		d.motion = PHYS_MOTION_DYNAMIC;
		d.radius = 15;
		d.halfHeight = 13;
		d.origin[0] = i ? 160.0f : -160.0f;
		d.origin[2] = 28;
		d.mass = 80;
		d.group = 0x0004u << i;
		d.userData = 100 + i;
		s->players[i] = Phys_AddBody( s->world, &d );
	}

	/* their swords: kinematic, never hit their own player */
	for ( i = 0; i < 2; i++ ) {
		memset( &d, 0, sizeof( d ) );
		d.shape = PHYS_SHAPE_BOX;
		d.motion = PHYS_MOTION_KINEMATIC;
		d.halfExtents[0] = 20; d.halfExtents[1] = 1; d.halfExtents[2] = 3;
		d.origin[0] = i ? 120.0f : -120.0f;
		d.origin[2] = 40;
		d.group = 0x0010u << i;
		d.mask = PHYS_MASK_ALL & ~( 0x0004u << i );
		d.userData = 200 + i;
		s->swords[i] = Phys_AddBody( s->world, &d );
	}
}

static void SceneFrame( scene_t *s )
{
	physBodyDesc_t d;
	physBodyState_t ps;
	float t = s->frame * FRAME_TIME;
	int i;

	/* swing each sword around its player */
	for ( i = 0; i < 2; i++ ) {
		float angle = t * ( i ? -3.0f : 2.5f );
		float origin[3], quat[4];

		if ( !Phys_GetBodyState( s->world, s->players[i], &ps ) )
			continue;
		origin[0] = ps.origin[0] + 40.0f * cosf( angle );
		origin[1] = ps.origin[1] + 40.0f * sinf( angle );
		origin[2] = 40.0f;
		quat[0] = 0; quat[1] = 0;
		quat[2] = sinf( angle * 0.5f );
		quat[3] = cosf( angle * 0.5f );
		Phys_MoveKinematic( s->world, s->swords[i], origin, quat, FRAME_TIME );
	}

	/* walk the players towards each other */
	if ( s->frame % 10 == 0 ) {
		for ( i = 0; i < 2; i++ ) {
			float impulse[3] = { i ? -800.0f : 800.0f, 0, 0 };
			Phys_AddImpulse( s->world, s->players[i], impulse, NULL );
		}
	}

	/* throw something in now and then */
	if ( s->frame % 45 == 20 && s->frame < 400 ) {
		static const float hull[] = {
			-8, -8, -8,  8, -8, -8,  -8, 8, -8,  8, 8, -8,
			 0,  0, 12,  -4, 6, 4
		};
		memset( &d, 0, sizeof( d ) );
		d.motion = PHYS_MOTION_DYNAMIC;
		if ( ( s->frame / 45 ) & 1 ) {
			d.shape = PHYS_SHAPE_SPHERE;
			d.radius = 6;
			d.restitution = 0.5f;
		} else {
			d.shape = PHYS_SHAPE_CONVEX_HULL;
			d.points = hull;
			d.numPoints = 6;
		}
		d.origin[0] = -300.0f + s->frame;
		d.origin[1] = 200;
		d.origin[2] = 200;
		d.linearVelocity[0] = 150;
		d.linearVelocity[1] = -300;
		d.angularVelocity[2] = 4;
		/* a fixed index, as a game would use the entity number, so a
		   rollback that removes and re-adds it gets the same handle */
		s->thrown = Phys_AddBodyAt( s->world, &d, THROWN_INDEX + s->frame / 45 );
	}

	Phys_Step( s->world, FRAME_TIME, 1 );
	s->frame++;
}

static void SceneFree( scene_t *s )
{
	Phys_DestroyWorld( s->world );
	s->world = NULL;
}

static int Hashes( int frames )
{
	scene_t s;
	int i;

	SceneInit( &s );
	for ( i = 0; i < frames; i++ ) {
		SceneFrame( &s );
		printf( "%d %016llx\n", s.frame, Phys_HashState( s.world ) );
	}
	SceneFree( &s );
	return 0;
}

/* the same run twice in one process */
static void CheckRepeatable( void )
{
	scene_t a, b;
	int i, same = 1;

	SceneInit( &a );
	SceneInit( &b );
	for ( i = 0; i < 600; i++ ) {
		SceneFrame( &a );
		SceneFrame( &b );
		if ( Phys_HashState( a.world ) != Phys_HashState( b.world ) ) {
			same = 0;
			printf( "  differ at frame %d\n", a.frame );
			break;
		}
	}
	SceneFree( &a );
	SceneFree( &b );
	Check( same, "two identical runs give the same hash every frame (600 frames)" );
}

/* save, simulate, restore, re-simulate. Restoring needs the same bodies,
   so the window must not cross a frame that adds one. */
#define ROLLBACK_FRAMES	30

static void CheckRollback( void )
{
	scene_t s;
	unsigned long long expected[ROLLBACK_FRAMES];
	int size, i, ok = 1, contactsOk = 1;
	void *buf;
	physContact_t c1[64], c2[64];
	int n1 = 0, n2;

	SceneInit( &s );
	for ( i = 0; i < 300; i++ )
		SceneFrame( &s );

	size = -Phys_SaveState( s.world, NULL, 0 );
	buf = malloc( (size_t)size );
	Check( Phys_SaveState( s.world, buf, size ) == size, "save state" );
	printf( "  state is %d bytes for %d bodies\n", size, Phys_NumBodies( s.world ) );

	/* frames 300..329: the scene next adds a body at frame 335 */
	for ( i = 0; i < ROLLBACK_FRAMES; i++ ) {
		SceneFrame( &s );
		expected[i] = Phys_HashState( s.world );
		if ( i == ROLLBACK_FRAMES / 2 )
			n1 = Phys_GetContacts( s.world, c1, 64 );
	}

	for ( int round = 0; round < 3; round++ ) {
		s.frame = 300;
		ok &= Phys_RestoreState( s.world, buf, size );
		for ( i = 0; i < ROLLBACK_FRAMES; i++ ) {
			SceneFrame( &s );
			if ( Phys_HashState( s.world ) != expected[i] ) {
				printf( "  round %d differs at frame %d\n", round, s.frame );
				ok = 0;
				break;
			}
			if ( i == ROLLBACK_FRAMES / 2 ) {
				n2 = Phys_GetContacts( s.world, c2, 64 );
				if ( n1 != n2 || memcmp( c1, c2, sizeof( c1[0] ) * (size_t)n1 ) )
					contactsOk = 0;
			}
		}
	}
	Check( ok, "restore and re-simulate gives the same hashes (3 rounds)" );
	Check( contactsOk && n1 > 0, "re-simulated contacts match" );

	/* a restore into a freshly built world with the same bodies */
	{
		scene_t t;
		int j;
		unsigned long long h1, h2;

		SceneInit( &t );
		for ( j = 0; j < 300; j++ )
			SceneFrame( &t );
		h1 = Phys_HashState( t.world );
		Phys_RestoreState( s.world, buf, size );
		h2 = Phys_HashState( s.world );
		Check( h1 == h2, "a restored world equals a fresh run to the same frame" );
		SceneFree( &t );
	}

	/* bad buffers are refused without changing the world */
	{
		unsigned long long before = Phys_HashState( s.world );
		unsigned char *bad = malloc( (size_t)size );

		Check( !Phys_RestoreState( s.world, buf, size / 2 ), "a truncated state is refused" );
		memcpy( bad, buf, (size_t)size );
		bad[size - 7] ^= 0x40;
		Check( !Phys_RestoreState( s.world, bad, size ), "a corrupt state is refused" );
		Check( Phys_HashState( s.world ) == before, "a refused state leaves the world alone" );

		/* one more body: the saved state no longer fits this world */
		AddBox( s.world, PHYS_MOTION_DYNAMIC, 0, 0, 300, 8, 8, 8 );
		before = Phys_HashState( s.world );
		Check( !Phys_RestoreState( s.world, buf, size ), "a state for other bodies is refused" );
		Check( Phys_HashState( s.world ) == before, "  ...and the world is unchanged" );
		free( bad );
	}

	free( buf );
	SceneFree( &s );
}

static void CheckBasics( void )
{
	physWorldDesc_t wd;
	physBodyDesc_t d;
	physBodyState_t st;
	physRayResult_t ray;
	physWorld_t *w;
	physBody_t floor, ball;
	float start[3] = { 0, 0, 100 }, end[3] = { 0, 0, -100 };
	int i;

	memset( &wd, 0, sizeof( wd ) );
	w = Phys_CreateWorld( &wd );
	floor = AddBox( w, PHYS_MOTION_STATIC, 0, 0, -16, 256, 256, 16 );

	Check( Phys_CastRay( w, start, end, 0, &ray ) && ray.body == floor
		&& fabsf( ray.endpos[2] ) < 0.01f && ray.normal[2] > 0.99f, "ray hits the floor top at z=0" );

	memset( &d, 0, sizeof( d ) );
	d.shape = PHYS_SHAPE_SPHERE;
	d.motion = PHYS_MOTION_DYNAMIC;
	d.radius = 8;
	d.origin[2] = 200;
	ball = Phys_AddBody( w, &d );
	Check( ball != PHYS_INVALID_BODY, "add a sphere" );

	/* free fall for 0.25 s at 800 u/s^2: about 25 units */
	for ( i = 0; i < 15; i++ )
		Phys_Step( w, FRAME_TIME, 1 );
	Phys_GetBodyState( w, ball, &st );
	Check( st.origin[2] < 180.0f && st.origin[2] > 170.0f, "gravity in game units" );

	for ( i = 0; i < 240; i++ )
		Phys_Step( w, FRAME_TIME, 1 );
	Phys_GetBodyState( w, ball, &st );
	Check( fabsf( st.origin[2] - 8.0f ) < 1.0f, "the sphere comes to rest on the floor" );

	d.shape = PHYS_SHAPE_CAPSULE;
	d.radius = 0;
	Check( Phys_AddBody( w, &d ) == PHYS_INVALID_BODY, "a degenerate shape is refused" );

	Phys_RemoveBody( w, ball );
	Check( !Phys_GetBodyState( w, ball, &st ), "a removed body is gone" );
	Phys_RemoveBody( w, ball ); /* twice is harmless */
	Check( Phys_NumBodies( w ) == 1, "body count" );

	/* calls that make no sense for a static body are ignored, not a crash */
	{
		float to[3] = { 10, 0, -16 }, v[3] = { 0, 0, 100 };
		unsigned long long h = Phys_HashState( w );
		Phys_MoveKinematic( w, floor, to, NULL, FRAME_TIME );
		Phys_SetBodyVelocity( w, floor, v, v );
		Phys_AddImpulse( w, floor, v, NULL );
		Check( Phys_HashState( w ) == h, "kinematic moves, velocity and impulses on a static body are ignored" );
		Check( !Phys_CastRay( w, NULL, end, 0, &ray ), "a ray with no start is refused" );
	}

	/* fixed handles */
	d.shape = PHYS_SHAPE_SPHERE;
	d.radius = 4;
	Check( Phys_AddBodyAt( w, &d, 77 ) == 77, "Phys_AddBodyAt uses the index as the handle" );
	Check( Phys_AddBodyAt( w, &d, 77 ) == PHYS_INVALID_BODY, "  ...and refuses an index in use" );
	Check( Phys_AddBodyAt( w, &d, 1 << 20 ) == PHYS_INVALID_BODY, "  ...and one past maxBodies" );
	Phys_RemoveBody( w, 77 );
	Check( Phys_AddBodyAt( w, &d, 77 ) == 77, "  ...and gives the same handle when re-added" );

	Phys_DestroyWorld( w );
}

/* level geometry: hulls in one compound body, degenerate ones skipped */
static void CheckCompound( void )
{
	static const float points[] = {
		/* a 64-unit floor slab, z -8..0 */
		-32, -32, -8,  32, -32, -8,  -32, 32, -8,  32, 32, -8,
		-32, -32,  0,  32, -32,  0,  -32, 32,  0,  32, 32,  0,
		/* a flat quad: no volume */
		0, 0, 50,  10, 0, 50,  0, 10, 50,  10, 10, 50,
		/* two points */
		0, 0, 0,  1, 1, 1,
		/* a pillar at x 100, z 0..64 */
		96, -4, 0,  104, -4, 0,  96, 4, 0,  104, 4, 0,
		96, -4, 64, 104, -4, 64, 96, 4, 64, 104, 4, 64
	};
	static const int counts[] = { 8, 4, 2, 8 };
	physWorldDesc_t wd;
	physBodyDesc_t d;
	physRayResult_t ray;
	physWorld_t *w;
	physBody_t body;
	int skipped = -1;
	float down[2][3] = { { 0, 0, 100 }, { 0, 0, -100 } };
	float across[2][3] = { { 50, 0, 32 }, { 200, 0, 32 } };

	memset( &wd, 0, sizeof( wd ) );
	w = Phys_CreateWorld( &wd );
	memset( &d, 0, sizeof( d ) );
	d.motion = PHYS_MOTION_STATIC;
	body = Phys_AddCompound( w, &d, -1, points, counts, 4, &skipped );
	Check( body != PHYS_INVALID_BODY && skipped == 2, "a compound of hulls, the two degenerate ones skipped" );
	Check( Phys_CastRay( w, down[0], down[1], 0, &ray ) && ray.body == body && fabsf( ray.endpos[2] ) < 0.01f,
		"  ...a ray hits the slab's top at z=0" );
	Check( Phys_CastRay( w, across[0], across[1], 0, &ray ) && fabsf( ray.endpos[0] - 96.0f ) < 0.01f,
		"  ...and the pillar's face at x=96" );
	Check( Phys_AddCompound( w, &d, -1, points + 8 * 3, counts + 1, 2, &skipped ) == PHYS_INVALID_BODY && skipped == 2,
		"  ...nothing usable gives no body" );
	Phys_DestroyWorld( w );
}

/*
Per-hull materials: one compound of three floor slabs, the first
frictionless, the second with the body's own friction (1) and restitution
(0), the third bouncy. A box slid along each and a sphere dropped on each
must feel its own slab's material.
*/
static void SlabHull( float *p, float x0, float x1 )
{
	int i;
	for ( i = 0; i < 8; i++ ) {
		p[i * 3 + 0] = ( i & 1 ) ? x1 : x0;
		p[i * 3 + 1] = ( i & 2 ) ? 512.0f : -512.0f;
		p[i * 3 + 2] = ( i & 4 ) ? 0.0f : -16.0f;
	}
}

static const float slabX[3] = { -256.0f, 0.0f, 256.0f };

/* the slabs, a box sliding and a ball dropped on each: boxes[i], balls[i] */
static physWorld_t *MaterialsWorld( physBody_t *floor, int *skipped, physBody_t *boxes, physBody_t *balls )
{
	static const physMaterial_t materials[] = { { 0.0f, 0.0f }, { 0.5f, 0.9f } };
	static const int hullMaterials[] = { 0, -1, 1 };
	static const int counts[] = { 8, 8, 8 };
	float points[3 * 8 * 3];
	physWorldDesc_t wd;
	physBodyDesc_t d;
	physWorld_t *w;
	int i;

	for ( i = 0; i < 3; i++ )
		SlabHull( points + i * 24, slabX[i] - 128.0f, slabX[i] + 128.0f );

	memset( &wd, 0, sizeof( wd ) );
	w = Phys_CreateWorld( &wd );
	memset( &d, 0, sizeof( d ) );
	d.motion = PHYS_MOTION_STATIC;
	d.friction = 1.0f;
	*floor = Phys_AddCompoundMaterials( w, &d, -1, points, counts, 3, materials, 2, hullMaterials, skipped );

	for ( i = 0; i < 3; i++ ) {
		memset( &d, 0, sizeof( d ) );
		d.shape = PHYS_SHAPE_BOX;
		d.motion = PHYS_MOTION_DYNAMIC;
		d.halfExtents[0] = d.halfExtents[1] = d.halfExtents[2] = 8.0f;
		d.origin[0] = slabX[i];
		d.origin[1] = -400.0f;
		d.origin[2] = 8.0f;
		d.linearVelocity[1] = 300.0f;
		d.friction = 1.0f;
		boxes[i] = Phys_AddBody( w, &d );

		memset( &d, 0, sizeof( d ) );
		d.shape = PHYS_SHAPE_SPHERE;
		d.motion = PHYS_MOTION_DYNAMIC;
		d.radius = 8.0f;
		d.origin[0] = slabX[i];
		d.origin[1] = 300.0f;
		d.origin[2] = 72.0f;
		balls[i] = Phys_AddBody( w, &d );
	}
	return w;
}

/* per-frame hashes of the materials world, which run_physics_tests.py compares across builds */
static int MaterialHashes( int frames )
{
	physBody_t floor, boxes[3], balls[3];
	int skipped, f;
	physWorld_t *w = MaterialsWorld( &floor, &skipped, boxes, balls );

	for ( f = 1; f <= frames; f++ ) {
		Phys_Step( w, FRAME_TIME, 1 );
		printf( "%d %016llx\n", f, Phys_HashState( w ) );
	}
	Phys_DestroyWorld( w );
	return 0;
}

static void CheckMaterials( void )
{
	physBodyState_t st;
	physWorld_t *w;
	physBody_t floor, boxes[3], balls[3];
	float slid[3], bounce[3];
	unsigned long long first[40];
	int i, f, size, skipped = -1, same;
	void *buf;

	w = MaterialsWorld( &floor, &skipped, boxes, balls );
	Check( floor != PHYS_INVALID_BODY && skipped == 0, "a compound with a material per hull" );
	for ( i = 0; i < 3; i++ )
		bounce[i] = 0.0f;

	for ( f = 0; f < 90; f++ ) {
		Phys_Step( w, FRAME_TIME, 1 );
		for ( i = 0; i < 3; i++ ) {
			/* the highest the ball gets after its first bounce (it lands near frame 24) */
			if ( f > 30 && Phys_GetBodyState( w, balls[i], &st ) && st.origin[2] > bounce[i] )
				bounce[i] = st.origin[2];
		}
	}
	for ( i = 0; i < 3; i++ ) {
		slid[i] = Phys_GetBodyState( w, boxes[i], &st ) ? st.origin[1] + 400.0f : -1.0f;
	}
	printf( "  slid %.0f %.0f %.0f, bounced to %.0f %.0f %.0f\n", slid[0], slid[1], slid[2], bounce[0], bounce[1], bounce[2] );
	Check( slid[0] > 300.0f && slid[1] < 100.0f && slid[2] > slid[1] && slid[2] < slid[0],
		"  ...a box slides furthest on the frictionless hull, least on the body's own friction" );
	Check( bounce[2] > 40.0f && bounce[0] < 16.0f && bounce[1] < 16.0f,
		"  ...and a ball bounces only off the bouncy hull" );
	Phys_DestroyWorld( w );

	/* rollback across material contacts: save at frame 20, run 40, restore, run 40 again */
	w = MaterialsWorld( &floor, &skipped, boxes, balls );
	for ( f = 0; f < 20; f++ )
		Phys_Step( w, FRAME_TIME, 1 );
	size = -Phys_SaveState( w, NULL, 0 );
	buf = malloc( (size_t)size );
	Phys_SaveState( w, buf, size );
	for ( f = 0; f < 40; f++ ) {
		Phys_Step( w, FRAME_TIME, 1 );
		first[f] = Phys_HashState( w );
	}
	same = Phys_RestoreState( w, buf, size );
	for ( f = 0; f < 40 && same; f++ ) {
		Phys_Step( w, FRAME_TIME, 1 );
		same = Phys_HashState( w ) == first[f];
	}
	Check( same, "  ...and a rollback across those contacts re-simulates the same (40 frames)" );
	free( buf );
	Phys_DestroyWorld( w );
}

/*
A rollback that crosses a frame where a body was added: the peer removes the
body, restores, and re-simulates, which adds it again. It must end up in
exactly the same state as a peer that never rolled back.
*/
static void CheckRollbackAcrossAdd( void )
{
	scene_t a, b;
	int i, size, ok = 1;
	void *buf;

	SceneInit( &a );
	SceneInit( &b );
	for ( i = 0; i < 330; i++ ) {
		SceneFrame( &a );
		SceneFrame( &b );
	}

	size = -Phys_SaveState( b.world, NULL, 0 );
	buf = malloc( (size_t)size );
	Phys_SaveState( b.world, buf, size );

	/* both cross frame 335, which throws a body in */
	for ( i = 0; i < 10; i++ ) {
		SceneFrame( &a );
		SceneFrame( &b );
	}

	/* b rolls back to 330: undo the add, restore, re-simulate */
	Phys_RemoveBody( b.world, b.thrown );
	ok &= Phys_RestoreState( b.world, buf, size );
	b.frame = 330;
	for ( i = 0; i < 10; i++ )
		SceneFrame( &b );

	for ( i = 0; i < 300 && ok; i++ ) {
		SceneFrame( &a );
		SceneFrame( &b );
		if ( Phys_HashState( a.world ) != Phys_HashState( b.world ) ) {
			printf( "  differ at frame %d\n", a.frame );
			ok = 0;
		}
	}
	Check( ok, "rolling back across a body being added matches a peer that did not (300 frames)" );

	free( buf );
	SceneFree( &a );
	SceneFree( &b );
}

/*
A surface-material table (PB_SET_MAP_MATERIALS) is a layout key: its hash
follows the table in canonical form, and a world given it hashes apart from
one without, while a world never given a key hashes as before (#260).
*/
static void CheckLayoutKey( void )
{
	physSurfaceRule_t a[3] = {
		{ "textures/base_floor/*", 0, 0.0f, 0.0f },
		{ "textures/gothic_block/*", 0x4000, 1.0f, 0.0f },
		{ "*", 0, 0.5f, 0.9f }
	};
	physSurfaceRule_t b[3];
	unsigned long long h, plain, keyed;
	scene_t s, t;
	void *buf;
	int size, i;

	h = Phys_HashSurfaceRules( a, 3 );
	memcpy( b, a, sizeof( a ) );
	Check( h != 0 && Phys_HashSurfaceRules( b, 3 ) == h, "the same material table gives the same hash" );
	Check( Phys_HashSurfaceRules( a, 0 ) == 0 && Phys_HashSurfaceRules( NULL, 3 ) == 0, "  ...and an empty table 0" );
	b[0].pattern = "TEXTURES/Base_Floor/*";
	Check( Phys_HashSurfaceRules( b, 3 ) == h, "  ...and a pattern in other case the same" );
	memcpy( b, a, sizeof( a ) );
	b[1].friction = nextafterf( b[1].friction, 2.0f );
	Check( Phys_HashSurfaceRules( b, 3 ) != h, "a friction one bit apart gives another hash" );
	memcpy( b, a, sizeof( a ) );
	b[2].restitution = nextafterf( b[2].restitution, 0.0f );
	Check( Phys_HashSurfaceRules( b, 3 ) != h, "  ...and a restitution one bit apart" );
	memcpy( b, a, sizeof( a ) );
	b[0].friction = -0.0f;
	Check( Phys_HashSurfaceRules( b, 3 ) != h, "  ...and -0 for 0" );
	b[0] = a[1]; b[1] = a[0]; b[2] = a[2];
	Check( Phys_HashSurfaceRules( b, 3 ) != h, "  ...and two entries swapped" );
	memcpy( b, a, sizeof( a ) );
	b[0].pattern = "textures/base_wall/*";
	Check( Phys_HashSurfaceRules( b, 3 ) != h, "  ...and a changed pattern" );
	memcpy( b, a, sizeof( a ) );
	b[1].surfaceFlags = 0;
	Check( Phys_HashSurfaceRules( b, 3 ) != h, "  ...and changed surface flags" );
	Check( Phys_HashSurfaceRules( a, 2 ) != h, "  ...and an entry left off" );
	memcpy( b, a, sizeof( a ) );
	b[0].pattern = "textures/base_floor/";
	b[1].pattern = "*textures/gothic_block/*";
	Check( Phys_HashSurfaceRules( b, 3 ) != h, "  ...and a character moved from one pattern to the next" );

	/* a key in a world */
	SceneInit( &s );
	SceneInit( &t );
	for ( i = 0; i < 120; i++ ) {
		SceneFrame( &s );
		SceneFrame( &t );
	}
	plain = Phys_HashState( s.world );
	Phys_AddLayoutKey( s.world, 0 );
	Check( Phys_HashState( s.world ) == plain && Phys_HashState( t.world ) == plain,
		"with no layout key a world hashes as before" );

	size = -Phys_SaveState( s.world, NULL, 0 );
	buf = malloc( (size_t)size );
	Phys_SaveState( s.world, buf, size );

	Phys_AddLayoutKey( s.world, h );
	keyed = Phys_HashState( s.world );
	Check( keyed != plain, "a layout key changes the state hash" );
	Check( !Phys_RestoreState( s.world, buf, size ) && Phys_HashState( s.world ) == keyed,
		"  ...and a state saved before it is refused" );

	b[0] = a[1]; b[1] = a[0]; b[2] = a[2];
	Phys_AddLayoutKey( t.world, Phys_HashSurfaceRules( b, 3 ) );
	Check( Phys_HashState( t.world ) != keyed, "peers with different tables hash apart" );
	SceneFree( &t );

	SceneInit( &t );
	for ( i = 0; i < 120; i++ )
		SceneFrame( &t );
	Phys_AddLayoutKey( t.world, Phys_HashSurfaceRules( a, 3 ) );
	Check( Phys_HashState( t.world ) == keyed, "peers with the same table hash the same" );
	free( buf );
	size = -Phys_SaveState( t.world, NULL, 0 );
	buf = malloc( (size_t)size );
	Phys_SaveState( t.world, buf, size );
	for ( i = 0; i < 30; i++ ) {
		SceneFrame( &s );
		SceneFrame( &t );
	}
	Check( Phys_RestoreState( s.world, buf, size ) && Phys_HashState( s.world ) == keyed,
		"  ...and take each other's saved states" );
	Phys_AddLayoutKey( t.world, h );
	Check( Phys_HashState( t.world ) != Phys_HashState( s.world ), "every table set counts, the same one again too" );

	free( buf );
	SceneFree( &s );
	SceneFree( &t );
}

int main( int argc, char **argv )
{
	Phys_Init( Print );

	if ( argc >= 3 && !strcmp( argv[1], "materials" ) ) {
		MaterialHashes( atoi( argv[2] ) );
		Phys_Shutdown();
		return 0;
	}

	if ( argc >= 3 && !strcmp( argv[1], "hashes" ) ) {
		Hashes( atoi( argv[2] ) );
		Phys_Shutdown();
		return 0;
	}

	if ( argc >= 2 && !strcmp( argv[1], "check" ) ) {
		printf( "%s\n", Phys_Version() );
		CheckBasics();
		CheckRepeatable();
		CheckRollback();
		CheckRollbackAcrossAdd();
		CheckCompound();
		CheckMaterials();
		CheckLayoutKey();
		Phys_Shutdown();
		printf( "%s\n", failures ? "FAILED" : "all passed" );
		return failures ? 1 : 0;
	}

	fprintf( stderr, "usage: %s check | hashes <frames> | materials <frames>\n", argv[0] );
	return 2;
}
