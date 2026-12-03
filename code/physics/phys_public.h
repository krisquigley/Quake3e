/*
===========================================================================
Rigid-body physics for the engine, backed by Jolt Physics.

This is a plain C interface to a C++ wrapper (phys_jolt.cpp), so the engine
and the tests can use Jolt without any C++ of their own. It is separate from
the brush collision in qcommon/cm_*: existing mods never touch it.

Conventions
  - Positions and lengths are in game units, Z up. Each world converts them
    to metres with physWorldDesc_t.unitsPerMeter (default 32, so a 56-unit
    player is 1.75 m tall). Masses are in kg, times in seconds.
  - Rotations are quaternions stored as x, y, z, w.
  - Body handles are opaque 32-bit values; PHYS_INVALID_BODY means none.

Determinism
  Jolt is built in its cross-platform deterministic mode and stepped on one
  thread. The same sequence of calls, in the same order, gives bit-identical
  results on every supported compiler and CPU. Creating and removing bodies
  is part of that sequence.

Save and restore
  Phys_SaveState() records the dynamic state of every body and the contact
  cache. Phys_RestoreState() puts it back into a world that holds the same
  bodies (same handles), so a world can be rewound and re-simulated for
  rollback. It does not record bodies being added or removed: undo those
  yourself, and add such bodies with Phys_AddBodyAt so a re-added body gets
  the same handle as before.
===========================================================================
*/

#ifndef PHYS_PUBLIC_H
#define PHYS_PUBLIC_H

