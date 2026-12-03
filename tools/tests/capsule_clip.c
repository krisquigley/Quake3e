/* Traces against temporary capsule models and boxes (#174, #239). Run from the repository root:
 * make -j8 BUILD_CLIENT=0 USE_SDL=0 USE_CURL=0 USE_JOLT=0 BUILD_DIR=/tmp/capsule-clip \
 *   LDFLAGS='tools/tests/capsule_clip.c -Wl,--wrap=main -lm -ldl'
 * /tmp/capsule-clip/release-linux-x86_64/quake3e.ded.x64 [work dir]
 *
 * Writes a map with no brushes (one leaf each side of a plane far below)
 * and a stub default.cfg into the work dir, starts the engine on them, and
 * traces points, boxes and capsules against a temporary capsule and a
 * temporary box from every side, as the cgame does (trap_CM_TempCapsuleModel
 * and a transformed trace), through the collision provider (col_public.h),
 * and as the server does against a linked SVF_CAPSULE entity (SV_Trace,
 * SV_PointContents). Each answer is checked against the exact distance
 * between the two shapes, computed here in double precision:
 *
 *   - a trace that starts inside the target is startsolid;
 *   - a trace whose path reaches the target stops at most 0.5 units short of
 *     it and not inside it (a graze less than SURFACE_CLIP_EPSILON deep may
 *     go on);
 *   - a trace whose path stays clear of the target by more than 0.5 units
 *     doesn't stop;
 *   - the same trace twice gives the same bytes (a box traced against a
 *     capsule builds a temporary box of its own, which once overwrote the
 *     capsule's bounds);
 *   - the provider, the server and CM_* agree.
 *
 * Every pair with a capsule in it (a capsule target, or a capsule moving
 * against a box, #239) is exact and held tighter:
 *
 *   - startsolid if and only if it starts inside;
 *   - a trace that starts more than SURFACE_CLIP_EPSILON (0.125) clear and
 *     stops, stops that far from it, within 0.01;
 *   - a trace that starts more than the epsilon clear and comes within it
 *     stops; one that stays more than the epsilon clear doesn't.
 *
 * Only a box or a point against a box is id's brush code, held to the looser
 * checks above.
 *
 * Exit status 0 pass, 1 fail.
 */
#include "../../code/server/server.h"
#include "../../code/qcommon/qfiles.h"
#include "../../code/qcommon/col_public.h"
#include <sys/stat.h>
#include <math.h>

#define TARGET_NUM	5
#define EPSILON		0.125	// SURFACE_CLIP_EPSILON
#define NUM_TARGETS	10	// targets[] and movers[] below
#define NUM_MOVERS	7

static int failures, checks;
static int cur_target = -1, cur_mover = -1, pair_failures[NUM_TARGETS][NUM_MOVERS];

static void fail( const char *fmt, ... ) {
	va_list ap;
	if ( cur_target >= 0 && cur_mover >= 0 ) {
		pair_failures[cur_target][cur_mover]++;
	}
	if ( ++failures > 40 || ( getenv( "CAPSULE_CLIP_TARGET" ) && atoi( getenv( "CAPSULE_CLIP_TARGET" ) ) != cur_target ) ) {
		return;
	}
	va_start( ap, fmt );
	fputs( "FAIL: ", stderr );
	vfprintf( stderr, fmt, ap );
	fputc( '\n', stderr );
	va_end( ap );
}

/* ---- the map ---- */

static void write_file( const char *path, const void *data, size_t len ) {
	FILE *f = fopen( path, "wb" );
	if ( !f || fwrite( data, 1, len, f ) != len ) {
		fprintf( stderr, "can't write %s\n", path );
		exit( 1 );
	}
	fclose( f );
}

// one shader, one plane far below, one node with a leaf each side, the world model
static void write_map( const char *path ) {
	static byte buf[4096];
	dheader_t *h = (dheader_t *)buf;
	int ofs = sizeof( *h );
	const char ents[] = "{\n\"classname\" \"worldspawn\"\n}\n";
	dshader_t shader;
	dplane_t plane;
	dnode_t node;
	dleaf_t leafs[2];
	dmodel_t model;
	int i;

	memset( buf, 0, sizeof( buf ) );
	h->ident = BSP_IDENT;
	h->version = BSP_VERSION;

#define LUMP( n, data, len ) do { h->lumps[n].fileofs = ofs; h->lumps[n].filelen = (len); \
	memcpy( buf + ofs, (data), (len) ); ofs += ( (len) + 3 ) & ~3; } while ( 0 )

	LUMP( LUMP_ENTITIES, ents, sizeof( ents ) );
	memset( &shader, 0, sizeof( shader ) );
	strcpy( shader.shader, "noshader" );
	LUMP( LUMP_SHADERS, &shader, sizeof( shader ) );
	memset( &plane, 0, sizeof( plane ) );
	plane.normal[2] = 1;
	plane.dist = -8192;
	LUMP( LUMP_PLANES, &plane, sizeof( plane ) );
	memset( &node, 0, sizeof( node ) );
	node.children[0] = -1;
	node.children[1] = -2;
	LUMP( LUMP_NODES, &node, sizeof( node ) );
	memset( leafs, 0, sizeof( leafs ) );
	for ( i = 0; i < 2; i++ ) {
		leafs[i].cluster = -1;
	}
	LUMP( LUMP_LEAFS, leafs, sizeof( leafs ) );
	memset( &model, 0, sizeof( model ) );
	for ( i = 0; i < 3; i++ ) {
		model.mins[i] = -4096;
		model.maxs[i] = 4096;
	}
	LUMP( LUMP_MODELS, &model, sizeof( model ) );
	for ( i = 0; i < HEADER_LUMPS; i++ ) {
		if ( !h->lumps[i].filelen ) {
			h->lumps[i].fileofs = ofs;
		}
	}
#undef LUMP
	write_file( path, buf, ofs );
}

/* ---- shapes and their exact distances ---- */

typedef struct {
	qboolean capsule;
	vec3_t mins, maxs;	// relative to the origin, as an entity's r.mins and r.maxs
} shape_t;

// a capsule as the collision code makes it from its bounds: vertical, on the
// bounds' centre, the radius the smallest of the half sizes (#241)
typedef struct {
	double c[3], a, r;	// centre, half the segment's length, radius
} capsule_t;

static capsule_t to_capsule( const shape_t *s, const double at[3] ) {
	capsule_t k;
	double hx = ( s->maxs[0] - s->mins[0] ) * 0.5, hy = ( s->maxs[1] - s->mins[1] ) * 0.5;
	double hz = ( s->maxs[2] - s->mins[2] ) * 0.5;
	int i;
	for ( i = 0; i < 3; i++ ) {
		k.c[i] = at[i] + ( s->mins[i] + s->maxs[i] ) * 0.5;
	}
	k.r = hx < hy ? hx : hy;
	if ( hz < k.r ) {
		k.r = hz;
	}
	k.a = hz - k.r;
	return k;
}

static double point_box( const double p[3], const double lo[3], const double hi[3] ) {
	double d = 0, g;
	int i;
	for ( i = 0; i < 3; i++ ) {
		g = p[i] < lo[i] ? lo[i] - p[i] : p[i] > hi[i] ? p[i] - hi[i] : 0;
		d += g * g;
	}
	return sqrt( d );
}

// the distance from a vertical segment to a box: convex along the segment
static double segment_box( const capsule_t *k, const double lo[3], const double hi[3] ) {
	double t0 = -k->a, t1 = k->a, p[3];
	int n;
	for ( n = 0; n < 200 && t1 - t0 > 1e-9; n++ ) {
		double m0 = t0 + ( t1 - t0 ) / 3, m1 = t1 - ( t1 - t0 ) / 3, d0, d1;
		p[0] = k->c[0]; p[1] = k->c[1]; p[2] = k->c[2] + m0;
		d0 = point_box( p, lo, hi );
		p[2] = k->c[2] + m1;
		d1 = point_box( p, lo, hi );
		if ( d0 < d1 ) {
			t1 = m1;
		} else {
			t0 = m0;
		}
	}
	p[0] = k->c[0]; p[1] = k->c[1]; p[2] = k->c[2] + ( t0 + t1 ) * 0.5;
	return point_box( p, lo, hi );
}

