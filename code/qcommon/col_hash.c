/*
===========================================================================
col_hash [seed] [count]: hashes the loaded map's collision answers (#168)

Runs a seeded set of queries through the collision provider (col_public.h)
and prints one 64-bit hash per kind of query, and one over them all:

  point     point traces against the world
  box       box traces against the world
  capsule   capsule traces against the world
  position  box and capsule position tests (start == end), as spawn checks
            and pmove's stuck test make
  model     box traces against an inline model moved onto the trace's path
  rotated   the same with angles, so through sin and cos
  contents  point contents, world and moved inline models
  tempbox   box and capsule traces against a temporary box model on the
            trace's path, as the server clips entities
  geometry  every inline model's solids, as physics imports them

A quarter of the world traces run along one axis only (pmove's ground trace
is straight down, and axial planes take their own paths in the code).

Client and server must get bit-identical answers, so the same map gives the
same hashes in a dedicated server, in a client, in every build and, the goal,
on every platform. The kinds are kept apart so that a difference shows where
it comes from (rotated traces go through the C library's sin and cos; a
rotated trace that misses carries none of that, so "hits" per kind matter).

Each answer is also asked of CM_* directly and compared bit for bit, and
"mismatch" counts the differences. While BSP is the only provider its
table entries are the CM_* functions, so this only shows that no state
carries from one call to the next; it becomes a real comparison when a
provider that mirrors BSP differently exists. Hashed fields include some a
provider may leave unspecified (the plane of a trace that hit nothing):
fine for comparing one provider with itself on two machines, but a second
provider has to fill them as BSP does or be compared on fewer fields.

"hits" (per kind, in the order above) and "startsolid" count the traces
that stopped on something and that began inside a solid, to show the
queries reach geometry.

The queries come from their own generator (splitmix64), never rand(), and
floats are hashed by their bits in the machine's byte order: the hashes
are comparable between little-endian machines only.
tests/collision/run_collision_hash.py runs it.
===========================================================================
*/

#include "q_shared.h"
#include "qcommon.h"
#include "cm_public.h"
#include "col_public.h"

#define COLH_FNV_OFFSET	0xcbf29ce484222325ULL
#define COLH_FNV_PRIME	0x100000001b3ULL
#define COLH_MAX_VERTS	1024

enum { CH_POINT, CH_BOX, CH_CAPSULE, CH_POSITION, CH_MODEL, CH_ROTATED, CH_CONTENTS, CH_TEMPBOX, CH_KINDS };
static const char *colh_kindNames[CH_KINDS] = {
	"point", "box", "capsule", "position", "model", "rotated", "contents", "tempbox"
};

static uint64_t colh_state;

static uint64_t ColH_Next( void ) {
	uint64_t z = ( colh_state += 0x9e3779b97f4a7c15ULL );
	z = ( z ^ ( z >> 30 ) ) * 0xbf58476d1ce4e5b9ULL;
	z = ( z ^ ( z >> 27 ) ) * 0x94d049bb133111ebULL;
	return z ^ ( z >> 31 );
}

// 0 <= result < 1, from 24 random bits: exact in a float
static float ColH_Unit( void ) {
	return (float)( ColH_Next() >> 40 ) * ( 1.0f / 16777216.0f );
}

static float ColH_Range( float lo, float hi ) {
	return lo + ( hi - lo ) * ColH_Unit();
}

static int ColH_Int( int n ) {
	return (int)( ( ColH_Next() >> 33 ) % (uint64_t)n );
}

static uint64_t ColH_Bytes( uint64_t h, const void *data, size_t len ) {
	const byte *p = (const byte *)data;
	size_t i;
	for ( i = 0; i < len; i++ ) {
		h ^= p[i];
		h *= COLH_FNV_PRIME;
	}
	return h;
}

static uint64_t ColH_Int32( uint64_t h, int v ) {
	return ColH_Bytes( h, &v, sizeof( v ) );
}

static uint64_t ColH_Float( uint64_t h, float f ) {
	uint32_t bits;
	memcpy( &bits, &f, sizeof( bits ) );
	return ColH_Bytes( h, &bits, sizeof( bits ) );
}

