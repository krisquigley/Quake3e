/*
===========================================================================
trap_PhysicsBatch_KQ: runs a module's buffer of physics commands
(code/physics/phys_batch.h) against that module's own Jolt world
(code/physics/phys_public.h).

One world per module (game, cgame), created on first use and destroyed in
VM_Free, so the next module starts clean. Saved states for rollback stay in
engine memory, in PB_MAX_SAVE_SLOTS slots per module.

Built only with USE_JOLT; without it the extension is not advertised and
the call stops the module with an error.
===========================================================================
*/

#include "vm_local.h"

#ifdef USE_JOLT

#include "../physics/phys_public.h"
#include "../physics/phys_batch.h"
#include "col_public.h"

/* the wire values must match the C API */
typedef char pb_check_shape[ ( PB_SHAPE_CONVEX_HULL == PHYS_SHAPE_CONVEX_HULL && PB_SHAPE_CAPSULE == PHYS_SHAPE_CAPSULE
	&& PB_SHAPE_BOX == PHYS_SHAPE_BOX && PB_SHAPE_SPHERE == PHYS_SHAPE_SPHERE ) ? 1 : -1 ];
typedef char pb_check_motion[ ( PB_MOTION_STATIC == PHYS_MOTION_STATIC && PB_MOTION_KINEMATIC == PHYS_MOTION_KINEMATIC
	&& PB_MOTION_DYNAMIC == PHYS_MOTION_DYNAMIC ) ? 1 : -1 ];
typedef char pb_check_group[ ( PB_GROUP_WORLD == PHYS_GROUP_WORLD && PB_MASK_ALL == PHYS_MASK_ALL
	&& PB_INVALID_BODY == (int)PHYS_INVALID_BODY ) ? 1 : -1 ];

#define PB_MAX_GET_STATES	4096
#define PB_MAX_CONTACTS		1024
#define PB_MAX_BODIES		8192
#define PB_SLOT_BUDGET		( 32 * 1024 * 1024 )	/* bytes of saved states per module */

typedef struct {
	physWorld_t		*world;
	byte			*slots[ PB_MAX_SAVE_SLOTS ];
	int				slotSize[ PB_MAX_SAVE_SLOTS ];		/* bytes saved */
	int				slotAlloc[ PB_MAX_SAVE_SLOTS ];		/* bytes allocated */
	int				slotTotal;							/* sum of slotAlloc */
	int				mapBrushes;							/* brushes added to this world by PB_ADD_MAP_MODEL and PB_ADD_MAP_GEOMETRY */
	int				mapPieces;							/* curve pieces added by PB_ADD_MAP_GEOMETRY */
	pbMapMaterial_t	materials[ PB_MAX_MAP_MATERIALS ];	/* PB_SET_MAP_MATERIALS */
	int				numMaterials;
} pbModule_t;

static pbModule_t	pb_modules[ VM_COUNT ];
static qboolean		pb_initialised;


static void PB_Print( const char *msg ) {
	Com_Printf( "%s", msg );
}


static void PB_FreeModule( pbModule_t *m ) {
	int i;

	if ( m->world ) {
		Phys_DestroyWorld( m->world );
	}
	for ( i = 0; i < PB_MAX_SAVE_SLOTS; i++ ) {
		if ( m->slots[i] ) {
			Z_Free( m->slots[i] );
		}
	}
	Com_Memset( m, 0, sizeof( *m ) );
}


static physWorld_t *PB_World( pbModule_t *m ) {
	if ( !pb_initialised ) {
		Phys_Init( PB_Print );
		pb_initialised = qtrue;
	}
	if ( !m->world ) {
		m->world = Phys_CreateWorld( NULL );
	}
	return m->world;
}


/*
A module address as a pointer, bounds-checked for QVMs. Native modules
pass real pointers.
*/
static byte *PB_Ptr( const vm_t *vm, intptr_t addr, int length ) {
	if ( length < 0 ) {
		Com_Error( ERR_DROP, "trap_PhysicsBatch_KQ: negative length" );
	}
	if ( vm->entryPoint ) {
		return (byte *)addr;
	}
	VM_CheckBounds( vm, (unsigned int)addr, (unsigned int)length );
	return (byte *)vm->dataBase + (unsigned int)addr;
}


static void PB_BadCommand( const char *what, int op, int size ) {
	Com_Error( ERR_DROP, "trap_PhysicsBatch_KQ: %s (op %i, size %i)", what, op, size );
}