// how far apart two shapes are, negative when they overlap (only its sign
// and its size near zero matter)
static double separation( const shape_t *m, const double mp[3], const shape_t *t, const double tp[3] ) {
	double mlo[3], mhi[3], tlo[3], thi[3];
	int i;
	for ( i = 0; i < 3; i++ ) {
		mlo[i] = mp[i] + m->mins[i]; mhi[i] = mp[i] + m->maxs[i];
		tlo[i] = tp[i] + t->mins[i]; thi[i] = tp[i] + t->maxs[i];
	}
	if ( m->capsule && t->capsule ) {
		capsule_t a = to_capsule( m, mp ), b = to_capsule( t, tp );
		double dx = a.c[0] - b.c[0], dy = a.c[1] - b.c[1];
		double gap = fabs( a.c[2] - b.c[2] ) - a.a - b.a;
		if ( gap < 0 ) {
			gap = 0;
		}
		return sqrt( dx * dx + dy * dy + gap * gap ) - a.r - b.r;
	}
	if ( t->capsule ) {
		capsule_t b = to_capsule( t, tp );
		return segment_box( &b, mlo, mhi ) - b.r;
	}
	if ( m->capsule ) {
		capsule_t a = to_capsule( m, mp );
		return segment_box( &a, tlo, thi ) - a.r;
	}
	{
		// two boxes: the distance between them, or minus the least overlap
		double d = 0, most = -1e30, g;
		for ( i = 0; i < 3; i++ ) {
			g = tlo[i] - mhi[i] > mlo[i] - thi[i] ? tlo[i] - mhi[i] : mlo[i] - thi[i];
			if ( g > most ) {
				most = g;
			}
			if ( g > 0 ) {
				d += g * g;
			}
		}
		return most > 0 ? sqrt( d ) : most;
	}
}

static void lerp( double out[3], const vec3_t a, const vec3_t b, double f ) {
	int i;
	for ( i = 0; i < 3; i++ ) {
		out[i] = a[i] + ( b[i] - a[i] ) * f;
	}
}

typedef struct {
	qboolean startsolid, hits;
	double fraction, closest, first;	// the first touch, the least separation on the path, and at its start
} expect_t;

static expect_t reference( const shape_t *m, const vec3_t start, const vec3_t end, const shape_t *t, const vec3_t org ) {
	const double tp[3] = { org[0], org[1], org[2] };
	const int steps = 2000;
	expect_t e;
	double p[3], s, lo, hi;
	int k;

	memset( &e, 0, sizeof( e ) );
	e.fraction = 1;
	e.closest = 1e30;
	lerp( p, start, end, 0 );
	s = e.first = separation( m, p, t, tp );
	if ( s < 0 ) {
		e.startsolid = e.hits = qtrue;
		e.fraction = 0;
		e.closest = s;
		return e;
	}
	for ( k = 1; k <= steps; k++ ) {
		lerp( p, start, end, (double)k / steps );
		s = separation( m, p, t, tp );
		if ( s < e.closest ) {
			e.closest = s;
		}
		if ( s < 0 && !e.hits ) {
			e.hits = qtrue;
			lo = (double)( k - 1 ) / steps;
			hi = (double)k / steps;
			while ( hi - lo > 1e-9 ) {
				double mid = ( lo + hi ) * 0.5;
				lerp( p, start, end, mid );
				if ( separation( m, p, t, tp ) < 0 ) {
					hi = mid;
				} else {
					lo = mid;
				}
			}
			e.fraction = lo;
		}
	}
	return e;
}

/* ---- the checks ---- */

static const shape_t targets[NUM_TARGETS] = {
	{ qtrue,  { -15, -15, -24 }, { 15, 15, 32 } },	// a player's bounds, as a capsule
	{ qtrue,  { -10, -10, -10 }, { 10, 10, 10 } },	// a sphere
	{ qtrue,  { -20, -20, 0 }, { 20, 20, 30 } },	// short: no straight part
	{ qtrue,  { -4, -6, -2 }, { 6, 2, 12 } },		// off its origin
	{ qtrue,  { -30, -30, -8 }, { 30, 30, 8 } },	// wide: the radius from z
	{ qtrue,  { -20, -6, -30 }, { 20, 6, 30 } },	// flat: the radius from y (#241)
	{ qfalse, { -15, -15, -24 }, { 15, 15, 32 } },	// the same bounds as a box
	{ qfalse, { -4, -4, -4 }, { 4, 4, 4 } },		// a small cube, narrower than the capsules
	{ qfalse, { -40, -10, -2 }, { 24, 30, 6 } },	// a flat plank off its origin
	{ qfalse, { -2, -3, -30 }, { 2, 3, 40 } },		// a thin post
};
static const char *target_names[] = { "player capsule", "sphere capsule", "squat capsule", "offset capsule",
	"wide capsule", "flat capsule", "player box", "small cube", "plank", "post" };

static const shape_t movers[NUM_MOVERS] = {
	{ qfalse, { 0, 0, 0 }, { 0, 0, 0 } },			// a point
	{ qfalse, { -8, -8, -8 }, { 8, 8, 8 } },		// a box
	{ qfalse, { -4, -6, -2 }, { 6, 2, 12 } },		// a box off its origin
	{ qtrue,  { -15, -15, -24 }, { 15, 15, 32 } },	// a player capsule
	{ qtrue,  { -6, -6, -6 }, { 6, 6, 6 } },		// a small sphere
	{ qtrue,  { -3, -5, -10 }, { 7, 1, 20 } },		// a capsule off its origin
	{ qtrue,  { -20, -20, -5 }, { 20, 20, 5 } },	// a wide capsule: the radius from z
};
static const char *mover_names[] = { "point", "box", "offset box", "player capsule", "sphere", "offset capsule",
	"wide capsule" };

static uint64_t rng = 174;

static double unit( void ) {
	uint64_t z = ( rng += 0x9e3779b97f4a7c15ULL );
	z = ( z ^ ( z >> 30 ) ) * 0xbf58476d1ce4e5b9ULL;
	z = ( z ^ ( z >> 27 ) ) * 0x94d049bb133111ebULL;
	return (double)( ( z ^ ( z >> 31 ) ) >> 11 ) * ( 1.0 / 9007199254740992.0 );
}

static sharedEntity_t gents[MAX_GENTITIES];

static void place_target( const shape_t *t, const vec3_t org ) {
	sharedEntity_t *ent = &gents[TARGET_NUM];
	SV_UnlinkEntity( ent );
	memset( ent, 0, sizeof( *ent ) );
	ent->s.number = TARGET_NUM;
	ent->r.svFlags = t->capsule ? SVF_CAPSULE : 0;
	ent->r.contents = CONTENTS_BODY;
	ent->r.ownerNum = ENTITYNUM_NONE;
	VectorCopy( t->mins, ent->r.mins );
	VectorCopy( t->maxs, ent->r.maxs );
	VectorCopy( org, ent->r.currentOrigin );
	VectorCopy( org, ent->s.pos.trBase );
	SV_LinkEntity( ent );
}

static int same_trace( const trace_t *a, const trace_t *b ) {
	return a->allsolid == b->allsolid && a->startsolid == b->startsolid && a->fraction == b->fraction
		&& VectorCompare( a->endpos, b->endpos ) && VectorCompare( a->plane.normal, b->plane.normal )
		&& a->plane.dist == b->plane.dist && a->contents == b->contents && a->surfaceFlags == b->surfaceFlags;
}