#ifdef __cplusplus
extern "C" {
#endif

#define PHYS_API_VERSION	1

typedef struct physWorld_s physWorld_t;
typedef unsigned int physBody_t;

#define PHYS_INVALID_BODY	0xffffffffu

/* collision groups: two bodies collide when each one's group is in the
   other's mask. Bit 0 is the static world; the wrapper always gives static
   bodies that bit and clears it from moving ones. */
#define PHYS_GROUP_WORLD	0x0001u
#define PHYS_GROUP_DEFAULT	0x0002u
#define PHYS_MASK_ALL		0xffffu

typedef enum {
	PHYS_SHAPE_SPHERE,		/* radius */
	PHYS_SHAPE_BOX,			/* halfExtents */
	PHYS_SHAPE_CAPSULE,		/* radius, halfHeight of the cylinder part, along Z */
	PHYS_SHAPE_CONVEX_HULL	/* points, numPoints */
} physShapeType_t;

typedef enum {
	PHYS_MOTION_STATIC,
	PHYS_MOTION_KINEMATIC,	/* moved by Phys_MoveKinematic, pushes dynamic bodies,
							   reports contacts with static and kinematic ones */
	PHYS_MOTION_DYNAMIC
} physMotionType_t;

typedef void (*physPrintFunc_t)( const char *msg );

typedef struct {
	int		maxBodies;			/* 0 = 1024 */
	int		maxContacts;		/* contacts kept per step for Phys_GetContacts, 0 = 256 */
	float	unitsPerMeter;		/* 0 = 32 */
	float	gravity[3];			/* game units / s^2; all zero = (0, 0, -800) */
} physWorldDesc_t;

typedef struct {
	physShapeType_t		shape;
	float				radius;
	float				halfHeight;
	float				halfExtents[3];
	const float			*points;		/* numPoints * 3 floats, game units */
	int					numPoints;

	physMotionType_t	motion;
	float				origin[3];
	float				quat[4];		/* all zero = identity */
	float				linearVelocity[3];
	float				angularVelocity[3];	/* radians / s */

	float				mass;			/* kg; 0 = from shape volume at 1000 kg/m^3 */
	float				friction;		/* 0 = 0.2 */
	float				restitution;
	float				linearDamping;	/* 0 = 0.05 */
	float				angularDamping;	/* 0 = 0.05 */
	float				gravityFactor;	/* 0 = 1; use a tiny value for "no gravity" */
	int					allowSleeping;
	int					isSensor;		/* reports contacts but does not collide */

	unsigned int		group;			/* 0 = PHYS_GROUP_DEFAULT */
	unsigned int		mask;			/* 0 = PHYS_MASK_ALL */
	unsigned int		userData;
} physBodyDesc_t;

/* a surface material for one hull of a compound (Phys_AddCompoundMaterials) */
typedef struct {
	float			friction;		/* 0 and up; 0 is frictionless */
	float			restitution;	/* 0 to 1 */
} physMaterial_t;

/* one entry of a surface-material table, as the engine's map materials
   (PB_SET_MAP_MATERIALS) are: a shader pattern, the surface flags it needs,
   and the material a matching surface gets. Only for hashing the table
   (Phys_HashSurfaceRules): the wrapper itself never matches surfaces. */
typedef struct {
	const char		*pattern;		/* NUL-terminated; case is ignored */
	unsigned int	surfaceFlags;
	float			friction;
	float			restitution;
} physSurfaceRule_t;

typedef struct {
	float			origin[3];
	float			quat[4];
	float			linearVelocity[3];
	float			angularVelocity[3];
	int				active;
	unsigned int	userData;
} physBodyState_t;

typedef struct {
	physBody_t		body1;
	physBody_t		body2;
	float			point[3];			/* on body1's surface, game units */
	float			normal[3];			/* from body1 towards body2 */
	float			depth;				/* penetration, game units */
	int				isNew;				/* 1 = began this step, 0 = persisted */
} physContact_t;

typedef struct {
	physBody_t		body;
	float			fraction;
	float			endpos[3];
	float			normal[3];
} physRayResult_t;

/* once per process; print may be NULL */
void			Phys_Init( physPrintFunc_t print );
void			Phys_Shutdown( void );
const char		*Phys_Version( void );

physWorld_t		*Phys_CreateWorld( const physWorldDesc_t *desc );
void			Phys_DestroyWorld( physWorld_t *world );

physBody_t		Phys_AddBody( physWorld_t *world, const physBodyDesc_t *desc );
/* the same, with a handle chosen by the caller from index (0 .. maxBodies-1),
   for example an entity number; fails if that index is in use. Use this for
   any body added or removed inside a rollback window: Phys_AddBody gives a
   re-added body a new handle, and handles order the simulation, so a peer
   that removed and re-added a body would drift from one that did not. */
physBody_t		Phys_AddBodyAt( physWorld_t *world, const physBodyDesc_t *desc, int index );
/* one static or kinematic body made of convex hulls, for level geometry:
   hull i has hullCounts[i] points, taken in turn from points (x y z, game
   units, relative to desc->origin). desc's shape fields and mass are
   ignored, and a dynamic motion type becomes kinematic. Hulls with fewer
   than 4 points or no volume are skipped and counted in *numSkipped.
   index as Phys_AddBodyAt, or -1 for any. */
physBody_t		Phys_AddCompound( physWorld_t *world, const physBodyDesc_t *desc, int index,
					const float *points, const int *hullCounts, int numHulls, int *numSkipped );
/* the same, with a material per hull: hullMaterials[i] indexes materials,
   or is -1 for the body's own friction and restitution (desc). Where two
   bodies touch, friction combines as the geometric mean and restitution as
   the larger, each side's taken from the hull it touches with: Jolt's own
   rule, per hull instead of per body. hullMaterials may be NULL. A
   material's friction is used as given (0 is frictionless; clamped to
   0..1000), unlike a body's, where 0 means the default 0.2. Where a body
   rests across two hulls with different materials, Jolt merges the
   contacts and one hull's material applies to them all (the same one on
   every machine). */
physBody_t		Phys_AddCompoundMaterials( physWorld_t *world, const physBodyDesc_t *desc, int index,
					const float *points, const int *hullCounts, int numHulls,
					const physMaterial_t *materials, int numMaterials, const int *hullMaterials, int *numSkipped );
void			Phys_RemoveBody( physWorld_t *world, physBody_t body );
int				Phys_NumBodies( const physWorld_t *world );

void			Phys_SetBodyTransform( physWorld_t *world, physBody_t body, const float origin[3], const float quat[4] );
void			Phys_SetBodyVelocity( physWorld_t *world, physBody_t body, const float linear[3], const float angular[3] );
void			Phys_AddImpulse( physWorld_t *world, physBody_t body, const float impulse[3], const float point[3] );
void			Phys_MoveKinematic( physWorld_t *world, physBody_t body, const float origin[3], const float quat[4], float deltaTime );
int				Phys_GetBodyState( const physWorld_t *world, physBody_t body, physBodyState_t *out );

/* advance by deltaTime seconds in collisionSteps sub-steps (0 = 1) */
int				Phys_Step( physWorld_t *world, float deltaTime, int collisionSteps );

/* contacts that began or persisted during the last Phys_Step, in a fixed
   order; returns how many were copied */
int				Phys_GetContacts( const physWorld_t *world, physContact_t *out, int maxContacts );
int				Phys_NumContacts( const physWorld_t *world );

/* closest hit along start->end, ignoring bodies whose group is not in mask;
   returns 1 on a hit */
int				Phys_CastRay( const physWorld_t *world, const float start[3], const float end[3], unsigned int mask, physRayResult_t *out );

/* returns the number of bytes written, or the size needed (negated) when
   bufSize is too small; call with buf NULL to get the size */
int				Phys_SaveState( const physWorld_t *world, void *buf, int bufSize );
/* returns 1 on success */
int				Phys_RestoreState( physWorld_t *world, const void *buf, int size );
/* 64-bit FNV-1a of the saved state: equal hashes mean equal worlds */
unsigned long long	Phys_HashState( const physWorld_t *world );

/* Layout keys: what decides how a world simulates without being in its
   bodies' state, such as the surface-material table its map geometry was
   built with. Each nonzero key is folded into the world's own, which is
   0 when the world is created and stays until it is destroyed. A nonzero
   world key is folded into the layout hash a saved state carries, so a
   state is refused by a world with another key, and into Phys_HashState,
   so two worlds with different keys never hash equal. With no key, both
   are exactly as without this call. key 0 does nothing. */
void			Phys_AddLayoutKey( physWorld_t *world, unsigned long long key );
/* a canonical 64-bit hash of a surface-material table, for
   Phys_AddLayoutKey: entry order, each pattern lower-cased, its surface
   flags, and its friction and restitution as exact bit patterns. 0 for an
   empty table, never 0 for any other. */
unsigned long long	Phys_HashSurfaceRules( const physSurfaceRule_t *rules, int numRules );

#ifdef __cplusplus
}
#endif

#endif /* PHYS_PUBLIC_H */