static void PB_CheckSize( const pbHeader_t *hdr, int expected ) {
	if ( hdr->size != expected ) {
		PB_BadCommand( "wrong size for this op", hdr->op, hdr->size );
	}
}


static physBody_t PB_AddBody( physWorld_t *world, const byte *cmd, const pbHeader_t *hdr ) {
	static float points[ PB_MAX_HULL_POINTS * 3 ];
	pbAddBody_t c;
	physBodyDesc_t d;

	if ( hdr->size < (int)sizeof( c ) ) {
		PB_BadCommand( "wrong size for this op", hdr->op, hdr->size );
	}
	Com_Memcpy( &c, cmd, sizeof( c ) );
	if ( c.numPoints < 0 || c.numPoints > PB_MAX_HULL_POINTS
		|| hdr->size != (int)sizeof( c ) + c.numPoints * 3 * (int)sizeof( float ) ) {
		PB_BadCommand( "bad hull point count", hdr->op, hdr->size );
	}

	Com_Memset( &d, 0, sizeof( d ) );
	d.shape = (physShapeType_t)c.shape;
	d.motion = (physMotionType_t)c.motion;
	d.radius = c.radius;
	d.halfHeight = c.halfHeight;
	VectorCopy( c.halfExtents, d.halfExtents );
	VectorCopy( c.origin, d.origin );
	Vector4Copy( c.quat, d.quat );
	VectorCopy( c.linearVelocity, d.linearVelocity );
	VectorCopy( c.angularVelocity, d.angularVelocity );
	d.mass = c.mass;
	d.friction = c.friction;
	d.restitution = c.restitution;
	d.linearDamping = c.linearDamping;
	d.angularDamping = c.angularDamping;
	d.gravityFactor = c.gravityFactor;
	d.allowSleeping = c.allowSleeping;
	d.isSensor = c.isSensor;
	d.group = (unsigned int)c.group;
	d.mask = (unsigned int)c.mask;
	d.userData = (unsigned int)c.userData;
	if ( c.numPoints > 0 ) {
		Com_Memcpy( points, cmd + sizeof( c ), c.numPoints * 3 * sizeof( float ) );
		d.points = points;
		d.numPoints = c.numPoints;
	}

	/* an unknown shape or motion type is refused by the wrapper, not an error */
	if ( c.shape < PB_SHAPE_SPHERE || c.shape > PB_SHAPE_CONVEX_HULL
		|| c.motion < PB_MOTION_STATIC || c.motion > PB_MOTION_DYNAMIC ) {
		return PHYS_INVALID_BODY;
	}

	if ( c.index >= 0 ) {
		return Phys_AddBodyAt( world, &d, c.index );
	}
	return Phys_AddBody( world, &d );
}


static int PB_SaveSlot( pbModule_t *m, int slot ) {
	int size;

	size = -Phys_SaveState( m->world, NULL, 0 );
	if ( size <= 0 ) {
		return 0;
	}
	if ( m->slotAlloc[slot] < size ) {
		/* refuse rather than let a module take unbounded engine memory */
		if ( m->slotTotal - m->slotAlloc[slot] + size > PB_SLOT_BUDGET ) {
			m->slotSize[slot] = 0;
			return 0;
		}
		if ( m->slots[slot] ) {
			Z_Free( m->slots[slot] );
		}
		m->slotTotal += size - m->slotAlloc[slot];
		m->slots[slot] = Z_Malloc( size );
		m->slotAlloc[slot] = size;
	}
	m->slotSize[slot] = Phys_SaveState( m->world, m->slots[slot], m->slotAlloc[slot] );
	return m->slotSize[slot] > 0 ? m->slotSize[slot] : 0;
}


/*
A map model's solids (BSP brushes), and for PB_ADD_MAP_GEOMETRY its curved
surfaces as slabs, as one compound body, read through the collision
provider (col_public.h). The BSP provider gives brush corners from the
collision map in double precision, and a curve piece's from the winding
the collision map's own bevels are built from; both with no fused
multiply-add, so every machine builds the same shape.
*/
#define PB_MAX_BRUSH_VERTS		1024	// stock and Team Arena maps reach 108
#define PB_CURVE_THICKNESS		8.0f
#define PB_MIN_CURVE_THICKNESS	1.0f
#define PB_MAX_CURVE_THICKNESS	64.0f