static int hit_count[NUM_TARGETS][NUM_MOVERS], startsolid_count[NUM_TARGETS][NUM_MOVERS];

// one trace through every path, checked against the reference
static void check_trace( int ti, int mi, const vec3_t org, const vec3_t start, const vec3_t end, const char *what ) {
	const shape_t *t = &targets[ti], *m = &movers[mi];
	const colProvider_t *col = Col_Provider();
	trace_t tr, again, viaCol, viaSv;
	clipHandle_t h;
	expect_t e = reference( m, start, end, t, org );
	double len = Distance( start, end ), at[3], gap;
	const qboolean exact = m->capsule || t->capsule;
	const double tp[3] = { org[0], org[1], org[2] };
	char label[256];

	Com_sprintf( label, sizeof( label ), "%s against %s, %s (%.2f %.2f %.2f)->(%.2f %.2f %.2f)",
		mover_names[mi], target_names[ti], what, start[0], start[1], start[2], end[0], end[1], end[2] );
	checks++;
	cur_target = ti;
	cur_mover = mi;

	// the cgame: a temporary model, traced twice (the second sees what the
	// first left behind)
	h = CM_TempBoxModel( t->mins, t->maxs, t->capsule );
	CM_TransformedBoxTrace( &tr, start, end, m->mins, m->maxs, h, CONTENTS_BODY, org, vec3_origin, m->capsule );
	CM_TransformedBoxTrace( &again, start, end, m->mins, m->maxs, h, CONTENTS_BODY, org, vec3_origin, m->capsule );
	if ( !same_trace( &tr, &again ) ) {
		fail( "%s: a second trace against the same model differs (fraction %g, then %g)", label, tr.fraction, again.fraction );
	}
	h = col->TempBoxModel( t->mins, t->maxs, t->capsule );
	col->TransformedBoxTrace( &viaCol, start, end, m->mins, m->maxs, h, CONTENTS_BODY, org, vec3_origin, m->capsule );
	if ( !same_trace( &tr, &viaCol ) ) {
		fail( "%s: the collision provider differs from CM_*", label );
	}
	// the server: the linked entity, and nothing else in the world. It finds
	// the entity from the two shapes' bounds, so every shape must stay
	// inside its own (#241).
	SV_Trace( &viaSv, start, m->mins, m->maxs, end, ENTITYNUM_NONE, CONTENTS_BODY, m->capsule );
	if ( viaSv.fraction != tr.fraction || viaSv.startsolid != tr.startsolid || viaSv.allsolid != tr.allsolid ) {
		fail( "%s: SV_Trace (fraction %g startsolid %i) differs from CM_* (fraction %g startsolid %i)",
			label, viaSv.fraction, viaSv.startsolid, tr.fraction, tr.startsolid );
	} else if ( tr.fraction < 1 && viaSv.entityNum != TARGET_NUM ) {
		fail( "%s: SV_Trace hit entity %i, not %i", label, viaSv.entityNum, TARGET_NUM );
	}

	if ( e.startsolid ) {
		if ( !tr.startsolid ) {
			fail( "%s: starts %.3f inside, not startsolid (fraction %g)", label, -e.closest, tr.fraction );
		}
		startsolid_count[ti][mi]++;
		return;
	}
	if ( tr.startsolid ) {
		fail( "%s: starts %.4f clear, but startsolid", label, e.first );
		return;
	}

	// with a capsule in it, the answer is exact: a trace that starts more
	// than the epsilon clear stops the epsilon from the target, and if and
	// only if it comes within the epsilon
	if ( exact && e.first > EPSILON + 0.01 ) {
		if ( e.closest < EPSILON - 0.01 && tr.fraction >= 1 ) {
			fail( "%s: comes within %.4f of it (%s), but doesn't stop", label, e.closest,
				e.hits ? "touching it" : "a graze" );
			return;
		}
		if ( e.closest > EPSILON + 0.01 && tr.fraction < 1 ) {
			fail( "%s: stays %.4f clear, but stops at %.4f", label, e.closest, tr.fraction );
			return;
		}
		if ( tr.fraction < 1 ) {
			lerp( at, start, end, tr.fraction );
			gap = separation( m, at, t, tp );
			if ( fabs( gap - EPSILON ) > 0.01 ) {
				fail( "%s: stops %.4f from it, not %g (fraction %.5f, first touch %.5f)", label, gap, EPSILON,
					tr.fraction, e.fraction );
			}
		}
	}
	if ( e.hits ) {
		hit_count[ti][mi]++;
		if ( tr.fraction >= 1 && e.closest > -0.125 ) {
			return;	// a graze within SURFACE_CLIP_EPSILON (0.125)
		}
		if ( tr.fraction >= 1 ) {
			fail( "%s: reaches %.3f into it at fraction %.4f, but doesn't stop", label, -e.closest, e.fraction );
			return;
		}
	} else if ( e.closest > 0.5 ) {
		if ( tr.fraction < 1 ) {
			fail( "%s: stays %.3f clear, but stops at %.4f", label, e.closest, tr.fraction );
		}
		return;
	} else if ( tr.fraction >= 1 ) {
		return;	// within the epsilons of grazing it: either is fine
	}
	// stopped: short of the target and not inside it
	lerp( at, start, end, tr.fraction );
	gap = separation( m, at, t, tp );
	if ( gap < -0.01 || gap > 0.5 ) {
		fail( "%s: stops %.3f from it at fraction %.4f (first touch %.4f)", label, gap, tr.fraction, e.fraction );
	}
	if ( tr.fraction > e.fraction + 0.01 / len ) {
		fail( "%s: stops at %.4f, past the first touch at %.4f", label, tr.fraction, e.fraction );
	}
	if ( fabs( VectorLength( tr.plane.normal ) - 1 ) > 0.001 ) {
		fail( "%s: the plane's normal isn't a unit vector", label );
	} else {
		vec3_t dir;
		VectorSubtract( end, start, dir );
		if ( DotProduct( dir, tr.plane.normal ) > 0 ) {
			fail( "%s: the plane faces away from the trace (normal %.3f %.3f %.3f)", label,
				tr.plane.normal[0], tr.plane.normal[1], tr.plane.normal[2] );
		}
	}
	if ( tr.contents != CONTENTS_BODY ) {
		fail( "%s: contents %#x, not CONTENTS_BODY", label, tr.contents );
	}
}

// a point inside, outside, and the server's view of it
static void check_point( int ti, const vec3_t org, const vec3_t p ) {
	const shape_t *t = &targets[ti];
	const shape_t point = { qfalse, { 0, 0, 0 }, { 0, 0, 0 } };
	const double pp[3] = { p[0], p[1], p[2] }, tp[3] = { org[0], org[1], org[2] };
	const double s = separation( &point, pp, t, tp );
	clipHandle_t h;
	int c, sc;

	if ( fabs( s ) < 0.05 ) {
		return;
	}
	checks++;
	cur_mover = -1;
	h = CM_TempBoxModel( t->mins, t->maxs, t->capsule );
	c = CM_TransformedPointContents( p, h, org, vec3_origin );
	sc = SV_PointContents( p, ENTITYNUM_NONE );
	if ( ( s < 0 ) != ( c == CONTENTS_BODY ) || ( c && c != CONTENTS_BODY ) ) {
		fail( "point contents %#x at (%.2f %.2f %.2f), %.3f %s %s", c, p[0], p[1], p[2], fabs( s ),
			s < 0 ? "inside" : "outside", target_names[ti] );
	}
	if ( sc != c ) {
		fail( "SV_PointContents %#x at (%.2f %.2f %.2f) differs from CM_* %#x (%s)", sc, p[0], p[1], p[2], c,
			target_names[ti] );
	}
}

