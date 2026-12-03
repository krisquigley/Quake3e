// bg_physics.c -- trap_PhysicsBatch_KQ for game and cgame
//
// The extension's system call number comes from trap_GetValue, so it is
// called through a function pointer in a QVM (a negative address is a
// system call: ~num) and through the syscall pointer in a native module.

#include "../qcommon/q_shared.h"
#include "bg_public.h"
#include "bg_physics.h"

qboolean	trap_GetValue( char *value, int valueSize, const char *key );
void		trap_Cvar_VariableStringBuffer( const char *var_name, char *buffer, int bufsize );
#ifndef Q3_VM
int			trap_PhysicsBatch_KQ( int num, const void *cmds, int cmdBytes, void *results, int resultBytes );
#endif

static int	pb_syscall = -1;		// -1 = not asked yet, 0 = not available

qboolean BG_PhysicsAvailable( void ) {
	char buf[32];

	if ( pb_syscall < 0 ) {
		pb_syscall = 0;
		// an engine without the extension system has no //trap_GetValue
		// cvar, and calling 700 there would stop the module
		trap_Cvar_VariableStringBuffer( "//trap_GetValue", buf, sizeof( buf ) );
		if ( atoi( buf ) != 700 ) {
			return qfalse;
		}
		if ( trap_GetValue( buf, sizeof( buf ), "trap_PhysicsBatch_KQ" ) ) {
			pb_syscall = atoi( buf );
		}
	}
	return pb_syscall > 0 ? qtrue : qfalse;
}

int BG_PhysicsBatch( const void *cmds, int cmdBytes, void *results, int resultBytes ) {
	if ( !BG_PhysicsAvailable() ) {
		return 0;
	}
#ifdef Q3_VM
	return ( (int (*)( const void *, int, void *, int ))( ~pb_syscall ) )( cmds, cmdBytes, results, resultBytes );
#else
	return trap_PhysicsBatch_KQ( pb_syscall, cmds, cmdBytes, results, resultBytes );
#endif
}

void BG_PB_Init( pbBuffer_t *buf, void *data, int size ) {
	buf->data = (byte *)data;
	buf->size = size;
	buf->used = 0;
	buf->count = 0;
}

void *BG_PB_Add( pbBuffer_t *buf, int op, int size ) {
	pbHeader_t *hdr;

	size = ( size + 3 ) & ~3;
	if ( buf->used + size > buf->size ) {
		return NULL;
	}
	hdr = (pbHeader_t *)( buf->data + buf->used );
	memset( hdr, 0, size );
	hdr->op = op;
	hdr->size = size;
	buf->used += size;
	buf->count++;
	return hdr;
}

int BG_PB_Run( pbBuffer_t *buf, void *results, int resultBytes ) {
	int n = BG_PhysicsBatch( buf->data, buf->used, results, resultBytes );
	buf->used = 0;
	buf->count = 0;
	return n;
}

const pbHeader_t *BG_PB_Result( const void *results, int resultBytes, int n ) {
	const byte *p = (const byte *)results;
	int pos = 0;

	while ( pos + (int)sizeof( pbHeader_t ) <= resultBytes ) {
		const pbHeader_t *hdr = (const pbHeader_t *)( p + pos );
		if ( hdr->size < (int)sizeof( pbHeader_t ) ) {
			return NULL;
		}
		if ( n-- == 0 ) {
			return hdr;
		}
		pos += hdr->size;
	}
	return NULL;
}


/*
===============================================================================

SELF TEST

===============================================================================
*/

#define ST_SAVE_FRAME	100
#define ST_ADD_FRAME	130
#define ST_FRAMES		160
#define ST_FRAME_TIME	( 1.0f / 60.0f )
#define ST_PLAYER		100		// fixed handles, as a game would use entity numbers
#define ST_SWORD		102
#define ST_THROWN		200

static int	st_cmds[2048];		// ints, so records are 4-byte aligned
static int	st_results[2048];

static void ST_Box( pbBuffer_t *b, int index, int motion, float x, float y, float z, float half ) {
	pbAddBody_t *c = BG_PB_Add( b, PB_ADD_BODY, sizeof( *c ) );
	c->index = index;
	c->shape = PB_SHAPE_BOX;
	c->motion = motion;
	VectorSet( c->origin, x, y, z );
	VectorSet( c->halfExtents, half, half, motion == PB_MOTION_STATIC ? 16 : half );
	if ( motion == PB_MOTION_STATIC ) {
		c->halfExtents[0] = c->halfExtents[1] = 512;
	}
	c->friction = 0.6f;
}