typedef struct {
	int		model, motion, contents, parts;
	float	curveThickness;
	float	origin[3];
	float	friction, restitution;
	int		group, mask, userData, index;
	qboolean	useMaterials;		// the module's PB_SET_MAP_MATERIALS table
} pbMapRequest_t;

typedef struct {
	int		body;
	int		numBrushes, numCurves, numPieces, numSkipped;
} pbMapResult_t;

// how many curve pieces the whole map has, for the per-world budget
static int PB_MapCurvePieces( const colProvider_t *col ) {
	int model, total = 0;
	for ( model = 0; model < col->NumInlineModels(); model++ ) {
		int n = col->ModelCurves( model, -1, NULL, 0 ), *curves, i;
		if ( n <= 0 ) {
			continue;
		}
		curves = Z_Malloc( n * sizeof( int ) );
		col->ModelCurves( model, -1, curves, n );
		for ( i = 0; i < n; i++ ) {
			total += col->CurvePieces( curves[i] );
		}
		Z_Free( curves );
	}
	return total;
}

/*
The corners of every hull in order, brushes then curve pieces. With points
NULL it fills counts (a hull with too many corners gets 0, which
Phys_AddCompound skips and counts); otherwise it copies the corners of the
hulls counts says to use. Returns the number of corners.
*/
static int PB_GatherHulls( const colProvider_t *col, const pbMapRequest_t *c,
		const int *brushes, int numBrushes, const int *curves, int numCurves, int *counts, float *points ) {
	static vec3_t verts[ PB_MAX_BRUSH_VERTS ];
	int i, j, n, h = 0, total = 0;

	for ( i = 0; i < numBrushes + numCurves; i++ ) {
		const int pieces = i < numBrushes ? 1 : col->CurvePieces( curves[ i - numBrushes ] );
		for ( j = 0; j < pieces; j++, h++ ) {
			if ( points && !counts[h] ) {
				continue;
			}
			if ( i < numBrushes ) {
				n = col->SolidVertices( brushes[i], verts, PB_MAX_BRUSH_VERTS );
			} else {
				n = col->CurvePieceVertices( curves[ i - numBrushes ], j, c->curveThickness, verts, PB_MAX_BRUSH_VERTS );
			}
			if ( n < 0 ) {
				n = 0;	// too many corners: skipped, and counted as skipped
			}
			if ( points ) {
				Com_Memcpy( points + total * 3, verts, n * sizeof( vec3_t ) );
			} else {
				counts[h] = n;
			}
			total += n;
		}
	}
	return total;
}

/*
A shader pattern against a shader name, case ignored: '*' matches any run
of characters (backtracking to the last '*'), everything else itself.
*/
static qboolean PB_PatternMatch( const char *pattern, const char *name ) {
	const char *starP = NULL, *starN = NULL;

	while ( *name ) {
		if ( *pattern == '*' ) {
			starP = ++pattern;
			starN = name;
		} else if ( *pattern && locase[ (byte)*pattern ] == locase[ (byte)*name ] ) {
			pattern++;
			name++;
		} else if ( starP ) {
			pattern = starP;
			name = ++starN;
		} else {
			return qfalse;
		}
	}
	while ( *pattern == '*' ) {
		pattern++;
	}
	return *pattern ? qfalse : qtrue;
}

/*
The table decides how map geometry added with it simulates, but is not in
the bodies' saved state, so it goes into the world's layout key: peers
whose tables differ get different state hashes, and refuse each other's
saved states, instead of silently simulating differently. The table as
used: after PB_SET_MAP_MATERIALS has clamped it. Every table set since
PB_RESET_WORLD counts, as bodies keep the materials they were added with;
an empty one adds nothing, so a world that never had a table hashes as it
did before tables.
*/
static void PB_HashMaterials( const pbModule_t *m, physWorld_t *world ) {
	physSurfaceRule_t rules[ PB_MAX_MAP_MATERIALS ];
	int i;
	for ( i = 0; i < m->numMaterials; i++ ) {
		rules[i].pattern = m->materials[i].shader;
		rules[i].surfaceFlags = (unsigned int)m->materials[i].surfaceFlags;
		rules[i].friction = m->materials[i].friction;
		rules[i].restitution = m->materials[i].restitution;
	}
	Phys_AddLayoutKey( world, Phys_HashSurfaceRules( rules, m->numMaterials ) );
}

