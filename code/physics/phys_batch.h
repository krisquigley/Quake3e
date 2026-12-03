/*
===========================================================================
trap_PhysicsBatch_KQ: the physics extension for game and cgame modules.

Discover it with trap_GetValue( buf, size, "trap_PhysicsBatch_KQ" ), which
gives the system call number (1001 in both game and cgame) when the engine
was built with physics. Then:

    int trap_PhysicsBatch_KQ( const void *cmds, int cmdBytes, void *results, int resultBytes );

The module writes a buffer of commands; the engine runs them in order and
writes one result record per command into results. It returns the number of
commands run. That is fewer than were sent only when results ran out of
room, and the remaining commands were not run.

Each module (game, cgame) has its own physics world, created on first use
with the defaults below or by PB_RESET_WORLD, and destroyed when the module
unloads. Units and conventions are those of code/physics/phys_public.h:
game units, Z up, quaternions x y z w, masses in kg, times in seconds.

Every record, command or result, starts with pbHeader_t. size is the whole
record in bytes, header included, and a multiple of 4. A command whose size
is wrong for its op, or an unknown op, stops the module with an error, like
any other bad system call argument.

This header is plain C89 with no pointers, so the same structures work in
QVM and native modules. Version 1; a later version gets new ops, never
changed ones.
===========================================================================
*/

#ifndef PHYS_BATCH_H
#define PHYS_BATCH_H

#define PB_VERSION			1
#define PB_MAX_SAVE_SLOTS	64

#define PB_INVALID_BODY		-1		/* 0xffffffff as an int */

/* the same values as physShapeType_t, physMotionType_t and the group bits
   in phys_public.h */
#define PB_SHAPE_SPHERE			0	/* radius */
#define PB_SHAPE_BOX			1	/* halfExtents */
#define PB_SHAPE_CAPSULE		2	/* radius, halfHeight, along Z */
#define PB_SHAPE_CONVEX_HULL	3	/* numPoints points follow the command */

#define PB_MOTION_STATIC		0
#define PB_MOTION_KINEMATIC		1
#define PB_MOTION_DYNAMIC		2

#define PB_GROUP_WORLD			0x0001
#define PB_GROUP_DEFAULT		0x0002
#define PB_MASK_ALL				0xffff
#define PB_MAX_HULL_POINTS		256

typedef enum {
	PB_RESET_WORLD = 1,		/* pbResetWorld_t -> pbResult_t (value 1) */
	PB_ADD_BODY,			/* pbAddBody_t [+ hull points] -> pbResult_t (value = body or PB_INVALID_BODY) */
	PB_REMOVE_BODY,			/* pbBody_t -> pbResult_t (value 1) */
	PB_SET_TRANSFORM,		/* pbSetTransform_t -> pbResult_t (value 1, or 0 for a bad body) */
	PB_SET_VELOCITY,		/* pbSetVelocity_t -> pbResult_t (value 1, or 0) */
	PB_ADD_IMPULSE,			/* pbAddImpulse_t -> pbResult_t (value 1, or 0) */
	PB_MOVE_KINEMATIC,		/* pbMoveKinematic_t -> pbResult_t (value 1, or 0) */
	PB_STEP,				/* pbStep_t -> pbResult_t (value 1, or 0 on a solver error) */
	PB_GET_STATES,			/* pbGetStates_t + bodies -> pbStatesResult_t + pbBodyState_t[] */
	PB_GET_CONTACTS,		/* pbGetContacts_t -> pbContactsResult_t + pbContact_t[] */
	PB_CAST_RAY,			/* pbCastRay_t -> pbRayResult_t */
	PB_SAVE_STATE,			/* pbSlot_t -> pbResult_t (value = bytes saved; 0 on failure, or past 32 MB of saves per module) */
	PB_RESTORE_STATE,		/* pbSlot_t -> pbResult_t (value 1, 0 if refused or slot empty) */
	PB_HASH_STATE,			/* pbHeader_t -> pbHashResult_t */
	PB_ADD_MAP_MODEL,		/* pbAddMapModel_t -> pbMapModelResult_t */
	PB_ADD_MAP_GEOMETRY,	/* pbAddMapGeometry_t -> pbMapGeometryResult_t */
	PB_SET_MAP_MATERIALS,	/* pbSetMapMaterials_t + pbMapMaterial_t[] -> pbResult_t (value = materials set) */
	PB_NUM_OPS
} pbOp_t;