static void random_dir( vec3_t d ) {
	double x, y, z, l;
	do {
		x = unit() * 2 - 1; y = unit() * 2 - 1; z = unit() * 2 - 1;
		l = x * x + y * y + z * z;
	} while ( l < 0.01 || l > 1 );
	l = sqrt( l );
	VectorSet( d, x / l, y / l, z / l );
}

static void check_target( int ti ) {
	const vec3_t org = { 100, 200, 50 };
	vec3_t centre, start, end, d, aim;
	int mi, i, j, x, y, z;

	place_target( &targets[ti], org );
	for ( i = 0; i < 3; i++ ) {
		centre[i] = org[i] + ( targets[ti].mins[i] + targets[ti].maxs[i] ) * 0.5f;
	}

	for ( mi = 0; mi < (int)ARRAY_LEN( movers ); mi++ ) {
		// straight at the centre from the 26 sides, edges and corners, from
		// 120 away to 120 past
		for ( x = -1; x <= 1; x++ ) for ( y = -1; y <= 1; y++ ) for ( z = -1; z <= 1; z++ ) {
			if ( !x && !y && !z ) {
				continue;
			}
			VectorSet( d, x, y, z );
			VectorNormalize( d );
			VectorMA( centre, 120, d, start );
			VectorMA( centre, -120, d, end );
			check_trace( ti, mi, org, start, end, "straight in" );
			// stopping short, then stopping inside
			VectorMA( centre, 60, d, end );
			check_trace( ti, mi, org, start, end, "stopping short" );
			VectorMA( centre, 5, d, end );
			check_trace( ti, mi, org, start, end, "stopping inside" );
			// starting just clear and just inside, along the same line, and
			// staying put (a position test)
			for ( j = 0; j < 2; j++ ) {
				expect_t e;
				double touch[3];
				VectorMA( centre, 120, d, start );
				e = reference( &movers[mi], start, centre, &targets[ti], org );
				lerp( touch, start, centre, e.fraction );
				VectorCopy( touch, aim );
				VectorMA( aim, j ? -1.5f : 1.5f, d, start );
				VectorMA( start, -40, d, end );
				check_trace( ti, mi, org, start, end, j ? "from just inside" : "from just clear" );
				check_trace( ti, mi, org, start, start, j ? "position just inside" : "position just clear" );
			}
		}
		// random paths from every side, aimed near the centre: hits, grazes and misses
		for ( i = 0; i < 1500; i++ ) {
			random_dir( d );
			VectorMA( centre, 100 + 40 * unit(), d, start );
			for ( j = 0; j < 3; j++ ) {
				aim[j] = centre[j] + ( unit() * 2 - 1 ) * 45;
			}
			VectorSubtract( aim, start, d );
			VectorMA( start, 1 + unit() * 1.5, d, end );
			check_trace( ti, mi, org, start, end, "random" );
		}
		// random position tests near it
		for ( i = 0; i < 500; i++ ) {
			for ( j = 0; j < 3; j++ ) {
				start[j] = centre[j] + ( unit() * 2 - 1 ) * 50;
			}
			check_trace( ti, mi, org, start, start, "random position" );
		}
	}
	for ( i = 0; i < 2000; i++ ) {
		for ( j = 0; j < 3; j++ ) {
			start[j] = centre[j] + ( unit() * 2 - 1 ) * 40;
		}
		check_point( ti, org, start );
	}
	SV_UnlinkEntity( &gents[TARGET_NUM] );
}

// the capsule's own bounds and the trace's mask
static void check_handles( void ) {
	const vec3_t cmins = { -15, -15, -24 }, cmaxs = { 15, 15, 32 };
	const vec3_t bmins = { -3, -3, -3 }, bmaxs = { 3, 3, 3 };
	const vec3_t start = { 100, 0, 0 }, end = { -100, 0, 0 };
	vec3_t mins, maxs;
	clipHandle_t cap, box;
	trace_t tr;
	int capsule;

	checks++;
	cap = CM_TempBoxModel( cmins, cmaxs, qtrue );
	box = CM_TempBoxModel( bmins, bmaxs, qfalse );
	if ( cap == box ) {
		fail( "a temporary capsule and a temporary box share a handle" );
	}
	// a temporary box doesn't change the capsule
	CM_ModelBounds( cap, mins, maxs );
	if ( !VectorCompare( mins, cmins ) || !VectorCompare( maxs, cmaxs ) ) {
		fail( "the capsule's bounds are (%g %g %g)-(%g %g %g) after a temporary box", mins[0], mins[1], mins[2],
			maxs[0], maxs[1], maxs[2] );
	}
	CM_ModelBounds( box, mins, maxs );
	if ( !VectorCompare( mins, bmins ) || !VectorCompare( maxs, bmaxs ) ) {
		fail( "the box's bounds changed with the capsule" );
	}
	// a mask without CONTENTS_BODY passes through a capsule, as it does a box
	for ( capsule = 0; capsule < 2; capsule++ ) {
		cap = CM_TempBoxModel( cmins, cmaxs, qtrue );
		CM_BoxTrace( &tr, start, end, bmins, bmaxs, cap, CONTENTS_SOLID, capsule );
		if ( tr.fraction < 1 ) {
			fail( "a %s traced with CONTENTS_SOLID stops on a capsule", capsule ? "capsule" : "box" );
		}
		box = CM_TempBoxModel( cmins, cmaxs, qfalse );
		CM_BoxTrace( &tr, start, end, bmins, bmaxs, box, CONTENTS_SOLID, capsule );
		if ( tr.fraction < 1 ) {
			fail( "a %s traced with CONTENTS_SOLID stops on a box", capsule ? "capsule" : "box" );
		}
		cap = CM_TempBoxModel( cmins, cmaxs, qtrue );
		CM_BoxTrace( &tr, start, end, bmins, bmaxs, cap, MASK_PLAYERSOLID, capsule );
		if ( tr.fraction >= 1 ) {
			fail( "a %s traced with MASK_PLAYERSOLID passes through a capsule", capsule ? "capsule" : "box" );
		}
	}
}

/* ---- capsules against brushes (#242) ---- */

// a brush as planes, the first six axial (-x +x -y +y -z +z, as the BSP
// keeps them), and the exact geometry the reference measures it by
typedef struct {
	int numPlanes;
	double n[16][3], d[16];
	int numVerts;
	double v[64][3];
	int numEdges;
	int e[128][2];
} refBrush_t;

#define MAX_REF_BRUSHES	8
static refBrush_t ref_brushes[MAX_REF_BRUSHES];
static int num_ref_brushes, num_world_brushes;
static const char *brush_names[MAX_REF_BRUSHES];

static void rb_plane( refBrush_t *b, double x, double y, double z, double d ) {
	double l = sqrt( x * x + y * y + z * z );
	b->n[b->numPlanes][0] = x / l;
	b->n[b->numPlanes][1] = y / l;
	b->n[b->numPlanes][2] = z / l;
	b->d[b->numPlanes] = d;
	b->numPlanes++;
}

// the planes as the map stores them, in single precision
static void rb_round( refBrush_t *b ) {
	int i, j;
	for ( i = 0; i < b->numPlanes; i++ ) {
		for ( j = 0; j < 3; j++ ) {
			b->n[i][j] = (float)b->n[i][j];
		}
		b->d[i] = (float)b->d[i];
	}
}

