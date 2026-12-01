/*
Test driver for code/skeleton/skel.c (#47), run by run_skeleton_tests.py.

  skel_test load FILE          "ok joints J frames F anims A bytes B" (B: the
                               model's memory) or "error: reason"
  skel_test info FILE          joint names and parents, then animations
  skel_test pose FILE          reads layer lists from stdin, one per line:
                                 n  anim frame weight root  (n times)
                               prints the model-space matrices of every joint
                               (%.9g), or "refused" when Skel_Pose refuses
  skel_test hash FILE          a fixed sweep of poses, hashed bit for bit
  skel_test fuzz FILE N SEED   truncations and N random corruptions of FILE;
                               whatever loads is posed with random layers
*/

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "skel_public.h"

static unsigned char *ReadFile( const char *path, int *length ) {
	FILE *f = fopen( path, "rb" );
	unsigned char *data;
	long n;

	if ( !f ) {
		fprintf( stderr, "can't open %s\n", path );
		exit( 2 );
	}
	fseek( f, 0, SEEK_END );
	n = ftell( f );
	fseek( f, 0, SEEK_SET );
	data = malloc( n ? (size_t)n : 1 );
	if ( fread( data, 1, (size_t)n, f ) != (size_t)n ) {
		fprintf( stderr, "can't read %s\n", path );
		exit( 2 );
	}
	fclose( f );
	*length = (int)n;
	return data;
}

static size_t allocated;

static void *CountingAlloc( size_t bytes ) {
	allocated += bytes;
	return malloc( bytes );
}

static skelModel_t *Load( const char *path ) {
	char err[128];
	int length;
	unsigned char *data = ReadFile( path, &length );
	skelModel_t *m = Skel_LoadIQM( data, length, CountingAlloc, err, sizeof( err ) );

	free( data );
	if ( !m ) {
		printf( "error: %s\n", err );
		exit( 1 );
	}
	return m;
}

static int Load_f( const char *path ) {
	skelModel_t *m = Load( path );
	printf( "ok joints %i frames %i anims %i bytes %lu\n", m->numJoints, m->numFrames, m->numAnims, (unsigned long)allocated );
	free( m );
	return 0;
}

static int Info_f( const char *path ) {
	skelModel_t *m = Load( path );
	int i;

	for ( i = 0; i < m->numJoints; i++ ) {
		printf( "joint %i %s %i\n", i, m->jointNames[i], m->parents[i] );
	}
	for ( i = 0; i < m->numAnims; i++ ) {
		printf( "anim %i %s %i %i %g %i\n", i, m->anims[i].name, m->anims[i].firstFrame,
			m->anims[i].numFrames, m->anims[i].framerate, m->anims[i].loop );
	}
	printf( "lookup tag_weapon %i nothing %i\n", Skel_JointIndex( m, "tag_weapon" ), Skel_JointIndex( m, "nothing" ) );
	free( m );
	return 0;
}

static int Pose_f( const char *path ) {
	skelModel_t *m = Load( path );
	skelTransform_t pose[ SKEL_MAX_JOINTS ];
	float mats[ SKEL_MAX_JOINTS ][12];
	skelLayer_t layers[16];
	int n, i, j;

	while ( scanf( "%d", &n ) == 1 ) {
		if ( n < 0 || n > 16 ) {
			fprintf( stderr, "bad layer count\n" );
			return 2;
		}
		for ( i = 0; i < n; i++ ) {
			char frame[64], weight[64];
			if ( scanf( "%d %63s %63s %d", &layers[i].anim, frame, weight, &layers[i].rootJoint ) != 4 ) {
				fprintf( stderr, "bad layer\n" );
				return 2;
			}
			layers[i].frame = strtof( frame, NULL );		/* accepts nan and inf */
			layers[i].weight = strtof( weight, NULL );
		}
		if ( !Skel_Pose( m, layers, n, pose ) ) {
			printf( "refused\n" );
			continue;
		}
		Skel_ModelSpace( m, pose, mats );
		for ( i = 0; i < m->numJoints; i++ ) {
			for ( j = 0; j < 12; j++ ) {
				printf( "%s%.9g", i || j ? " " : "", mats[i][j] );
			}
		}
		printf( "\n" );
	}
	free( m );
	return 0;
}

static unsigned int Hash( unsigned int h, const void *data, size_t n ) {
	const unsigned char *p = data;
	while ( n-- ) {
		h = ( h ^ *p++ ) * 16777619u;	/* FNV-1a */
	}
	return h;
}

static int Hash_f( const char *path ) {
	skelModel_t *m = Load( path );
	skelTransform_t pose[ SKEL_MAX_JOINTS ];
	float mats[ SKEL_MAX_JOINTS ][12];
	unsigned int h = 2166136261u;
	int a, k, poses = 0;

	for ( a = -1; a < m->numAnims; a++ ) {
		for ( k = -40; k <= 400; k++ ) {
			skelLayer_t layers[3];
			layers[0].anim = a;
			layers[0].frame = k * 0.0731f;
			layers[0].weight = 1.0f;
			layers[0].rootJoint = -1;
			layers[1].anim = ( a + 2 ) % ( m->numAnims + 1 ) - 1;
			layers[1].frame = k * 0.113f;
			layers[1].weight = ( k % 11 ) / 10.0f;
			layers[1].rootJoint = ( k + 40 ) % m->numJoints;
			layers[2].anim = m->numAnims - 1;
			layers[2].frame = 0.5f;
			layers[2].weight = 0.25f;
			layers[2].rootJoint = -1;
			if ( !Skel_Pose( m, layers, 1 + ( k & 1 ) + ( k % 3 == 0 ), pose ) ) {
				printf( "refused\n" );
				return 1;
			}
			Skel_ModelSpace( m, pose, mats );
			h = Hash( h, mats, (size_t)m->numJoints * sizeof( mats[0] ) );
			poses++;
		}
	}
	printf( "hash %08x poses %i\n", h, poses );
	free( m );
	return 0;
}