typedef struct {
	int		op;
	int		size;
} pbHeader_t;

/* ---- commands ---- */

typedef struct {
	pbHeader_t	hdr;
	int			maxBodies;			/* 0 = 1024, at most 8192 */
	int			maxContacts;		/* 0 = 256 */
	float		unitsPerMeter;		/* 0 = 32 */
	float		gravity[3];			/* all zero = (0, 0, -800) */
} pbResetWorld_t;

typedef struct {
	pbHeader_t	hdr;
	int			index;				/* -1 = any; else a fixed handle (see Phys_AddBodyAt) */
	int			shape;				/* PB_SHAPE_* */
	int			motion;				/* PB_MOTION_* */
	float		radius;
	float		halfHeight;
	float		halfExtents[3];
	float		origin[3];
	float		quat[4];
	float		linearVelocity[3];
	float		angularVelocity[3];
	float		mass;
	float		friction;
	float		restitution;
	float		linearDamping;
	float		angularDamping;
	float		gravityFactor;
	int			allowSleeping;
	int			isSensor;
	int			group;
	int			mask;
	int			userData;
	int			numPoints;			/* hull: this many x y z floats follow */
} pbAddBody_t;

typedef struct {
	pbHeader_t	hdr;
	int			body;
} pbBody_t;

typedef struct {
	pbHeader_t	hdr;
	int			body;
	float		origin[3];
	float		quat[4];
} pbSetTransform_t;

typedef struct {
	pbHeader_t	hdr;
	int			body;
	float		linear[3];
	float		angular[3];
} pbSetVelocity_t;

typedef struct {
	pbHeader_t	hdr;
	int			body;
	int			atPoint;			/* 0 = through the centre of mass */
	float		impulse[3];			/* kg * units / s */
	float		point[3];
} pbAddImpulse_t;

typedef struct {
	pbHeader_t	hdr;
	int			body;
	float		origin[3];
	float		quat[4];
	float		deltaTime;
} pbMoveKinematic_t;

typedef struct {
	pbHeader_t	hdr;
	float		deltaTime;
	int			collisionSteps;		/* 0 = 1 */
} pbStep_t;

typedef struct {
	pbHeader_t	hdr;
	int			numBodies;			/* this many body handles (ints) follow */
} pbGetStates_t;

typedef struct {
	pbHeader_t	hdr;
	int			maxContacts;
} pbGetContacts_t;

typedef struct {
	pbHeader_t	hdr;
	float		start[3];
	float		end[3];
	int			mask;				/* 0 = everything */
} pbCastRay_t;

typedef struct {
	pbHeader_t	hdr;
	int			slot;				/* 0 .. PB_MAX_SAVE_SLOTS-1, kept by the engine */
} pbSlot_t;

/*
The loaded map's brushes as one body: each brush whose contents match
becomes a convex hull, all of them in one compound shape. Model 0 is the
world; 1 and up are the inline models (doors, platforms: "*1", "*2", ...),
best added as kinematic bodies and moved with PB_MOVE_KINEMATIC to the
entity's origin. Curved surfaces (patches) are not included: see
PB_ADD_MAP_GEOMETRY.
*/
typedef struct {
	pbHeader_t	hdr;
	int			index;				/* -1 = any; else a fixed handle */
	int			model;
	int			motion;				/* PB_MOTION_STATIC or PB_MOTION_KINEMATIC */
	int			contents;			/* brush contents to include; 0 = CONTENTS_SOLID */
	float		origin[3];
	float		friction;
	float		restitution;
	int			group;
	int			mask;
	int			userData;
} pbAddMapModel_t;

/*
PB_ADD_MAP_GEOMETRY: PB_ADD_MAP_MODEL with curved surfaces. A map model's
brushes and, as flat pieces, its curved surfaces (patches) as one body, all
read through the collision provider. A patch has no volume in the collision
map, which blocks it from the front only; each of its pieces becomes a slab
curveThickness units deep behind its face. Patches whose contents match are
included, as brushes are.
*/
#define PB_MAP_BRUSHES			0x0001
#define PB_MAP_CURVES			0x0002