static void ST_Setup( pbBuffer_t *b ) {
	pbResetWorld_t *r;
	pbAddBody_t *c;
	int i, j;

	r = BG_PB_Add( b, PB_RESET_WORLD, sizeof( *r ) );
	r->maxBodies = 256;

	ST_Box( b, -1, PB_MOTION_STATIC, 0, 0, -16, 0 );
	for ( i = 0; i < 3; i++ ) {
		for ( j = 0; j < 3; j++ ) {
			ST_Box( b, -1, PB_MOTION_DYNAMIC, -33.0f + j * 33.0f, 0, 16.0f + i * 33.0f, 16 );
		}
	}

	for ( i = 0; i < 2; i++ ) {
		c = BG_PB_Add( b, PB_ADD_BODY, sizeof( *c ) );
		c->index = ST_PLAYER + i;
		c->shape = PB_SHAPE_CAPSULE;
		c->motion = PB_MOTION_DYNAMIC;
		c->radius = 15;
		c->halfHeight = 13;
		VectorSet( c->origin, i ? 120.0f : -120.0f, 0, 28 );
		c->mass = 80;
		c->group = 0x0004 << i;
	}

	c = BG_PB_Add( b, PB_ADD_BODY, sizeof( *c ) );
	c->index = ST_SWORD;
	c->shape = PB_SHAPE_BOX;
	c->motion = PB_MOTION_KINEMATIC;
	VectorSet( c->halfExtents, 20, 1, 3 );
	VectorSet( c->origin, -80, 0, 40 );
	c->group = 0x0010;
	c->mask = PB_MASK_ALL & ~0x0004;
}

// everything here depends only on the frame number, so a re-simulated
// frame sends exactly the same commands
static void ST_Frame( pbBuffer_t *b, int frame ) {
	pbMoveKinematic_t *k;
	pbAddImpulse_t *imp;
	pbStep_t *s;
	pbHashResult_t *h;
	float angle = frame * 0.05f;
	int i;

	k = BG_PB_Add( b, PB_MOVE_KINEMATIC, sizeof( *k ) );
	k->body = ST_SWORD;
	// a polygon path rather than sin/cos, so it needs no maths syscalls
	VectorSet( k->origin, -80.0f + ( frame % 40 ) * 2.0f, ( frame % 20 ) * 1.5f - 15.0f, 40 );
	k->quat[2] = angle - (int)angle;	// normalised by the engine
	k->quat[3] = 1;
	k->deltaTime = ST_FRAME_TIME;

	if ( frame % 10 == 0 ) {
		for ( i = 0; i < 2; i++ ) {
			imp = BG_PB_Add( b, PB_ADD_IMPULSE, sizeof( *imp ) );
			imp->body = ST_PLAYER + i;
			imp->impulse[0] = i ? -800.0f : 800.0f;
		}
	}

	if ( frame == ST_ADD_FRAME ) {
		pbAddBody_t *c = BG_PB_Add( b, PB_ADD_BODY, sizeof( *c ) + 6 * 3 * sizeof( float ) );
		static const float hull[] = { -8, -8, -8, 8, -8, -8, -8, 8, -8, 8, 8, -8, 0, 0, 12, -4, 6, 4 };
		c->index = ST_THROWN;
		c->shape = PB_SHAPE_CONVEX_HULL;
		c->motion = PB_MOTION_DYNAMIC;
		VectorSet( c->origin, 0, 100, 150 );
		VectorSet( c->linearVelocity, 0, -200, 0 );
		c->numPoints = 6;
		memcpy( c + 1, hull, sizeof( hull ) );
	}

	s = BG_PB_Add( b, PB_STEP, sizeof( *s ) );
	s->deltaTime = ST_FRAME_TIME;
	h = BG_PB_Add( b, PB_HASH_STATE, sizeof( pbHeader_t ) );
	(void)h;
}