// the first of the module's materials a surface matches; -1 for none
static int PB_SurfaceMaterial( const pbModule_t *m, const colSurface_t *s ) {
	int i;
	for ( i = 0; i < m->numMaterials; i++ ) {
		const pbMapMaterial_t *mat = &m->materials[i];
		if ( ( s->surfaceFlags & mat->surfaceFlags ) != mat->surfaceFlags ) {
			continue;
		}
		if ( !mat->shader[0] || PB_PatternMatch( mat->shader, s->shader ) ) {
			return i;
		}
	}
	return -1;
}

static int PB_CurvePiecesOf( const colProvider_t *col, const int *curves, int numCurves ) {
	int i, n = 0;
	for ( i = 0; i < numCurves; i++ ) {
		n += col->CurvePieces( curves[i] );
	}
	return n;
}

// each hull's material, in PB_GatherHulls' order: brushes, then each curve's pieces
static void PB_HullMaterials( const pbModule_t *m, const colProvider_t *col,
		const int *brushes, int numBrushes, const int *curves, int numCurves, int *hullMaterials ) {
	colSurface_t s;
	int i, j, h = 0, mat;
	const int numHulls = numBrushes + PB_CurvePiecesOf( col, curves, numCurves );

	for ( i = 0; i < numBrushes; i++ ) {
		Com_Memset( &s, 0, sizeof( s ) );
		hullMaterials[h++] = col->SolidSurface( brushes[i], &s ) ? PB_SurfaceMaterial( m, &s ) : -1;
	}
	for ( i = 0; i < numCurves; i++ ) {
		const int pieces = col->CurvePieces( curves[i] );
		Com_Memset( &s, 0, sizeof( s ) );
		mat = col->CurveSurface( curves[i], &s ) ? PB_SurfaceMaterial( m, &s ) : -1;
		for ( j = 0; j < pieces; j++ ) {
			hullMaterials[h++] = mat;
		}
	}
	if ( h != numHulls ) {
		Com_Error( ERR_DROP, "PB_HullMaterials: %i hulls, expected %i", h, numHulls );
	}
}

static void PB_AddMapHulls( pbModule_t *m, physWorld_t *world, const pbMapRequest_t *c, pbMapResult_t *r ) {
	const colProvider_t *col = Col_Provider();
	physBodyDesc_t d;
	int *brushes = NULL, *curves = NULL, *counts, *hullMaterials = NULL;
	physMaterial_t materials[ PB_MAX_MAP_MATERIALS ];
	float *points;
	int i, total, numHulls;

	Com_Memset( r, 0, sizeof( *r ) );
	r->body = PB_INVALID_BODY;

	if ( c->model < 0 || c->model >= col->NumInlineModels() ) {
		return;
	}
	if ( c->parts & PB_MAP_BRUSHES ) {
		r->numBrushes = col->ModelSolids( c->model, c->contents, NULL, 0 );
	}
	if ( c->parts & PB_MAP_CURVES ) {
		r->numCurves = col->ModelCurves( c->model, c->contents, NULL, 0 );
	}
	if ( r->numBrushes > 0 ) {
		brushes = Z_Malloc( r->numBrushes * sizeof( int ) );
		col->ModelSolids( c->model, c->contents, brushes, r->numBrushes );
	} else {
		r->numBrushes = 0;
	}
	if ( r->numCurves > 0 ) {
		curves = Z_Malloc( r->numCurves * sizeof( int ) );
		col->ModelCurves( c->model, c->contents, curves, r->numCurves );
		for ( i = 0; i < r->numCurves; i++ ) {
			r->numPieces += col->CurvePieces( curves[i] );
		}
	} else {
		r->numCurves = 0;
	}
	numHulls = r->numBrushes + r->numPieces;
	if ( numHulls <= 0 ) {
		goto done;
	}

	// each add builds new shapes: allow the whole map's brushes, and its curve
	// pieces, about twice per world, so a module can't take unbounded memory
	// by adding them in a loop
	if ( m->mapBrushes + r->numBrushes > 2 * col->NumSolids() + 64 ||
		( r->numPieces && m->mapPieces + r->numPieces > 2 * PB_MapCurvePieces( col ) + 64 ) ) {
		Com_DPrintf( "%s: map geometry budget for this world used up\n",
			( c->parts & PB_MAP_CURVES ) ? "PB_ADD_MAP_GEOMETRY" : "PB_ADD_MAP_MODEL" );
		goto done;
	}
	m->mapBrushes += r->numBrushes;
	m->mapPieces += r->numPieces;

	// count the corners, then fill them in
	counts = Z_Malloc( numHulls * sizeof( int ) );
	total = PB_GatherHulls( col, c, brushes, r->numBrushes, curves, r->numCurves, counts, NULL );
	points = Z_Malloc( ( total ? total : 1 ) * 3 * sizeof( float ) );
	PB_GatherHulls( col, c, brushes, r->numBrushes, curves, r->numCurves, counts, points );

	Com_Memset( &d, 0, sizeof( d ) );
	d.motion = c->motion == PB_MOTION_KINEMATIC ? PHYS_MOTION_KINEMATIC : PHYS_MOTION_STATIC;
	VectorCopy( c->origin, d.origin );
	d.friction = c->friction;
	d.restitution = c->restitution;
	d.group = (unsigned int)c->group;
	d.mask = (unsigned int)c->mask;
	d.userData = (unsigned int)c->userData;

	if ( c->useMaterials && m->numMaterials > 0 ) {
		hullMaterials = Z_Malloc( numHulls * sizeof( int ) );
		PB_HullMaterials( m, col, brushes, r->numBrushes, curves, r->numCurves, hullMaterials );
		for ( i = 0; i < m->numMaterials; i++ ) {
			materials[i].friction = m->materials[i].friction;
			materials[i].restitution = m->materials[i].restitution;
		}
	}

	r->body = (int)Phys_AddCompoundMaterials( world, &d, c->index, points, counts, numHulls,
		materials, hullMaterials ? m->numMaterials : 0, hullMaterials, &r->numSkipped );

	if ( hullMaterials ) {
		Z_Free( hullMaterials );
	}
	Z_Free( points );
	Z_Free( counts );
done:
	if ( brushes ) {
		Z_Free( brushes );
	}
	if ( curves ) {
		Z_Free( curves );
	}
}