typedef struct {
	pbHeader_t	hdr;
	int			index;				/* -1 = any; else a fixed handle */
	int			model;
	int			motion;				/* PB_MOTION_STATIC or PB_MOTION_KINEMATIC */
	int			contents;			/* contents to include; 0 = CONTENTS_SOLID */
	int			parts;				/* PB_MAP_BRUSHES | PB_MAP_CURVES; 0 = both */
	float		curveThickness;		/* 0 = 8; 1 to 64 */
	float		origin[3];
	float		friction;
	float		restitution;
	int			group;
	int			mask;
	int			userData;
} pbAddMapGeometry_t;

/*
PB_SET_MAP_MATERIALS: per-surface materials for the map geometry this world
adds from now on with PB_ADD_MAP_GEOMETRY (not PB_ADD_MAP_MODEL). Each brush
and each curve piece takes the first material that matches its surface
(the shader BSP keeps for the brush, which is the one that gave it its
contents, or the curve's shader) and gets that friction and restitution;
one that matches none keeps the add's own. A material matches when its
shader pattern does (case ignored; '*' matches any run of characters, and
an empty pattern any shader) and the surface has all of its surfaceFlags.
Where two bodies touch, the frictions combine as their geometric mean and
the restitutions as the larger, each side's taken from the part it touches
with. A level's materials come from its manifest (tools/assets/cook_level.py,
the "surfaces" key). The table is the world's until the next
PB_SET_MAP_MATERIALS or PB_RESET_WORLD; numMaterials 0 clears it. Bodies
keep the materials they were added with. Each table set (not an empty one)
is folded into the world's state hash (PB_HASH_STATE) and into the layout
its saved states carry, until PB_RESET_WORLD: peers whose tables differ
hash differently, and a state saved before a table was set is refused
after it. A world that never had a table hashes as it would without this
op. The value is the number of
materials set; 0 for none, or a bad count (more than PB_MAX_MAP_MATERIALS),
which leaves the table empty.
*/
#define PB_MAX_MAP_MATERIALS	256
#define PB_MATERIAL_PATTERN		64

typedef struct {
	char		shader[ PB_MATERIAL_PATTERN ];	/* pattern, NUL-terminated */
	int			surfaceFlags;		/* all of these must be set; 0 = any */
	float		friction;			/* 0 and up; 0 is frictionless */
	float		restitution;		/* 0 to 1 */
} pbMapMaterial_t;

typedef struct {
	pbHeader_t	hdr;
	int			numMaterials;		/* this many pbMapMaterial_t follow */
} pbSetMapMaterials_t;

/* ---- results, one per command, in command order ---- */

typedef struct {
	pbHeader_t	hdr;				/* op of the command, size of this result */
	int			value;
} pbResult_t;

typedef struct {
	int			body;
	int			valid;				/* 0 = no such body, the rest is zero */
	int			active;
	int			userData;
	float		origin[3];
	float		quat[4];
	float		linearVelocity[3];
	float		angularVelocity[3];
} pbBodyState_t;

typedef struct {
	pbHeader_t	hdr;
	int			numBodies;			/* this many pbBodyState_t follow */
} pbStatesResult_t;

typedef struct {
	int			body1;
	int			body2;
	float		point[3];
	float		normal[3];
	float		depth;
	int			isNew;
} pbContact_t;

typedef struct {
	pbHeader_t	hdr;
	int			numContacts;		/* this many pbContact_t follow */
} pbContactsResult_t;

typedef struct {
	pbHeader_t	hdr;
	int			hit;
	int			body;
	float		fraction;
	float		endpos[3];
	float		normal[3];
} pbRayResult_t;

typedef struct {
	pbHeader_t	hdr;
	int			low;				/* the 64-bit state hash */
	int			high;
} pbHashResult_t;

typedef struct {
	pbHeader_t	hdr;
	int			body;				/* PB_INVALID_BODY if no brush could be used */
	int			numBrushes;			/* brushes that matched */
	int			numSkipped;			/* of those, degenerate ones left out */
} pbMapModelResult_t;

typedef struct {
	pbHeader_t	hdr;
	int			body;				/* PB_INVALID_BODY if no solid could be used */
	int			numBrushes;			/* brushes that matched */
	int			numCurves;			/* curved surfaces that matched */
	int			numPieces;			/* their pieces */
	int			numSkipped;			/* brushes and pieces left out: degenerate, or too many corners */
} pbMapGeometryResult_t;

#endif /* PHYS_BATCH_H */