// the corners (three planes meeting inside the rest) and the edges (two
// corners on two of the same planes, so along the boundary)
static void rb_geometry( refBrush_t *b ) {
	int i, j, k, s, a, c, shared;
	b->numVerts = b->numEdges = 0;
	for ( i = 0; i < b->numPlanes; i++ ) for ( j = i + 1; j < b->numPlanes; j++ ) for ( k = j + 1; k < b->numPlanes; k++ ) {
		const double *n1 = b->n[i], *n2 = b->n[j], *n3 = b->n[k];
		double c23[3], c31[3], c12[3], det, x[3];
		int ok = 1;
		c23[0] = n2[1] * n3[2] - n2[2] * n3[1]; c23[1] = n2[2] * n3[0] - n2[0] * n3[2]; c23[2] = n2[0] * n3[1] - n2[1] * n3[0];
		c31[0] = n3[1] * n1[2] - n3[2] * n1[1]; c31[1] = n3[2] * n1[0] - n3[0] * n1[2]; c31[2] = n3[0] * n1[1] - n3[1] * n1[0];
		c12[0] = n1[1] * n2[2] - n1[2] * n2[1]; c12[1] = n1[2] * n2[0] - n1[0] * n2[2]; c12[2] = n1[0] * n2[1] - n1[1] * n2[0];
		det = n1[0] * c23[0] + n1[1] * c23[1] + n1[2] * c23[2];
		if ( fabs( det ) < 1e-9 ) {
			continue;
		}
		for ( a = 0; a < 3; a++ ) {
			x[a] = ( b->d[i] * c23[a] + b->d[j] * c31[a] + b->d[k] * c12[a] ) / det;
		}
		for ( s = 0; s < b->numPlanes && ok; s++ ) {
			ok = b->n[s][0] * x[0] + b->n[s][1] * x[1] + b->n[s][2] * x[2] - b->d[s] < 1e-4;
		}
		for ( a = 0; a < b->numVerts && ok; a++ ) {
			ok = fabs( b->v[a][0] - x[0] ) + fabs( b->v[a][1] - x[1] ) + fabs( b->v[a][2] - x[2] ) > 1e-3;
		}
		if ( ok ) {
			memcpy( b->v[b->numVerts++], x, sizeof( x ) );
		}
	}
	for ( a = 0; a < b->numVerts; a++ ) for ( c = a + 1; c < b->numVerts; c++ ) {
		for ( shared = 0, s = 0; s < b->numPlanes; s++ ) {
			if ( fabs( b->n[s][0] * b->v[a][0] + b->n[s][1] * b->v[a][1] + b->n[s][2] * b->v[a][2] - b->d[s] ) < 1e-3
				&& fabs( b->n[s][0] * b->v[c][0] + b->n[s][1] * b->v[c][1] + b->n[s][2] * b->v[c][2] - b->d[s] ) < 1e-3 ) {
				shared++;
			}
		}
		// two planes, not the same plane twice (no brush here has those)
		if ( shared >= 2 ) {
			b->e[b->numEdges][0] = a;
			b->e[b->numEdges][1] = c;
			b->numEdges++;
		}
	}
}

static void rb_axial( refBrush_t *b, double x0, double y0, double z0, double x1, double y1, double z1 ) {
	b->numPlanes = 0;
	rb_plane( b, -1, 0, 0, -x0 );
	rb_plane( b, 1, 0, 0, x1 );
	rb_plane( b, 0, -1, 0, -y0 );
	rb_plane( b, 0, 1, 0, y1 );
	rb_plane( b, 0, 0, -1, -z0 );
	rb_plane( b, 0, 0, 1, z1 );
}

static void define_brushes( void ) {
	refBrush_t *b;
	const double s2 = sqrt( 2.0 ), cx = 400, cy = 0, half = 32;
	int i;

	// a floor of two brushes side by side: their seam must not catch a
	// capsule sliding over it
	b = &ref_brushes[num_ref_brushes]; brush_names[num_ref_brushes++] = "floor west";
	rb_axial( b, -200, -100, -64, 0, 100, 0 );
	b = &ref_brushes[num_ref_brushes]; brush_names[num_ref_brushes++] = "floor east";
	rb_axial( b, 0, -100, -64, 200, 100, 0 );
	// a pillar turned 45 degrees: its x and y planes are bevels, touching
	// only its edges
	b = &ref_brushes[num_ref_brushes]; brush_names[num_ref_brushes++] = "diamond pillar";
	rb_axial( b, cx - half * s2, cy - half * s2, 0, cx + half * s2, cy + half * s2, 128 );
	rb_plane( b, 1, 1, 0, half + ( cx + cy ) / s2 );
	rb_plane( b, -1, 1, 0, half + ( -cx + cy ) / s2 );
	rb_plane( b, 1, -1, 0, half + ( cx - cy ) / s2 );
	rb_plane( b, -1, -1, 0, half + ( -cx - cy ) / s2 );
	// a ramp rising to the east: its west and top planes are bevels
	b = &ref_brushes[num_ref_brushes]; brush_names[num_ref_brushes++] = "ramp";
	rb_axial( b, -400, -60, 0, -250, 60, 80 );
	rb_plane( b, -80, 0, 150, ( -80 * -400.0 ) / sqrt( 80 * 80 + 150 * 150.0 ) );
	// a pyramid: four sloping sides meeting at a point
	b = &ref_brushes[num_ref_brushes]; brush_names[num_ref_brushes++] = "pyramid";
	rb_axial( b, -40, 360, 0, 40, 440, 100 );
	rb_plane( b, 100, 0, 40, ( 100 * 40.0 ) / sqrt( 100 * 100 + 40 * 40.0 ) );
	rb_plane( b, -100, 0, 40, ( 100 * 40.0 ) / sqrt( 100 * 100 + 40 * 40.0 ) );
	rb_plane( b, 0, 100, 40, ( 100 * 440.0 ) / sqrt( 100 * 100 + 40 * 40.0 ) );
	rb_plane( b, 0, -100, 40, ( -100 * 360.0 ) / sqrt( 100 * 100 + 40 * 40.0 ) );
	num_world_brushes = num_ref_brushes;
	// an inline model: a box about its origin, traced turned
	b = &ref_brushes[num_ref_brushes]; brush_names[num_ref_brushes++] = "turned box";
	rb_axial( b, -24, -16, -20, 24, 16, 20 );
	for ( i = 0; i < num_ref_brushes; i++ ) {
		rb_round( &ref_brushes[i] );
		rb_geometry( &ref_brushes[i] );
	}
}

// a map of the brushes above: the world's in one leaf, the last as model 1
static void write_brush_map( const char *path ) {
	static byte buf[16384];
	dheader_t *h = (dheader_t *)buf;
	int ofs = sizeof( *h );
	const char ents[] = "{\n\"classname\" \"worldspawn\"\n}\n{\n\"classname\" \"func_static\"\n\"model\" \"*1\"\n}\n";
	dshader_t shader;
	dplane_t planes[1 + MAX_REF_BRUSHES * 16];
	dbrushside_t sides[MAX_REF_BRUSHES * 16];
	dbrush_t brushes[MAX_REF_BRUSHES];
	int leafbrushes[MAX_REF_BRUSHES];
	dnode_t node;
	dleaf_t leafs[2];
	dmodel_t models[2];
	int i, j, k, np = 0, ns = 0;

	memset( buf, 0, sizeof( buf ) );
	memset( planes, 0, sizeof( planes ) );
	h->ident = BSP_IDENT;
	h->version = BSP_VERSION;
	planes[np].normal[2] = 1;
	planes[np].dist = -8192;
	np++;
	for ( i = 0; i < num_ref_brushes; i++ ) {
		const refBrush_t *b = &ref_brushes[i];
		brushes[i].firstSide = ns;
		brushes[i].numSides = b->numPlanes;
		brushes[i].shaderNum = 0;
		for ( j = 0; j < b->numPlanes; j++ ) {
			for ( k = 0; k < 3; k++ ) {
				planes[np].normal[k] = (float)b->n[j][k];
			}
			planes[np].dist = (float)b->d[j];
			sides[ns].planeNum = np++;
			sides[ns].shaderNum = 0;
			ns++;
		}
		leafbrushes[i] = i;
	}

#define LUMP( n, data, len ) do { h->lumps[n].fileofs = ofs; h->lumps[n].filelen = (len); \
	memcpy( buf + ofs, (data), (len) ); ofs += ( (len) + 3 ) & ~3; } while ( 0 )

	LUMP( LUMP_ENTITIES, ents, sizeof( ents ) );
	memset( &shader, 0, sizeof( shader ) );
	strcpy( shader.shader, "solid" );
	shader.contentFlags = CONTENTS_SOLID;
	LUMP( LUMP_SHADERS, &shader, sizeof( shader ) );
	LUMP( LUMP_PLANES, planes, np * sizeof( planes[0] ) );
	memset( &node, 0, sizeof( node ) );
	node.children[0] = -1;
	node.children[1] = -2;
	LUMP( LUMP_NODES, &node, sizeof( node ) );
	memset( leafs, 0, sizeof( leafs ) );
	for ( i = 0; i < 2; i++ ) {
		leafs[i].cluster = -1;
	}
	leafs[0].firstLeafBrush = 0;
	leafs[0].numLeafBrushes = num_world_brushes;
	LUMP( LUMP_LEAFS, leafs, sizeof( leafs ) );
	LUMP( LUMP_LEAFBRUSHES, leafbrushes, num_world_brushes * sizeof( leafbrushes[0] ) );
	memset( models, 0, sizeof( models ) );
	for ( i = 0; i < 3; i++ ) {
		models[0].mins[i] = -4096;
		models[0].maxs[i] = 4096;
		models[1].mins[i] = -40;
		models[1].maxs[i] = 40;
	}
	models[0].numBrushes = num_world_brushes;
	models[1].firstBrush = num_world_brushes;
	models[1].numBrushes = num_ref_brushes - num_world_brushes;
	LUMP( LUMP_MODELS, models, sizeof( models ) );
	LUMP( LUMP_BRUSHES, brushes, num_ref_brushes * sizeof( brushes[0] ) );
	LUMP( LUMP_BRUSHSIDES, sides, ns * sizeof( sides[0] ) );
	for ( i = 0; i < HEADER_LUMPS; i++ ) {
		if ( !h->lumps[i].filelen ) {
			h->lumps[i].fileofs = ofs;
		}
	}