static void PB_AddMapModel( pbModule_t *m, physWorld_t *world, const pbAddMapModel_t *c, pbMapModelResult_t *r ) {
	pbMapRequest_t q;
	pbMapResult_t mr;

	Com_Memset( &q, 0, sizeof( q ) );
	q.index = c->index;
	q.model = c->model;
	q.motion = c->motion;
	q.contents = c->contents ? c->contents : CONTENTS_SOLID;
	q.parts = PB_MAP_BRUSHES;
	VectorCopy( c->origin, q.origin );
	q.friction = c->friction;
	q.restitution = c->restitution;
	q.group = c->group;
	q.mask = c->mask;
	q.userData = c->userData;
	PB_AddMapHulls( m, world, &q, &mr );
	r->body = mr.body;
	r->numBrushes = mr.numBrushes;
	r->numSkipped = mr.numSkipped;
}

static void PB_AddMapGeometry( pbModule_t *m, physWorld_t *world, const pbAddMapGeometry_t *c, pbMapGeometryResult_t *r ) {
	pbMapRequest_t q;
	pbMapResult_t mr;

	Com_Memset( &q, 0, sizeof( q ) );
	q.index = c->index;
	q.model = c->model;
	q.motion = c->motion;
	q.contents = c->contents ? c->contents : CONTENTS_SOLID;
	q.parts = c->parts ? ( c->parts & ( PB_MAP_BRUSHES | PB_MAP_CURVES ) ) : PB_MAP_BRUSHES | PB_MAP_CURVES;
	q.curveThickness = c->curveThickness > 0.0f ? c->curveThickness : PB_CURVE_THICKNESS;
	if ( q.curveThickness > PB_MAX_CURVE_THICKNESS ) {	// NaN took the default above
		q.curveThickness = PB_MAX_CURVE_THICKNESS;
	} else if ( q.curveThickness < PB_MIN_CURVE_THICKNESS ) {
		q.curveThickness = PB_MIN_CURVE_THICKNESS;	// thinner slabs have no volume to Jolt
	}
	VectorCopy( c->origin, q.origin );
	q.friction = c->friction;
	q.restitution = c->restitution;
	q.group = c->group;
	q.mask = c->mask;
	q.userData = c->userData;
	q.useMaterials = qtrue;
	PB_AddMapHulls( m, world, &q, &mr );
	r->body = mr.body;
	r->numBrushes = mr.numBrushes;
	r->numCurves = mr.numCurves;
	r->numPieces = mr.numPieces;
	r->numSkipped = mr.numSkipped;
}


static void PB_WriteResult( byte *out, int op, int size, int value ) {
	pbResult_t r;

	r.hdr.op = op;
	r.hdr.size = size;
	r.value = value;
	Com_Memcpy( out, &r, sizeof( r ) );
}