static qboolean ST_RunFrame( int frame, int *low, int *high ) {
	pbBuffer_t b;
	const pbHashResult_t *h;
	int n;

	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	ST_Frame( &b, frame );
	n = b.count;
	if ( BG_PB_Run( &b, st_results, sizeof( st_results ) ) != n ) {
		return qfalse;
	}
	h = (const pbHashResult_t *)BG_PB_Result( st_results, sizeof( st_results ), n - 1 );
	if ( !h || h->hdr.op != PB_HASH_STATE ) {
		return qfalse;
	}
	*low = h->low;
	*high = h->high;
	return qtrue;
}

static int ST_Value( int op, int size, int value ) {
	// a one-command batch returning pbResult_t.value
	pbBuffer_t b;
	pbSlot_t *c;
	const pbResult_t *r;

	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	c = BG_PB_Add( &b, op, size );
	if ( size >= (int)sizeof( pbSlot_t ) ) {
		c->slot = value;
	}
	if ( BG_PB_Run( &b, st_results, sizeof( st_results ) ) != 1 ) {
		return -1;
	}
	r = (const pbResult_t *)st_results;
	return r->value;
}


/*
===============================================================================

MAP COLLISION TEST

The world's brushes and curved surfaces as a physics body
(PB_ADD_MAP_GEOMETRY), checked against the engine's own traces: rays from
fixed pseudo-random points. Only rays that hit something in either world
count ("hits"). "missed" counts rays the physics world stops clearly later
than the collision map does. A ray it stops clearly earlier has hit one of:
  behind   the back of a curved surface, or a start inside one: traces
           pass through curves from behind, but physics makes each a slab
           MT_SLAB deep. A trace through the slab along the hit normal, in
           one direction or the other, meets the surface from the front.
  outside  a curved surface in the void outside the map (cluster -1), where
           traces miss it because no leaf there lists it; needs the
           module's outside test, without one these count as extra
  extra    geometry that isn't there: should be none.
The fingerprint hashes every physics ray
result, so all runs must print the same one. The budget check adds the
world's brushes again with PB_ADD_MAP_MODEL.

===============================================================================
*/

#define MT_RAYS			2000
#define MT_BATCH		150		// pbRayResult_t is 40 bytes: 150 fit in st_results
#define MT_TOLERANCE	1.0f
#define MT_SLAB			8.0f	// PB_ADD_MAP_GEOMETRY's default curveThickness

static unsigned int mt_seed;

static float MT_Random( float range ) {
	mt_seed = mt_seed * 1664525u + 1013904223u;
	return ( (float)( mt_seed >> 8 ) / 16777216.0f * 2.0f - 1.0f ) * range;
}

/*
Per-surface materials on the map (PB_SET_MAP_MATERIALS): find a flat stretch
of floor with room above it, then slide a box along it (friction 1, 300 u/s,
half a second) on the map's geometry added with friction 1, under five
tables. Every retail shader is under textures/, so "*", "TEXTURES/*" (case
ignored) and an empty pattern (any shader) make all of it frictionless and
the box slides much further; "nonesuch/*" and a surface-flags rule nothing
has match nothing, and the box slides exactly as far as with no table. Each
table is in the world's state hash (#260): after the slide, no two of the
six worlds hash the same, though some slid exactly alike.
*/
#define MM_CASES		6
#define MM_SLIDE		220.0f
#define MM_FRAMES		30

// the last two have empty patterns: with a flag nothing has, and with none (any shader)
static const char *const mm_patterns[MM_CASES] = { NULL, "*", "TEXTURES/*", "nonesuch/*", "", "" };

static qboolean MM_Ray( const float *start, const float *end, pbRayResult_t *out ) {
	pbBuffer_t b;
	pbCastRay_t *ray;
	const pbRayResult_t *rr;

	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	ray = BG_PB_Add( &b, PB_CAST_RAY, sizeof( *ray ) );
	VectorCopy( start, ray->start );
	VectorCopy( end, ray->end );
	if ( BG_PB_Run( &b, st_results, sizeof( st_results ) ) != 1 ) {
		return qfalse;
	}
	rr = (const pbRayResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 0 );
	*out = *rr;
	return rr->hit ? qtrue : qfalse;
}