#undef LUMP
	write_file( path, buf, ofs );
}

/* the reference: the exact distance between a segment and a brush */

static double rb_dot( const double *a, const double *b ) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// the closest points of segments [p1, q1] and [p2, q2] (Ericson, Real-Time
// Collision Detection, 5.1.9): their distance
static double seg_seg( const double p1[3], const double q1[3], const double p2[3], const double q2[3] ) {
	double d1[3], d2[3], r[3], a, e, f, c, bb, denom, s, t, c1[3], c2[3];
	int i;
	for ( i = 0; i < 3; i++ ) {
		d1[i] = q1[i] - p1[i];
		d2[i] = q2[i] - p2[i];
		r[i] = p1[i] - p2[i];
	}
	a = rb_dot( d1, d1 );
	e = rb_dot( d2, d2 );
	f = rb_dot( d2, r );
	if ( a <= 1e-12 && e <= 1e-12 ) {
		s = t = 0;
	} else if ( a <= 1e-12 ) {
		s = 0;
		t = f / e;
		t = t < 0 ? 0 : t > 1 ? 1 : t;
	} else {
		c = rb_dot( d1, r );
		if ( e <= 1e-12 ) {
			t = 0;
			s = -c / a;
			s = s < 0 ? 0 : s > 1 ? 1 : s;
		} else {
			bb = rb_dot( d1, d2 );
			denom = a * e - bb * bb;
			s = denom > 1e-12 ? ( bb * f - c * e ) / denom : 0;
			s = s < 0 ? 0 : s > 1 ? 1 : s;
			t = ( bb * s + f ) / e;
			if ( t < 0 ) {
				t = 0;
				s = -c / a;
				s = s < 0 ? 0 : s > 1 ? 1 : s;
			} else if ( t > 1 ) {
				t = 1;
				s = ( bb - c ) / a;
				s = s < 0 ? 0 : s > 1 ? 1 : s;
			}
		}
	}
	for ( i = 0; i < 3; i++ ) {
		c1[i] = p1[i] + d1[i] * s;
		c2[i] = p2[i] + d2[i] * t;
		r[i] = c1[i] - c2[i];
	}
	return sqrt( rb_dot( r, r ) );
}

// how deep the point is inside the brush: least distance to a plane, < 0 outside
static double rb_depth( const refBrush_t *b, const double x[3] ) {
	double least = 1e30, g;
	int i;
	for ( i = 0; i < b->numPlanes; i++ ) {
		g = b->d[i] - rb_dot( b->n[i], x );
		if ( g < least ) {
			least = g;
		}
	}
	return least;
}

// the distance from the segment [p, q] to the brush, or minus how deep its
// deepest point is inside it
static double rb_distance( const refBrush_t *b, const double p[3], const double q[3] ) {
	double lo = 0, hi = 1, x[3], y[3], best = 1e30, d, depth;
	int n, i, j, k, inside, outside;
	const double *ends[2] = { p, q };

	// the deepest point of the segment (depth is concave along it), unless
	// both ends are in front of the same plane
	for ( outside = 0, i = 0; i < b->numPlanes && !outside; i++ ) {
		outside = rb_dot( b->n[i], p ) > b->d[i] && rb_dot( b->n[i], q ) > b->d[i];
	}
	for ( n = outside ? 100 : 0; n < 100; n++ ) {
		double m0 = lo + ( hi - lo ) / 3, m1 = hi - ( hi - lo ) / 3, x1[3];
		for ( i = 0; i < 3; i++ ) {
			x[i] = p[i] + ( q[i] - p[i] ) * m0;
			x1[i] = p[i] + ( q[i] - p[i] ) * m1;
		}
		if ( rb_depth( b, x ) < rb_depth( b, x1 ) ) {
			lo = m0;
		} else {
			hi = m1;
		}
	}
	for ( i = 0; i < 3; i++ ) {
		x[i] = p[i] + ( q[i] - p[i] ) * ( lo + hi ) * 0.5;
	}
	depth = outside ? -1 : rb_depth( b, x );
	if ( depth >= 0 ) {
		return -depth;
	}
	// outside: the ends against the faces, the segment against the edges and the corners
	for ( k = 0; k < 2; k++ ) {
		for ( i = 0; i < b->numPlanes; i++ ) {
			d = rb_dot( b->n[i], ends[k] ) - b->d[i];
			if ( d < 0 || d >= best ) {
				continue;
			}
			for ( j = 0; j < 3; j++ ) {
				y[j] = ends[k][j] - d * b->n[i][j];
			}
			for ( inside = 1, j = 0; j < b->numPlanes && inside; j++ ) {
				inside = j == i || rb_dot( b->n[j], y ) - b->d[j] < 1e-9;
			}
			if ( inside ) {
				best = d;
			}
		}
	}
	for ( i = 0; i < b->numEdges; i++ ) {
		d = seg_seg( p, q, b->v[b->e[i][0]], b->v[b->e[i][1]] );
		if ( d < best ) {
			best = d;
		}
	}
	for ( i = 0; i < b->numVerts; i++ ) {
		d = seg_seg( p, q, b->v[i], b->v[i] );
		if ( d < best ) {
			best = d;
		}
	}
	return best;
}

typedef struct {
	qboolean capsule;
	vec3_t mins, maxs;
	const char *name;
} brushMover_t;

static const brushMover_t brush_movers[] = {
	{ qtrue, { -15, -15, -24 }, { 15, 15, 32 }, "player capsule" },
	{ qtrue, { -6, -6, -6 }, { 6, 6, 6 }, "sphere" },
	{ qtrue, { -3, -5, -10 }, { 7, 1, 20 }, "offset capsule" },
	{ qtrue, { -20, -20, -5 }, { 20, 20, 5 }, "wide capsule" },
	{ qtrue, { -20, -6, -30 }, { 20, 6, 30 }, "flat capsule" },
};