/*
====================
PhysVM_Batch

Runs the commands in order and returns how many ran. Stops early, without
running the command, when its result would not fit.
====================
*/
intptr_t PhysVM_Batch( vm_t *vm, intptr_t cmdAddr, int cmdBytes, intptr_t resultAddr, int resultBytes ) {
	pbModule_t *m;
	physWorld_t *world;
	const byte *cmds;
	byte *results;
	int pos, rpos, count;

	if ( (unsigned)vm->index >= VM_COUNT ) {
		Com_Error( ERR_DROP, "trap_PhysicsBatch_KQ: bad module" );
	}
	if ( cmdBytes < 0 || resultBytes < 0 ) {
		Com_Error( ERR_DROP, "trap_PhysicsBatch_KQ: negative length" );
	}

	cmds = PB_Ptr( vm, cmdAddr, cmdBytes );
	results = PB_Ptr( vm, resultAddr, resultBytes );
	m = &pb_modules[ vm->index ];
	world = PB_World( m );

	pos = rpos = count = 0;
	while ( pos < cmdBytes ) {
		const byte *cmd = cmds + pos;
		pbHeader_t hdr;
		int need = sizeof( pbResult_t );
		int numContacts = 0;
		int numStates = 0;

		if ( cmdBytes - pos < (int)sizeof( hdr ) ) {
			PB_BadCommand( "truncated command", 0, cmdBytes - pos );
		}
		Com_Memcpy( &hdr, cmd, sizeof( hdr ) );
		if ( hdr.size < (int)sizeof( hdr ) || ( hdr.size & 3 ) || hdr.size > cmdBytes - pos ) {
			PB_BadCommand( "bad command size", hdr.op, hdr.size );
		}

		/* how much room the result needs */
		switch ( hdr.op ) {
		case PB_GET_STATES: {
			pbGetStates_t c;
			if ( hdr.size < (int)sizeof( c ) ) {
				PB_BadCommand( "wrong size for this op", hdr.op, hdr.size );
			}
			Com_Memcpy( &c, cmd, sizeof( c ) );
			if ( c.numBodies < 0 || c.numBodies > PB_MAX_GET_STATES
				|| hdr.size != (int)sizeof( c ) + c.numBodies * (int)sizeof( int ) ) {
				PB_BadCommand( "bad body count", hdr.op, hdr.size );
			}
			numStates = c.numBodies;
			need = sizeof( pbStatesResult_t ) + numStates * sizeof( pbBodyState_t );
			break;
		}
		case PB_GET_CONTACTS: {
			pbGetContacts_t c;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			numContacts = Phys_NumContacts( world );
			if ( numContacts > c.maxContacts ) {
				numContacts = c.maxContacts;
			}
			if ( numContacts < 0 ) {
				numContacts = 0;
			}
			if ( numContacts > PB_MAX_CONTACTS ) {
				numContacts = PB_MAX_CONTACTS;
			}
			need = sizeof( pbContactsResult_t ) + numContacts * sizeof( pbContact_t );
			break;
		}
		case PB_CAST_RAY:
			need = sizeof( pbRayResult_t );
			break;
		case PB_HASH_STATE:
			need = sizeof( pbHashResult_t );
			break;
		case PB_ADD_MAP_MODEL:
			need = sizeof( pbMapModelResult_t );
			break;
		case PB_ADD_MAP_GEOMETRY:
			need = sizeof( pbMapGeometryResult_t );
			break;
		default:
			break;
		}
		if ( resultBytes - rpos < need ) {
			break;
		}

		switch ( hdr.op ) {
		case PB_RESET_WORLD: {
			pbResetWorld_t c;
			physWorldDesc_t d;
			int i;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Com_Memset( &d, 0, sizeof( d ) );
			d.maxBodies = c.maxBodies;
			d.maxContacts = c.maxContacts;
			d.unitsPerMeter = c.unitsPerMeter;
			VectorCopy( c.gravity, d.gravity );
			if ( d.maxBodies > PB_MAX_BODIES ) {
				d.maxBodies = PB_MAX_BODIES;
			}
			if ( d.maxContacts > PB_MAX_CONTACTS ) {
				d.maxContacts = PB_MAX_CONTACTS;
			}
			Phys_DestroyWorld( m->world );
			m->world = world = Phys_CreateWorld( &d );
			for ( i = 0; i < PB_MAX_SAVE_SLOTS; i++ ) {
				m->slotSize[i] = 0;
			}
			m->mapBrushes = 0;
			m->mapPieces = 0;
			m->numMaterials = 0;
			PB_WriteResult( results + rpos, hdr.op, need, 1 );
			break;
		}

		case PB_ADD_BODY:
			PB_WriteResult( results + rpos, hdr.op, need, (int)PB_AddBody( world, cmd, &hdr ) );
			break;

		case PB_REMOVE_BODY: {
			pbBody_t c;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Phys_RemoveBody( world, (physBody_t)c.body );
			PB_WriteResult( results + rpos, hdr.op, need, 1 );
			break;
		}

		case PB_SET_TRANSFORM: {
			pbSetTransform_t c;
			physBodyState_t st;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Phys_SetBodyTransform( world, (physBody_t)c.body, c.origin, c.quat );
			PB_WriteResult( results + rpos, hdr.op, need, Phys_GetBodyState( world, (physBody_t)c.body, &st ) );
			break;
		}

		case PB_SET_VELOCITY: {
			pbSetVelocity_t c;
			physBodyState_t st;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Phys_SetBodyVelocity( world, (physBody_t)c.body, c.linear, c.angular );
			PB_WriteResult( results + rpos, hdr.op, need, Phys_GetBodyState( world, (physBody_t)c.body, &st ) );
			break;
		}

		case PB_ADD_IMPULSE: {
			pbAddImpulse_t c;
			physBodyState_t st;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Phys_AddImpulse( world, (physBody_t)c.body, c.impulse, c.atPoint ? c.point : NULL );
			PB_WriteResult( results + rpos, hdr.op, need, Phys_GetBodyState( world, (physBody_t)c.body, &st ) );
			break;
		}

		case PB_MOVE_KINEMATIC: {
			pbMoveKinematic_t c;
			physBodyState_t st;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Phys_MoveKinematic( world, (physBody_t)c.body, c.origin, c.quat, c.deltaTime );
			PB_WriteResult( results + rpos, hdr.op, need, Phys_GetBodyState( world, (physBody_t)c.body, &st ) );
			break;
		}

		case PB_STEP: {
			pbStep_t c;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			if ( c.collisionSteps > 16 ) {
				c.collisionSteps = 16;
			}
			PB_WriteResult( results + rpos, hdr.op, need, Phys_Step( world, c.deltaTime, c.collisionSteps ) );
			break;
		}

		case PB_GET_STATES: {
			pbStatesResult_t r;
			int i;
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			r.numBodies = numStates;
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			for ( i = 0; i < numStates; i++ ) {
				physBodyState_t st;
				pbBodyState_t out;
				int body;
				Com_Memcpy( &body, cmd + sizeof( pbGetStates_t ) + i * sizeof( int ), sizeof( int ) );
				Com_Memset( &out, 0, sizeof( out ) );
				out.body = body;
				if ( Phys_GetBodyState( world, (physBody_t)body, &st ) ) {
					out.valid = 1;
					out.active = st.active;
					out.userData = (int)st.userData;
					VectorCopy( st.origin, out.origin );
					Vector4Copy( st.quat, out.quat );
					VectorCopy( st.linearVelocity, out.linearVelocity );
					VectorCopy( st.angularVelocity, out.angularVelocity );
				}
				Com_Memcpy( results + rpos + sizeof( r ) + i * sizeof( out ), &out, sizeof( out ) );
			}
			break;
		}

		case PB_GET_CONTACTS: {
			static physContact_t contacts[ PB_MAX_CONTACTS ];
			pbContactsResult_t r;
			int i, n;
			n = Phys_GetContacts( world, contacts, numContacts );
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			r.numContacts = n;
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			for ( i = 0; i < n; i++ ) {
				pbContact_t out;
				out.body1 = (int)contacts[i].body1;
				out.body2 = (int)contacts[i].body2;
				VectorCopy( contacts[i].point, out.point );
				VectorCopy( contacts[i].normal, out.normal );
				out.depth = contacts[i].depth;
				out.isNew = contacts[i].isNew;
				Com_Memcpy( results + rpos + sizeof( r ) + i * sizeof( out ), &out, sizeof( out ) );
			}
			break;
		}

		case PB_CAST_RAY: {
			pbCastRay_t c;
			pbRayResult_t r;
			physRayResult_t ray;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Com_Memset( &r, 0, sizeof( r ) );
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			r.hit = Phys_CastRay( world, c.start, c.end, (unsigned int)c.mask, &ray );
			r.body = (int)ray.body;
			r.fraction = ray.fraction;
			VectorCopy( ray.endpos, r.endpos );
			VectorCopy( ray.normal, r.normal );
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			break;
		}

		case PB_SAVE_STATE:
		case PB_RESTORE_STATE: {
			pbSlot_t c;
			int value = 0;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			if ( c.slot < 0 || c.slot >= PB_MAX_SAVE_SLOTS ) {
				PB_BadCommand( "bad save slot", hdr.op, c.slot );
			}
			if ( hdr.op == PB_SAVE_STATE ) {
				value = PB_SaveSlot( m, c.slot );
			} else if ( m->slotSize[ c.slot ] > 0 ) {
				value = Phys_RestoreState( world, m->slots[ c.slot ], m->slotSize[ c.slot ] );
			}
			PB_WriteResult( results + rpos, hdr.op, need, value );
			break;
		}

		case PB_HASH_STATE: {
			pbHashResult_t r;
			unsigned long long h;
			PB_CheckSize( &hdr, sizeof( pbHeader_t ) );
			h = Phys_HashState( world );
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			r.low = (int)( h & 0xffffffffu );
			r.high = (int)( h >> 32 );
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			break;
		}

		case PB_ADD_MAP_MODEL: {
			pbAddMapModel_t c;
			pbMapModelResult_t r;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Com_Memset( &r, 0, sizeof( r ) );
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			PB_AddMapModel( m, world, &c, &r );
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			break;
		}

		case PB_ADD_MAP_GEOMETRY: {
			pbAddMapGeometry_t c;
			pbMapGeometryResult_t r;
			PB_CheckSize( &hdr, sizeof( c ) );
			Com_Memcpy( &c, cmd, sizeof( c ) );
			Com_Memset( &r, 0, sizeof( r ) );
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			PB_AddMapGeometry( m, world, &c, &r );
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			break;
		}

		case PB_SET_MAP_MATERIALS: {
			pbSetMapMaterials_t c;
			int i;
			if ( hdr.size < (int)sizeof( c ) ) {
				PB_BadCommand( "wrong size for this op", hdr.op, hdr.size );
			}
			Com_Memcpy( &c, cmd, sizeof( c ) );
			m->numMaterials = 0;
			if ( c.numMaterials >= 0 && c.numMaterials <= PB_MAX_MAP_MATERIALS ) {
				if ( hdr.size != (int)sizeof( c ) + c.numMaterials * (int)sizeof( pbMapMaterial_t ) ) {
					PB_BadCommand( "bad material count", hdr.op, hdr.size );
				}
				Com_Memcpy( m->materials, cmd + sizeof( c ), c.numMaterials * sizeof( pbMapMaterial_t ) );
				for ( i = 0; i < c.numMaterials; i++ ) {
					pbMapMaterial_t *mat = &m->materials[i];
					mat->shader[ PB_MATERIAL_PATTERN - 1 ] = '\0';
					// NaN and negatives: 0; friction at most 1000, as manifests allow
					mat->friction = mat->friction > 0.0f ? ( mat->friction < 1000.0f ? mat->friction : 1000.0f ) : 0.0f;
					mat->restitution = mat->restitution > 0.0f ? ( mat->restitution < 1.0f ? mat->restitution : 1.0f ) : 0.0f;
				}
				m->numMaterials = c.numMaterials;
				PB_HashMaterials( m, world );
			}
			PB_WriteResult( results + rpos, hdr.op, need, m->numMaterials );
			break;
		}

		default:
			PB_BadCommand( "unknown op", hdr.op, hdr.size );
			break;
		}

		pos += hdr.size;
		rpos += need;
		count++;
	}

	return count;
}


void PhysVM_Free( vmIndex_t index ) {
	if ( (unsigned)index < VM_COUNT ) {
		PB_FreeModule( &pb_modules[ index ] );
	}
}


qboolean PhysVM_Available( void ) {
	return qtrue;
}

#else /* !USE_JOLT */

intptr_t PhysVM_Batch( vm_t *vm, intptr_t cmdAddr, int cmdBytes, intptr_t resultAddr, int resultBytes ) {
	Com_Error( ERR_DROP, "trap_PhysicsBatch_KQ: this engine was built without physics" );
	return 0;
}

void PhysVM_Free( vmIndex_t index ) {
}

qboolean PhysVM_Available( void ) {
	return qfalse;
}

#endif /* USE_JOLT */