// a stretch of floor MM_SLIDE long along +x, flat, with 64 units of room above
static qboolean MM_FindFloor( float *floorPos ) {
	pbRayResult_t r, r2;
	float start[3], end[3];
	int i;

	mt_seed = 777;
	for ( i = 0; i < 4000; i++ ) {
		VectorSet( start, MT_Random( 2048 ), MT_Random( 2048 ), MT_Random( 1024 ) );
		VectorSet( end, start[0], start[1], start[2] - 2048 );
		if ( !MM_Ray( start, end, &r ) || r.normal[2] < 0.999f || r.fraction <= 0.0f ) {
			continue;
		}
		// room above, and along
		VectorSet( start, r.endpos[0], r.endpos[1], r.endpos[2] + 12 );
		VectorSet( end, start[0], start[1], start[2] + 64 );
		if ( MM_Ray( start, end, &r2 ) ) {
			continue;
		}
		VectorSet( end, start[0] + MM_SLIDE + 16, start[1], start[2] );
		if ( MM_Ray( start, end, &r2 ) ) {
			continue;
		}
		// floor at the far end, at the same height
		VectorSet( start, r.endpos[0] + MM_SLIDE, r.endpos[1], r.endpos[2] + 12 );
		VectorSet( end, start[0], start[1], start[2] - 24 );
		if ( !MM_Ray( start, end, &r2 ) || fabs( r2.endpos[2] - r.endpos[2] ) > 0.5f ) {
			continue;
		}
		VectorCopy( r.endpos, floorPos );
		return qtrue;
	}
	return qfalse;
}

static void ST_MaterialTest( void (*print)( const char *msg ) ) {
	pbBuffer_t b;
	pbResetWorld_t *rw;
	pbSetMapMaterials_t *sm;
	pbMapMaterial_t *mat;
	pbAddMapGeometry_t *mg;
	pbAddBody_t *box;
	pbStep_t *st;
	pbGetStates_t *gs;
	const pbStatesResult_t *sr;
	const pbResult_t *res;
	const pbHashResult_t *hr;
	float floorPos[3], slid[MM_CASES];
	int k, j, f, set[MM_CASES], hashLow[MM_CASES], hashHigh[MM_CASES];
	qboolean hashesOk = qtrue;
	qboolean bodiesOk = qtrue;
	qboolean found = qfalse, ok;
	char line[256];

	for ( k = 0; k < MM_CASES; k++ ) {
		BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
		rw = BG_PB_Add( &b, PB_RESET_WORLD, sizeof( *rw ) );
		rw->maxBodies = 16;
		sm = BG_PB_Add( &b, PB_SET_MAP_MATERIALS, sizeof( *sm ) + ( mm_patterns[k] ? sizeof( *mat ) : 0 ) );
		sm->numMaterials = mm_patterns[k] ? 1 : 0;
		if ( mm_patterns[k] ) {
			mat = (pbMapMaterial_t *)( sm + 1 );
			Q_strncpyz( mat->shader, mm_patterns[k], sizeof( mat->shader ) );
			mat->surfaceFlags = k == 4 ? 0x40000000 : 0;	// no shader has this flag
			mat->friction = 0.0f;
			mat->restitution = 0.0f;
		}
		mg = BG_PB_Add( &b, PB_ADD_MAP_GEOMETRY, sizeof( *mg ) );
		mg->index = -1;
		mg->model = 0;
		mg->motion = PB_MOTION_STATIC;
		mg->friction = 1.0f;
		if ( BG_PB_Run( &b, st_results, sizeof( st_results ) ) != 3 ) {
			print( "physmat: FAILED to run\n" );
			return;
		}
		res = (const pbResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 1 );
		set[k] = res ? res->value : -1;

		if ( !found ) {
			if ( !MM_FindFloor( floorPos ) ) {
				print( "physmat: no flat floor found\n" );
				return;
			}
			found = qtrue;
		}

		BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
		box = BG_PB_Add( &b, PB_ADD_BODY, sizeof( *box ) );
		box->index = 8;
		box->shape = PB_SHAPE_BOX;
		box->motion = PB_MOTION_DYNAMIC;
		VectorSet( box->halfExtents, 8, 8, 8 );
		VectorSet( box->origin, floorPos[0], floorPos[1], floorPos[2] + 8.25f );
		box->linearVelocity[0] = 300.0f;
		box->friction = 1.0f;
		for ( f = 0; f < MM_FRAMES; f++ ) {
			st = BG_PB_Add( &b, PB_STEP, sizeof( *st ) );
			st->deltaTime = 1.0f / 60.0f;
		}
		gs = BG_PB_Add( &b, PB_GET_STATES, sizeof( *gs ) + sizeof( int ) );
		gs->numBodies = 1;
		( (int *)( gs + 1 ) )[0] = 8;
		BG_PB_Add( &b, PB_HASH_STATE, sizeof( pbHeader_t ) );
		if ( BG_PB_Run( &b, st_results, sizeof( st_results ) ) != MM_FRAMES + 3 ) {
			print( "physmat: FAILED to slide\n" );
			return;
		}
		if ( ( (const pbResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 0 ) )->value == PB_INVALID_BODY ) {
			bodiesOk = qfalse;
		}
		sr = (const pbStatesResult_t *)BG_PB_Result( st_results, sizeof( st_results ), MM_FRAMES + 1 );
		slid[k] = ( sr && sr->numBodies == 1 && ( (const pbBodyState_t *)( sr + 1 ) )->valid )
			? ( (const pbBodyState_t *)( sr + 1 ) )->origin[0] - floorPos[0] : -1.0f;
		hr = (const pbHashResult_t *)BG_PB_Result( st_results, sizeof( st_results ), MM_FRAMES + 2 );
		if ( !hr || hr->hdr.op != PB_HASH_STATE ) {
			hashesOk = qfalse;
			continue;
		}
		hashLow[k] = hr->low;
		hashHigh[k] = hr->high;
		for ( j = 0; j < k; j++ ) {
			if ( hashLow[j] == hashLow[k] && hashHigh[j] == hashHigh[k] ) {
				hashesOk = qfalse;
			}
		}
	}

	ok = bodiesOk && hashesOk && set[0] == 0 && set[1] == 1 && set[2] == 1 && set[3] == 1 && set[4] == 1 && set[5] == 1
		&& slid[0] > 0.0f && slid[1] > 2.0f * slid[0] && slid[2] == slid[1] && slid[3] == slid[0] && slid[4] == slid[0]
		&& slid[5] == slid[1];
	Com_sprintf( line, sizeof( line ), "physmat: floor %.0f %.0f %.0f slid none %.2f all %.2f case %.2f unmatched %.2f flags %.2f any %.2f, hashes %s %s\n",
		floorPos[0], floorPos[1], floorPos[2], slid[0], slid[1], slid[2], slid[3], slid[4], slid[5],
		hashesOk ? "distinct" : "NOT distinct", ok ? "ok" : "FAILED" );
	print( line );
}