// the fields of a trace, not its padding
static uint64_t ColH_Trace( uint64_t h, const trace_t *t ) {
	int i;
	h = ColH_Int32( h, t->allsolid );
	h = ColH_Int32( h, t->startsolid );
	h = ColH_Float( h, t->fraction );
	for ( i = 0; i < 3; i++ ) {
		h = ColH_Float( h, t->endpos[i] );
	}
	for ( i = 0; i < 3; i++ ) {
		h = ColH_Float( h, t->plane.normal[i] );
	}
	h = ColH_Float( h, t->plane.dist );
	h = ColH_Int32( h, t->plane.type );
	h = ColH_Int32( h, t->plane.signbits );
	h = ColH_Int32( h, t->surfaceFlags );
	h = ColH_Int32( h, t->contents );
	h = ColH_Int32( h, t->entityNum );
	return h;
}

static void ColH_Point( vec3_t out, const vec3_t mins, const vec3_t maxs ) {
	int i;
	for ( i = 0; i < 3; i++ ) {
		out[i] = ColH_Range( mins[i], maxs[i] );
	}
}

static void ColH_Box( vec3_t mins, vec3_t maxs ) {
	int i;
	for ( i = 0; i < 3; i++ ) {
		mins[i] = -ColH_Range( 1.0f, 32.0f );
		maxs[i] = ColH_Range( 1.0f, 32.0f );
	}
}

// a point on the segment start-end, moved by up to jitter on each axis
static void ColH_OnPath( vec3_t out, const vec3_t start, const vec3_t end, float jitter ) {
	const float t = ColH_Unit();
	int i;
	for ( i = 0; i < 3; i++ ) {
		out[i] = start[i] + ( end[i] - start[i] ) * t + ColH_Range( -jitter, jitter );
	}
}

// an origin that puts model's centre, turned by angles, at a point on the
// trace's path. The collision code takes a world point p to the model's
// space as M (p - origin), M's rows being forward, -right and up, so the
// origin is the point minus M's transpose times the centre.
static void ColH_ModelOnPath( const colProvider_t *col, clipHandle_t model, vec3_t origin,
		const vec3_t angles, const vec3_t start, const vec3_t end ) {
	vec3_t mins, maxs, at, centre, forward, right, up;
	int i;
	col->ModelBounds( model, mins, maxs );
	ColH_OnPath( at, start, end, 64.0f );
	for ( i = 0; i < 3; i++ ) {
		centre[i] = ( mins[i] + maxs[i] ) * 0.5f;
	}
	if ( angles[0] || angles[1] || angles[2] ) {
		AngleVectors( angles, forward, right, up );
	} else {
		VectorSet( forward, 1, 0, 0 );
		VectorSet( right, 0, -1, 0 );
		VectorSet( up, 0, 0, 1 );
	}
	for ( i = 0; i < 3; i++ ) {
		origin[i] = at[i] - ( centre[0] * forward[i] - centre[1] * right[i] + centre[2] * up[i] );
	}
}

static const int colh_masks[] = {
	CONTENTS_SOLID,
	CONTENTS_SOLID | CONTENTS_PLAYERCLIP | CONTENTS_BODY,	// MASK_PLAYERSOLID
	CONTENTS_SOLID | CONTENTS_BODY | CONTENTS_CORPSE,		// MASK_SHOT
	CONTENTS_SOLID | CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER,
	-1
};