static unsigned int rngState;

static unsigned int Rand( void ) {
	rngState = rngState * 1103515245u + 12345u;
	return rngState >> 8;
}

static void PoseRandomly( const skelModel_t *m ) {
	skelTransform_t pose[ SKEL_MAX_JOINTS ];
	float mats[ SKEL_MAX_JOINTS ][12];
	skelLayer_t layers[4];
	int i, n = (int)( Rand() % 5 );

	/* now and then a value at the edges of float */
	static const float special[] = { 2.70587814e16f, -2.70587814e16f, 2147483648.0f, -2147483904.0f, 3.4e38f,
		-3.4e38f, 1e-40f, -1e-9f, 0.0f, -0.0f };
	float nan = 0.0f, inf = 1e38f;

	nan = nan / nan;
	inf = inf * 1e10f;
	for ( i = 0; i < n; i++ ) {
		unsigned int pick = Rand() % 16;
		layers[i].anim = (int)( Rand() % ( m->numAnims + 2 ) ) - 1;
		layers[i].frame = (float)( (int)( Rand() % 2000 ) - 1000 ) * 0.37f;
		layers[i].weight = (float)( Rand() % 100 ) / 80.0f;
		if ( pick < 10 ) {
			layers[i].frame = special[ pick ];
		} else if ( pick == 10 ) {
			layers[i].frame = nan;
			layers[i].weight = nan;
		} else if ( pick == 11 ) {
			layers[i].frame = -inf;
			layers[i].weight = inf;
		}
		layers[i].rootJoint = (int)( Rand() % ( m->numJoints + 2 ) ) - 1;
	}
	if ( Skel_Pose( m, layers, n, pose ) ) {
		Skel_ModelSpace( m, pose, mats );
	}
}

static int Fuzz_f( const char *path, int count, unsigned int seed ) {
	int length, i, loaded = 0, tried = 0;
	unsigned char *data = ReadFile( path, &length );
	unsigned char *copy = malloc( (size_t)length );
	char err[128];

	rngState = seed;
	/* every truncation, in a buffer of exactly that size so overreads are caught */
	for ( i = 0; i < length; i++ ) {
		unsigned char *cut = malloc( i ? (size_t)i : 1 );
		skelModel_t *m;
		memcpy( cut, data, (size_t)i );
		m = Skel_LoadIQM( cut, i, malloc, err, sizeof( err ) );
		tried++;
		if ( m ) {
			loaded++;
			PoseRandomly( m );
			free( m );
		}
		free( cut );
	}
	/* random corruption: a few bytes, or a header field set to an extreme */
	for ( i = 0; i < count; i++ ) {
		skelModel_t *m;
		int k, changes = 1 + (int)( Rand() % 4 );
		memcpy( copy, data, (size_t)length );
		for ( k = 0; k < changes; k++ ) {
			if ( Rand() & 1 ) {
				int field = 16 + 4 * (int)( Rand() % 27 );
				unsigned int v;
				switch ( Rand() % 4 ) {
				case 0: v = 0xffffffffu; break;
				case 1: v = 0x7fffffffu; break;
				case 2: v = Rand() % (unsigned)( length + 64 ); break;
				default: v = Rand(); break;
				}
				memcpy( copy + field, &v, 4 );
			} else {
				copy[ Rand() % (unsigned)length ] = (unsigned char)Rand();
			}
		}
		m = Skel_LoadIQM( copy, length, malloc, err, sizeof( err ) );
		tried++;
		if ( m ) {
			loaded++;
			for ( k = 0; k < 8; k++ ) {
				PoseRandomly( m );
			}
			free( m );
		}
	}
	printf( "fuzz tried %i loaded %i\n", tried, loaded );
	free( copy );
	free( data );
	return 0;
}

int main( int argc, char **argv ) {
	if ( argc >= 3 && !strcmp( argv[1], "load" ) ) {
		return Load_f( argv[2] );
	}
	if ( argc >= 3 && !strcmp( argv[1], "info" ) ) {
		return Info_f( argv[2] );
	}
	if ( argc >= 3 && !strcmp( argv[1], "pose" ) ) {
		return Pose_f( argv[2] );
	}
	if ( argc >= 3 && !strcmp( argv[1], "hash" ) ) {
		return Hash_f( argv[2] );
	}
	if ( argc >= 5 && !strcmp( argv[1], "fuzz" ) ) {
		return Fuzz_f( argv[2], atoi( argv[3] ), (unsigned int)strtoul( argv[4], NULL, 10 ) );
	}
	fprintf( stderr, "usage: skel_test load|info|pose|hash FILE, or fuzz FILE N SEED\n" );
	return 2;
}