static void ST_MapTest( void (*print)( const char *msg ), bgTraceFunc_t trace, bgOutsideFunc_t outsideFunc ) {
	static float starts[ MT_BATCH ][3], ends[ MT_BATCH ][3];
	pbBuffer_t b;
	pbResetWorld_t *rw;
	pbAddMapModel_t *mm;
	pbAddMapGeometry_t *mg;
	const pbMapGeometryResult_t *mr;
	int i, done = 0, used = 0, budgetOk = 0, hits = 0, agree = 0, missed = 0, extra = 0, behind = 0, outside = 0;
	int numBrushes = 0, numSkipped = 0, numCurves = 0, numPieces = 0;
	unsigned int fingerprint = 2166136261u;
	char line[256];

	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	rw = BG_PB_Add( &b, PB_RESET_WORLD, sizeof( *rw ) );
	rw->maxBodies = 16;
	mg = BG_PB_Add( &b, PB_ADD_MAP_GEOMETRY, sizeof( *mg ) );
	mg->index = -1;
	mg->model = 0;
	mg->motion = PB_MOTION_STATIC;
	if ( BG_PB_Run( &b, st_results, sizeof( st_results ) ) != 2 ) {
		print( "physmap: FAILED to run\n" );
		return;
	}
	mr = (const pbMapGeometryResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 1 );
	if ( !mr || mr->body == PB_INVALID_BODY ) {
		print( "physmap: FAILED, no map body\n" );
		return;
	}
	numBrushes = mr->numBrushes;
	numSkipped = mr->numSkipped;
	numCurves = mr->numCurves;
	numPieces = mr->numPieces;

	mt_seed = 12345;
	while ( done < MT_RAYS ) {
		int n = 0;

		BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
		while ( n < MT_BATCH && done + n < MT_RAYS ) {
			pbCastRay_t *ray = BG_PB_Add( &b, PB_CAST_RAY, sizeof( *ray ) );
			VectorSet( starts[n], MT_Random( 2048 ), MT_Random( 2048 ), MT_Random( 1024 ) );
			VectorSet( ends[n], starts[n][0] + MT_Random( 1024 ), starts[n][1] + MT_Random( 1024 ), starts[n][2] + MT_Random( 1024 ) );
			VectorCopy( starts[n], ray->start );
			VectorCopy( ends[n], ray->end );
			n++;
		}
		if ( BG_PB_Run( &b, st_results, sizeof( st_results ) ) != n ) {
			print( "physmap: FAILED, rays did not run\n" );
			return;
		}

		for ( i = 0; i < n; i++ ) {
			const pbRayResult_t *rr = (const pbRayResult_t *)BG_PB_Result( st_results, sizeof( st_results ), i );
			float cmFrac, len, cmDist, phDist, diff[3], from[3], to[3], backFrac;
			qboolean startSolid;

			fingerprint = ( fingerprint ^ (unsigned int)rr->hit ) * 16777619u;
			fingerprint = ( fingerprint ^ *(const unsigned int *)&rr->fraction ) * 16777619u;

			trace( starts[i], ends[i], &cmFrac, &startSolid );
			if ( startSolid ) {
				continue;	// inside a brush, or blocked by a mover: not comparable
			}
			used++;
			if ( !rr->hit && cmFrac >= 1.0f ) {
				continue;	// nothing on either side: agrees, but tests nothing
			}
			hits++;
			VectorSubtract( ends[i], starts[i], diff );
			len = VectorLength( diff );
			cmDist = cmFrac * len;
			phDist = rr->hit ? rr->fraction * len : len;
			if ( phDist < cmDist - MT_TOLERANCE ) {
				// a slab hit from behind has its surface MT_SLAB against the
				// hit normal; a ray that starts inside a slab gets the
				// surface's own normal, and the surface is along it. Trace
				// through the surface from the front, from each side.
				VectorMA( rr->endpos, -( MT_SLAB + MT_TOLERANCE ), rr->normal, from );
				VectorMA( rr->endpos, MT_TOLERANCE, rr->normal, to );
				trace( from, to, &backFrac, &startSolid );
				if ( backFrac >= 1.0f || startSolid ) {
					VectorMA( rr->endpos, MT_SLAB + MT_TOLERANCE, rr->normal, from );
					VectorMA( rr->endpos, -MT_TOLERANCE, rr->normal, to );
					trace( from, to, &backFrac, &startSolid );
				}
				if ( backFrac < 1.0f && !startSolid ) {
					behind++;
				} else if ( outsideFunc && outsideFunc( rr->endpos ) ) {
					outside++;
				} else {
					extra++;
				}
			} else if ( phDist > cmDist + MT_TOLERANCE ) {
				missed++;
			} else {
				agree++;
			}
		}
		done += n;
	}

	// the engine allows about two copies of the map's brushes per world: a
	// second add of them works, a third is refused
	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	for ( i = 0; i < 2; i++ ) {
		mm = BG_PB_Add( &b, PB_ADD_MAP_MODEL, sizeof( *mm ) );
		mm->index = -1;
		mm->model = 0;
		mm->motion = PB_MOTION_STATIC;
	}
	if ( BG_PB_Run( &b, st_results, sizeof( st_results ) ) == 2 ) {
		const pbMapModelResult_t *second = (const pbMapModelResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 0 );
		const pbMapModelResult_t *third = (const pbMapModelResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 1 );
		budgetOk = second && third && second->body != PB_INVALID_BODY && third->body == PB_INVALID_BODY;
	}

	Com_sprintf( line, sizeof( line ), "physmap: brushes %i curves %i pieces %i skipped %i rays %i hits %i agree %i missed %i behind %i outside %i extra %i fingerprint %08x budget %s\n",
		numBrushes, numCurves, numPieces, numSkipped, used, hits, agree, missed, behind, outsideFunc ? outside : -1, extra,
		fingerprint, budgetOk ? "ok" : "FAILED" );
	print( line );

	ST_MaterialTest( print );
}