// a capsule mover at pos as a segment in the brush's frame: the model turned
// by angles about origin (the world: no turn, at 0)
static double brush_separation( int bi, int mi, const double pos[3], const vec3_t origin, const vec3_t angles ) {
	const brushMover_t *m = &brush_movers[mi];
	double c[3], local[3], axis[3], p[3], q[3], r, a, hx, hy, hz;
	vec3_t f, rt, up;
	int i;

	hx = ( m->maxs[0] - m->mins[0] ) * 0.5;
	hy = ( m->maxs[1] - m->mins[1] ) * 0.5;
	hz = ( m->maxs[2] - m->mins[2] ) * 0.5;
	r = hx < hy ? hx : hy;
	r = r < hz ? r : hz;
	a = hz - r;
	for ( i = 0; i < 3; i++ ) {
		c[i] = pos[i] + ( m->mins[i] + m->maxs[i] ) * 0.5 - origin[i];
	}
	AngleVectors( angles, f, rt, up );
	// the model's frame: forward, left, up
	local[0] = f[0] * c[0] + f[1] * c[1] + f[2] * c[2];
	local[1] = -( rt[0] * c[0] + rt[1] * c[1] + rt[2] * c[2] );
	local[2] = up[0] * c[0] + up[1] * c[1] + up[2] * c[2];
	axis[0] = f[2] * a;
	axis[1] = -rt[2] * a;
	axis[2] = up[2] * a;
	for ( i = 0; i < 3; i++ ) {
		p[i] = local[i] - axis[i];
		q[i] = local[i] + axis[i];
	}
	return rb_distance( &ref_brushes[bi], p, q ) - r;
}

// the reference for one brush: the separation is convex along the path
static expect_t brush_reference_one( int bi, int mi, const vec3_t start, const vec3_t end, const vec3_t origin,
	const vec3_t angles ) {
	expect_t e;
	double p[3], lo = 0, hi = 1, tmin;
	int n;

	memset( &e, 0, sizeof( e ) );
	e.fraction = 1;
	lerp( p, start, end, 0 );
	e.first = e.closest = brush_separation( bi, mi, p, origin, angles );
	if ( e.first < 0 ) {
		e.startsolid = e.hits = qtrue;
		e.fraction = 0;
		return e;
	}
	for ( n = 0; n < 80; n++ ) {
		double m0 = lo + ( hi - lo ) / 3, m1 = hi - ( hi - lo ) / 3, s0, s1;
		lerp( p, start, end, m0 );
		s0 = brush_separation( bi, mi, p, origin, angles );
		lerp( p, start, end, m1 );
		s1 = brush_separation( bi, mi, p, origin, angles );
		if ( s0 < s1 ) {
			hi = m1;
		} else {
			lo = m0;
		}
	}
	tmin = ( lo + hi ) * 0.5;
	lerp( p, start, end, tmin );
	e.closest = brush_separation( bi, mi, p, origin, angles );
	if ( e.closest > e.first ) {
		e.closest = e.first;
	}
	if ( e.closest < 0 ) {
		e.hits = qtrue;
		lo = 0;
		hi = tmin;
		while ( hi - lo > 1e-9 ) {
			double mid = ( lo + hi ) * 0.5;
			lerp( p, start, end, mid );
			if ( brush_separation( bi, mi, p, origin, angles ) < 0 ) {
				hi = mid;
			} else {
				lo = mid;
			}
		}
		e.fraction = lo;
	}
	return e;
}

// against the world's brushes, or the inline model's
static expect_t brush_reference( qboolean model, int mi, const vec3_t start, const vec3_t end, const vec3_t origin,
	const vec3_t angles ) {
	expect_t all, e;
	int bi, from = model ? num_world_brushes : 0, to = model ? num_ref_brushes : num_world_brushes;

	memset( &all, 0, sizeof( all ) );
	all.fraction = 1;
	all.closest = all.first = 1e30;
	for ( bi = from; bi < to; bi++ ) {
		e = brush_reference_one( bi, mi, start, end, origin, angles );
		all.startsolid |= e.startsolid;
		if ( e.hits && ( !all.hits || e.fraction < all.fraction ) ) {
			all.fraction = e.fraction;
		}
		all.hits |= e.hits;
		all.closest = e.closest < all.closest ? e.closest : all.closest;
		all.first = e.first < all.first ? e.first : all.first;
	}
	return all;
}

static double brush_separation_all( qboolean model, int mi, const double pos[3], const vec3_t origin, const vec3_t angles ) {
	double best = 1e30, s;
	int bi, from = model ? num_world_brushes : 0, to = model ? num_ref_brushes : num_world_brushes;
	for ( bi = from; bi < to; bi++ ) {
		s = brush_separation( bi, mi, pos, origin, angles );
		best = s < best ? s : best;
	}
	return best;
}

static int brush_checks, brush_hits, brush_startsolids;

static void check_brush_trace( qboolean model, int mi, const vec3_t origin, const vec3_t angles,
	const vec3_t start, const vec3_t end, const char *what ) {
	const brushMover_t *m = &brush_movers[mi];
	const colProvider_t *col = Col_Provider();
	trace_t tr, viaCol, viaSv;
	expect_t e = brush_reference( model, mi, start, end, origin, angles );
	double at[3], gap;
	char label[256];

	Com_sprintf( label, sizeof( label ), "%s against the %s, %s (%.2f %.2f %.2f)->(%.2f %.2f %.2f) angles (%.1f %.1f %.1f)",
		m->name, model ? "turned model" : "world", what, start[0], start[1], start[2], end[0], end[1], end[2],
		angles[0], angles[1], angles[2] );
	checks++;
	brush_checks++;
	cur_target = cur_mover = -1;

	if ( model ) {
		CM_TransformedBoxTrace( &tr, start, end, m->mins, m->maxs, CM_InlineModel( 1 ), MASK_PLAYERSOLID,
			origin, angles, qtrue );
		col->TransformedBoxTrace( &viaCol, start, end, m->mins, m->maxs, col->InlineModel( 1 ), MASK_PLAYERSOLID,
			origin, angles, qtrue );
	} else {
		CM_BoxTrace( &tr, start, end, m->mins, m->maxs, 0, MASK_PLAYERSOLID, qtrue );
		col->BoxTrace( &viaCol, start, end, m->mins, m->maxs, 0, MASK_PLAYERSOLID, qtrue );
		SV_Trace( &viaSv, start, m->mins, m->maxs, end, ENTITYNUM_NONE, MASK_PLAYERSOLID, qtrue );
		if ( !same_trace( &tr, &viaSv ) ) {
			fail( "%s: SV_Trace differs from CM_*", label );
		}
	}
	if ( !same_trace( &tr, &viaCol ) ) {
		fail( "%s: the collision provider differs from CM_*", label );
	}

	if ( fabs( e.first ) < 0.01 ) {
		return;	// on the surface: either is fine
	}
	if ( e.startsolid ) {
		brush_startsolids++;
		// a brush that stops the trace at 0 ends the search of its leaf
		// before another finds that it starts inside, as in id's code
		if ( !tr.startsolid && tr.fraction > 0 ) {
			fail( "%s: starts %.3f inside, not startsolid (fraction %g)", label, -e.first, tr.fraction );
		}
		return;
	}
	if ( tr.startsolid ) {
		fail( "%s: starts %.4f clear, but startsolid", label, e.first );
		return;
	}
	if ( e.hits ) {
		brush_hits++;
	}
	if ( e.first <= EPSILON + 0.01 ) {
		return;	// within the epsilon: stops if it moves in, unless it runs along a face
	}
	if ( e.closest < EPSILON - 0.01 && tr.fraction >= 1 ) {
		fail( "%s: comes within %.4f of it (%s), but doesn't stop", label, e.closest, e.hits ? "touching it" : "a graze" );
		return;
	}
	if ( e.closest > EPSILON + 0.01 && tr.fraction < 1 ) {
		fail( "%s: stays %.4f clear, but stops at %.4f", label, e.closest, tr.fraction );
		return;
	}
	if ( tr.fraction >= 1 ) {
		return;
	}
	lerp( at, start, end, tr.fraction );
	gap = brush_separation_all( model, mi, at, origin, angles );
	if ( fabs( gap - EPSILON ) > 0.01 ) {
		fail( "%s: stops %.4f from it, not %g (fraction %.5f, first touch %.5f)", label, gap, EPSILON, tr.fraction,
			e.fraction );
	}
	if ( fabs( VectorLength( tr.plane.normal ) - 1 ) > 0.001 ) {
		fail( "%s: the plane's normal isn't a unit vector", label );
	} else {
		vec3_t dir;
		VectorSubtract( end, start, dir );
		if ( DotProduct( dir, tr.plane.normal ) > 0 ) {
			fail( "%s: the plane faces away from the trace (normal %.3f %.3f %.3f)", label,
				tr.plane.normal[0], tr.plane.normal[1], tr.plane.normal[2] );
		}
	}
	if ( tr.contents != CONTENTS_SOLID ) {
		fail( "%s: contents %#x, not CONTENTS_SOLID", label, tr.contents );
	}
}

