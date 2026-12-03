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

static int failures, checks;
static int cur_target = -1, cur_mover = -1, pair_failures[9][7];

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
// bounds' centre, the radius the smaller of the x and z half sizes
typedef struct {
	double c[3], a, r;	// centre, half the segment's length, radius
} capsule_t;

static capsule_t to_capsule( const shape_t *s, const double at[3] ) {
	capsule_t k;
	double hx = ( s->maxs[0] - s->mins[0] ) * 0.5, hz = ( s->maxs[2] - s->mins[2] ) * 0.5;
	int i;
	for ( i = 0; i < 3; i++ ) {
		k.c[i] = at[i] + ( s->mins[i] + s->maxs[i] ) * 0.5;
	}
	k.r = hx < hz ? hx : hz;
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

static const shape_t targets[] = {
	{ qtrue,  { -15, -15, -24 }, { 15, 15, 32 } },	// a player's bounds, as a capsule
	{ qtrue,  { -10, -10, -10 }, { 10, 10, 10 } },	// a sphere
	{ qtrue,  { -20, -20, 0 }, { 20, 20, 30 } },	// short: no straight part
	{ qtrue,  { -4, -6, -2 }, { 6, 2, 12 } },		// off its origin
	{ qtrue,  { -30, -30, -8 }, { 30, 30, 8 } },	// wide: the radius from z
	{ qfalse, { -15, -15, -24 }, { 15, 15, 32 } },	// the same bounds as a box
	{ qfalse, { -4, -4, -4 }, { 4, 4, 4 } },		// a small cube, narrower than the capsules
	{ qfalse, { -40, -10, -2 }, { 24, 30, 6 } },	// a flat plank off its origin
	{ qfalse, { -2, -3, -30 }, { 2, 3, 40 } },		// a thin post
};
static const char *target_names[] = { "player capsule", "sphere capsule", "squat capsule", "offset capsule",
	"wide capsule", "player box", "small cube", "plank", "post" };

static const shape_t movers[] = {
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

// how far a capsule reaches outside its bounds in y: its radius comes from x
// and z only
static double y_overhang( const shape_t *s ) {
	double hx = ( s->maxs[0] - s->mins[0] ) * 0.5, hy = ( s->maxs[1] - s->mins[1] ) * 0.5;
	double hz = ( s->maxs[2] - s->mins[2] ) * 0.5, r = hx < hz ? hx : hz;
	return s->capsule && r > hy ? r - hy : 0;
}

static int same_trace( const trace_t *a, const trace_t *b ) {
	return a->allsolid == b->allsolid && a->startsolid == b->startsolid && a->fraction == b->fraction
		&& VectorCompare( a->endpos, b->endpos ) && VectorCompare( a->plane.normal, b->plane.normal )
		&& a->plane.dist == b->plane.dist && a->contents == b->contents && a->surfaceFlags == b->surfaceFlags;
}

static int hit_count[9][7], startsolid_count[9][7];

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
	// the entity from the two shapes' bounds, each grown by 1; a capsule
	// wider in x than in y reaches outside its bounds in y, and when the two
	// overhangs add up to more than that, less the epsilon a graze stops
	// within, the server can miss it (#241).
	SV_Trace( &viaSv, start, m->mins, m->maxs, end, ENTITYNUM_NONE, CONTENTS_BODY, m->capsule );
	if ( y_overhang( m ) + y_overhang( t ) > 2 - EPSILON ) {
		// left out
	} else if ( viaSv.fraction != tr.fraction || viaSv.startsolid != tr.startsolid || viaSv.allsolid != tr.allsolid ) {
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

	for ( ti = 0; ti < (int)ARRAY_LEN( targets ); ti++ ) {
		printf( "against %s:", target_names[ti] );
		for ( mi = 0; mi < (int)ARRAY_LEN( movers ); mi++ ) {
			printf( "  %s: %i hits, %i startsolid, %i failed;", mover_names[mi], hit_count[ti][mi],
				startsolid_count[ti][mi], pair_failures[ti][mi] );
		}
		printf( "\n" );
	}
	if ( failures ) {
		printf( "FAIL: %i of %i checks (first 40 above)\n", failures, checks );
		return 1;
	}
	printf( "PASS: %i checks of traces and contents against temporary capsules and boxes\n", checks );
	return 0;
}