void BG_PhysicsSelfTest( void (*print)( const char *msg ), bgTraceFunc_t trace, bgOutsideFunc_t outside ) {
	static int lows[ ST_FRAMES ], highs[ ST_FRAMES ];
	pbBuffer_t b;
	pbCastRay_t *ray;
	pbGetStates_t *gs;
	const pbRayResult_t *rr;
	const pbStatesResult_t *sr;
	const pbBodyState_t *ps;
	int frame, n, low, high, rollbackOk = 1, setupOk, worldNew;
	char line[256];

	if ( !BG_PhysicsAvailable() ) {
		print( "phystest: trap_PhysicsBatch_KQ not available\n" );
		return;
	}

	// a module that was just loaded or restarted must get a new, empty world:
	// a player body from an earlier run means the world was kept
	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	gs = BG_PB_Add( &b, PB_GET_STATES, sizeof( *gs ) + sizeof( int ) );
	gs->numBodies = 1;
	( (int *)( gs + 1 ) )[0] = ST_PLAYER;
	BG_PB_Run( &b, st_results, sizeof( st_results ) );
	sr = (const pbStatesResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 0 );
	worldNew = ( sr && sr->numBodies == 1 && !( (const pbBodyState_t *)( sr + 1 ) )->valid );

	if ( trace ) {
		ST_MapTest( print, trace, outside );
	}

	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	ST_Setup( &b );
	n = b.count;
	setupOk = BG_PB_Run( &b, st_results, sizeof( st_results ) ) == n;
	{
		// every body was added (setup results after RESET_WORLD are body handles)
		int i;
		for ( i = 1; i < n && setupOk; i++ ) {
			const pbResult_t *r = (const pbResult_t *)BG_PB_Result( st_results, sizeof( st_results ), i );
			if ( !r || r->value == PB_INVALID_BODY ) {
				setupOk = 0;
			}
		}
	}

	for ( frame = 0; frame < ST_FRAMES; frame++ ) {
		if ( frame == ST_SAVE_FRAME && ST_Value( PB_SAVE_STATE, sizeof( pbSlot_t ), 0 ) <= 0 ) {
			setupOk = 0;
		}
		if ( !ST_RunFrame( frame, &lows[frame], &highs[frame] ) ) {
			setupOk = 0;
		}
	}

	// roll back: undo the add, restore, re-simulate
	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	{
		pbBody_t *rm = BG_PB_Add( &b, PB_REMOVE_BODY, sizeof( *rm ) );
		rm->body = ST_THROWN;
	}
	BG_PB_Run( &b, st_results, sizeof( st_results ) );
	if ( ST_Value( PB_RESTORE_STATE, sizeof( pbSlot_t ), 0 ) != 1 ) {
		rollbackOk = 0;
	}
	for ( frame = ST_SAVE_FRAME; frame < ST_FRAMES && rollbackOk; frame++ ) {
		if ( !ST_RunFrame( frame, &low, &high ) || low != lows[frame] || high != highs[frame] ) {
			rollbackOk = 0;
		}
	}

	// queries: a ray down onto the floor, and the players' states
	BG_PB_Init( &b, st_cmds, sizeof( st_cmds ) );
	ray = BG_PB_Add( &b, PB_CAST_RAY, sizeof( *ray ) );
	VectorSet( ray->start, 300, 300, 100 );
	VectorSet( ray->end, 300, 300, -100 );
	gs = BG_PB_Add( &b, PB_GET_STATES, sizeof( *gs ) + 2 * sizeof( int ) );
	gs->numBodies = 2;
	( (int *)( gs + 1 ) )[0] = ST_PLAYER;
	( (int *)( gs + 1 ) )[1] = ST_PLAYER + 1;
	n = BG_PB_Run( &b, st_results, sizeof( st_results ) );
	rr = (const pbRayResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 0 );
	sr = (const pbStatesResult_t *)BG_PB_Result( st_results, sizeof( st_results ), 1 );
	ps = sr ? (const pbBodyState_t *)( sr + 1 ) : NULL;

	Com_sprintf( line, sizeof( line ), "phystest: %s frames %i hash %08x%08x rollback %s ray %s players %s world %s x %i %i\n",
		setupOk ? "setup ok" : "setup FAILED", ST_FRAMES, highs[ST_FRAMES - 1], lows[ST_FRAMES - 1],
		rollbackOk ? "ok" : "FAILED",
		( n == 2 && rr && rr->hit && rr->endpos[2] > -0.01f && rr->endpos[2] < 0.01f ) ? "ok" : "FAILED",
		( ps && ps[0].valid && ps[1].valid ) ? "ok" : "FAILED",
		worldNew ? "new" : "kept",
		ps ? (int)ps[0].origin[0] : 0, ps ? (int)ps[1].origin[0] : 0 );
	print( line );
}