static void brush_centre( int bi, vec3_t c ) {
	int i, j;
	VectorClear( c );
	for ( i = 0; i < ref_brushes[bi].numVerts; i++ ) {
		for ( j = 0; j < 3; j++ ) {
			c[j] += ref_brushes[bi].v[i][j] / ref_brushes[bi].numVerts;
		}
	}
}

// every capsule mover at every brush from every side, straight in, at
// random, and staying put; the inline model turned at random
static void check_brushes( void ) {
	vec3_t centre, start, end, d, aim, origin, angles;
	int bi, mi, i, j, x, y, z;

	for ( bi = 0; bi < num_ref_brushes; bi++ ) {
		const qboolean model = bi >= num_world_brushes;
		brush_centre( bi, centre );
		VectorClear( origin );
		VectorClear( angles );
		if ( model ) {
			VectorSet( origin, 30, -700, 40 );
			VectorAdd( centre, origin, centre );
		}
		for ( mi = 0; mi < (int)ARRAY_LEN( brush_movers ); mi++ ) {
			for ( x = -1; x <= 1; x++ ) for ( y = -1; y <= 1; y++ ) for ( z = -1; z <= 1; z++ ) {
				if ( !x && !y && !z ) {
					continue;
				}
				if ( model ) {
					for ( j = 0; j < 3; j++ ) {
						angles[j] = ( unit() * 2 - 1 ) * 180;
					}
				}
				VectorSet( d, x, y, z );
				VectorNormalize( d );
				VectorMA( centre, 150, d, start );
				VectorMA( centre, -150, d, end );
				check_brush_trace( model, mi, origin, angles, start, end, "straight in" );
				VectorMA( centre, 5, d, end );
				check_brush_trace( model, mi, origin, angles, start, end, "stopping inside" );
			}
			for ( i = 0; i < 300; i++ ) {
				if ( model ) {
					for ( j = 0; j < 3; j++ ) {
						angles[j] = ( unit() * 2 - 1 ) * 180;
					}
				}
				random_dir( d );
				VectorMA( centre, 110 + 40 * unit(), d, start );
				for ( j = 0; j < 3; j++ ) {
					aim[j] = centre[j] + ( unit() * 2 - 1 ) * 60;
				}
				VectorSubtract( aim, start, d );
				VectorMA( start, 1 + unit() * 1.5, d, end );
				check_brush_trace( model, mi, origin, angles, start, end, "random" );
			}
			for ( i = 0; i < 200; i++ ) {
				for ( j = 0; j < 3; j++ ) {
					start[j] = centre[j] + ( unit() * 2 - 1 ) * 70;
				}
				check_brush_trace( model, mi, origin, angles, start, start, "random position" );
			}
		}
	}
}

// a capsule resting just over the floor of two brushes slides across their seam
static void check_seam( void ) {
	int mi, k;
	for ( mi = 0; mi < (int)ARRAY_LEN( brush_movers ); mi++ ) {
		const brushMover_t *m = &brush_movers[mi];
		for ( k = 0; k < 3; k++ ) {
			const float h = -m->mins[2] + ( k == 2 ? 0.01f : 0.06f );
			vec3_t start, end;
			trace_t tr;
			VectorSet( start, -100, k == 1 ? -30 : 0, h );
			VectorSet( end, 100, k == 1 ? 30 : 0, h );
			checks++;
			CM_BoxTrace( &tr, start, end, m->mins, m->maxs, 0, MASK_PLAYERSOLID, qtrue );
			if ( tr.startsolid || tr.fraction < 1 ) {
				fail( "%s sliding %.2f over the floor's seam%s stops at %g (startsolid %i)", m->name, h + m->mins[2],
					k == 1 ? " at an angle" : "", tr.fraction, tr.startsolid );
			}
		}
	}
}

int __wrap_main( int argc, char **argv ) {
	char dir[MAX_OSPATH], path[MAX_OSPATH * 2], cmdline[MAX_OSPATH * 3];
	const char cfg[] = "// capsule_clip\n";
	int checksum, ti, mi;

	Q_strncpyz( dir, argc > 1 ? argv[1] : "/tmp/q3e-capsule-clip", sizeof( dir ) );
	mkdir( dir, 0755 );
	Com_sprintf( path, sizeof( path ), "%s/ciboot", dir );
	mkdir( path, 0755 );
	Com_sprintf( path, sizeof( path ), "%s/ciboot/maps", dir );
	mkdir( path, 0755 );
	Com_sprintf( path, sizeof( path ), "%s/ciboot/default.cfg", dir );
	write_file( path, cfg, sizeof( cfg ) - 1 );
	Com_sprintf( path, sizeof( path ), "%s/ciboot/maps/capsule.bsp", dir );
	write_map( path );

	Com_sprintf( cmdline, sizeof( cmdline ), "+set fs_basepath \"%s\" +set fs_homepath \"%s\" +set fs_basegame ciboot "
		"+set fs_apppath \"\" +set net_enabled 0 +set ttycon 0 +set dedicated 1 +set sv_pure 0", dir, dir );
	Com_Init( cmdline );

	CM_LoadMap( "maps/capsule.bsp", qfalse, &checksum );
	memset( gents, 0, sizeof( gents ) );
	sv.gentities = gents;
	sv.gentitySize = sizeof( gents[0] );
	sv.num_entities = TARGET_NUM + 1;
	SV_ClearWorld();

	check_handles();
	for ( ti = 0; ti < (int)ARRAY_LEN( targets ); ti++ ) {
		check_target( ti );
	}

	// capsules against brushes, in a map of their own (#242)
	define_brushes();
	Com_sprintf( path, sizeof( path ), "%s/ciboot/maps/capsule_brushes.bsp", dir );
	write_brush_map( path );
	CM_LoadMap( "maps/capsule_brushes.bsp", qfalse, &checksum );
	SV_ClearWorld();
	check_seam();
	check_brushes();

	for ( ti = 0; ti < (int)ARRAY_LEN( targets ); ti++ ) {
		printf( "against %s:", target_names[ti] );
		for ( mi = 0; mi < (int)ARRAY_LEN( movers ); mi++ ) {
			printf( "  %s: %i hits, %i startsolid, %i failed;", mover_names[mi], hit_count[ti][mi],
				startsolid_count[ti][mi], pair_failures[ti][mi] );
		}
		printf( "\n" );
	}
	printf( "against brushes: %i traces, %i hits, %i startsolid\n", brush_checks, brush_hits, brush_startsolids );
	if ( failures ) {
		printf( "FAIL: %i of %i checks (first 40 above)\n", failures, checks );
		return 1;
	}
	printf( "PASS: %i checks of traces and contents against temporary capsules and boxes\n", checks );
	return 0;
}