/*
==================
Col_Hash_f
==================
*/
static void Col_Hash_f( void ) {
	const colProvider_t *col = Col_Provider();
	static vec3_t verts[COLH_MAX_VERTS];
	uint64_t kinds[CH_KINDS], geometry, all;
	vec3_t worldMins, worldMaxs, lo, hi;
	unsigned int seed;
	int count, numModels, mismatch, startsolid, i, k;
	int hits[CH_KINDS];

	numModels = col->NumInlineModels();
	if ( numModels <= 0 ) {
		Com_Printf( "col_hash: no map loaded\n" );
		return;
	}
	seed = Cmd_Argc() > 1 ? (unsigned int)strtoul( Cmd_Argv( 1 ), NULL, 10 ) : 1;
	count = Cmd_Argc() > 2 ? atoi( Cmd_Argv( 2 ) ) : 20000;
	if ( count < 1 ) {
		count = 1;
	}
	colh_state = (uint64_t)seed;

	col->ModelBounds( col->InlineModel( 0 ), worldMins, worldMaxs );
	// a little outside the world too
	for ( i = 0; i < 3; i++ ) {
		lo[i] = worldMins[i] - 64.0f;
		hi[i] = worldMaxs[i] + 64.0f;
	}

	for ( k = 0; k < CH_KINDS; k++ ) {
		kinds[k] = COLH_FNV_OFFSET;
		hits[k] = 0;
	}
	mismatch = startsolid = 0;

	for ( i = 0; i < count; i++ ) {
		const int kind = i % CH_KINDS;
		const int mask = colh_masks[ ColH_Int( (int)ARRAY_LEN( colh_masks ) ) ];
		trace_t tp, tc;
		vec3_t start, end, mins, maxs, origin, angles;
		clipHandle_t model;
		int j;

		ColH_Point( start, lo, hi );
		for ( j = 0; j < 3; j++ ) {
			end[j] = start[j] + ColH_Range( -1024.0f, 1024.0f );
		}
		ColH_Box( mins, maxs );
		VectorClear( angles );
		VectorClear( origin );

		// a quarter of the world traces along one axis
		if ( kind <= CH_CAPSULE && ColH_Int( 4 ) == 0 ) {
			const int axis = ColH_Int( 3 );
			for ( j = 0; j < 3; j++ ) {
				if ( j != axis ) {
					end[j] = start[j];
				}
			}
		}

		switch ( kind ) {
		case CH_POINT:
			col->BoxTrace( &tp, start, end, vec3_origin, vec3_origin, 0, mask, qfalse );
			CM_BoxTrace( &tc, start, end, vec3_origin, vec3_origin, 0, mask, qfalse );
			break;
		case CH_BOX:
		case CH_CAPSULE:
			col->BoxTrace( &tp, start, end, mins, maxs, 0, mask, kind == CH_CAPSULE );
			CM_BoxTrace( &tc, start, end, mins, maxs, 0, mask, kind == CH_CAPSULE );
			break;
		case CH_POSITION: {
			// half near the end of a trace's path, where surfaces are
			const qboolean capsule = ColH_Int( 2 ) ? qtrue : qfalse;
			if ( ColH_Int( 2 ) ) {
				ColH_OnPath( start, start, end, 0.0f );
			}
			col->BoxTrace( &tp, start, start, mins, maxs, 0, mask, capsule );
			CM_BoxTrace( &tc, start, start, mins, maxs, 0, mask, capsule );
			break;
		}
		case CH_MODEL:
		case CH_ROTATED:
			// an inline model (the world if there are none) moved onto the trace's path
			model = numModels > 1 ? 1 + ColH_Int( numModels - 1 ) : 0;
			if ( kind == CH_ROTATED ) {
				for ( j = 0; j < 3; j++ ) {
					angles[j] = ColH_Range( -180.0f, 180.0f );
				}
			}
			if ( model ) {
				ColH_ModelOnPath( col, col->InlineModel( model ), origin, angles, start, end );
			}
			col->TransformedBoxTrace( &tp, start, end, mins, maxs, col->InlineModel( model ), mask,
				origin, angles, qfalse );
			CM_TransformedBoxTrace( &tc, start, end, mins, maxs, CM_InlineModel( model ), mask,
				origin, angles, qfalse );
			break;
		case CH_CONTENTS: {
			int pc, cc, pt, ct;
			pc = col->PointContents( start, 0 );
			cc = CM_PointContents( start, 0 );
			model = numModels > 1 ? 1 + ColH_Int( numModels - 1 ) : 0;
			for ( j = 0; j < 3; j++ ) {
				angles[j] = ColH_Range( -180.0f, 180.0f );
			}
			if ( model ) {
				ColH_ModelOnPath( col, col->InlineModel( model ), origin, angles, start, start );
			}
			pt = col->TransformedPointContents( start, col->InlineModel( model ), origin, angles );
			ct = CM_TransformedPointContents( start, CM_InlineModel( model ), origin, angles );
			kinds[kind] = ColH_Int32( ColH_Int32( kinds[kind], pc ), pt );
			hits[kind] += ( pc != 0 ) + ( pt != 0 );
			if ( pc != cc || pt != ct ) {
				mismatch++;
			}
			continue;
		}
		default: { // CH_TEMPBOX
			const qboolean capsule = ColH_Int( 2 ) ? qtrue : qfalse;
			vec3_t bmins, bmaxs;
			ColH_Box( bmins, bmaxs );
			ColH_OnPath( origin, start, end, 32.0f );
			// a temporary model lasts until the next one, so trace each in
			// turn. Only boxes: tracing against a temporary capsule model
			// (CAPSULE_MODEL_HANDLE) drops with "bad handle" in
			// CM_ClipHandleToModel, as in id's code (#174). The moving shape
			// may be a box or a capsule.
			col->TransformedBoxTrace( &tp, start, end, mins, maxs, col->TempBoxModel( bmins, bmaxs, qfalse ),
				mask, origin, vec3_origin, capsule );
			CM_TransformedBoxTrace( &tc, start, end, mins, maxs, CM_TempBoxModel( bmins, bmaxs, qfalse ),
				mask, origin, vec3_origin, capsule );
			break;
		}
		}

		kinds[kind] = ColH_Trace( kinds[kind], &tp );
		if ( kind == CH_POSITION ) {
			hits[kind] += tp.startsolid ? 1 : 0;
		} else {
			hits[kind] += tp.fraction < 1.0f && !tp.startsolid;
		}
		startsolid += tp.startsolid ? 1 : 0;
		if ( ColH_Trace( COLH_FNV_OFFSET, &tp ) != ColH_Trace( COLH_FNV_OFFSET, &tc ) ) {
			mismatch++;
		}
	}

	// the solids physics imports, in the order it reads them
	geometry = COLH_FNV_OFFSET;
	for ( i = 0; i < numModels; i++ ) {
		const clipHandle_t model = col->InlineModel( i );
		int n = col->ModelSolids( model, -1, NULL, 0 );
		int *solids, s, v;
		geometry = ColH_Int32( geometry, n );
		if ( n <= 0 ) {
			continue;
		}
		solids = Z_Malloc( n * sizeof( *solids ) );
		col->ModelSolids( model, -1, solids, n );
		for ( s = 0; s < n; s++ ) {
			const int numVerts = col->SolidVertices( solids[s], verts, COLH_MAX_VERTS );
			geometry = ColH_Int32( geometry, numVerts );
			for ( v = 0; v < numVerts; v++ ) {
				geometry = ColH_Float( ColH_Float( ColH_Float( geometry, verts[v][0] ), verts[v][1] ), verts[v][2] );
			}
		}
		Z_Free( solids );
	}

	all = COLH_FNV_OFFSET;
	for ( k = 0; k < CH_KINDS; k++ ) {
		all = ColH_Bytes( all, &kinds[k], sizeof( kinds[k] ) );
	}
	all = ColH_Bytes( all, &geometry, sizeof( geometry ) );

	Com_Printf( "col_hash: provider %s seed %u queries %i models %i", col->name, seed, count, numModels );
	for ( k = 0; k < CH_KINDS; k++ ) {
		Com_Printf( " %s %016llx", colh_kindNames[k], (unsigned long long)kinds[k] );
	}
	Com_Printf( " geometry %016llx all %016llx mismatch %i startsolid %i hits ", (unsigned long long)geometry,
		(unsigned long long)all, mismatch, startsolid );
	for ( k = 0; k < CH_KINDS; k++ ) {
		Com_Printf( k ? ",%i" : "%i", hits[k] );
	}
	Com_Printf( "\n" );
}


void Col_Init( void ) {
	Cmd_AddCommand( "col_hash", Col_Hash_f );
}
