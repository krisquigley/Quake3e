/*
===========================================================================
trap_SkeletonBatch_KQ: skeletons and animation poses for game and cgame
modules (#47).

Discover it with trap_GetValue( buf, size, "trap_SkeletonBatch_KQ" ), which
gives the system call number (1002 in both game and cgame), and
"trap_SkeletonBatch_KQ_version", which gives SB_VERSION: a module needing
ops from a later version checks it before sending them. Then:

    int trap_SkeletonBatch_KQ( const void *cmds, int cmdBytes, void *results, int resultBytes );

It works like trap_PhysicsBatch_KQ (code/physics/phys_batch.h): the module
writes a buffer of commands, the engine runs them in order and writes one
result record per command, and returns how many ran. That is fewer than
were sent only when results ran out of room; the rest were not run. Every
record starts with sbHeader_t, whose size is the whole record in bytes and
a multiple of 4. A record whose size is wrong for its op, an unknown op, or
an argument out of range (a model handle never returned, a joint or
animation index the model doesn't have, too many layers) stops the module
with an error, like any other bad system call argument.

Models come from IQM files (the format the renderers draw; meshes are
ignored). Each module has its own list of up to SB_MAX_MODELS, freed when
the module unloads; registering the same name again gives the same handle.
A name that failed (missing or unusable file) keeps failing, and keeps its
slot, until the module unloads, so register models once their files are
there (after downloads, as for renderer models). An empty name fails
without taking a slot.

Poses are computed from the arguments alone: the engine keeps no animation
state, so a module rolling back only restores its own. See
code/skeleton/skel_public.h for the blending rules and determinism.

Plain C89 with no pointers, so the same structures work in QVM and native
modules. Version 1; a later version gets new ops, never changed ones.
===========================================================================
*/

#ifndef SKEL_BATCH_H
#define SKEL_BATCH_H

#define SB_VERSION			1
#define SB_MAX_MODELS		64
#define SB_MAX_LAYERS		8
#define SB_MAX_POSE_JOINTS	128
#define SB_NAME_LEN			64		/* names, with the terminating 0 */

#define SB_INVALID_MODEL	-1

typedef enum {
	SB_REGISTER_MODEL = 1,	/* sbRegisterModel_t -> sbModelResult_t */
	SB_JOINT_INDEX,			/* sbJointIndex_t -> sbResult_t (value = joint, or -1) */
	SB_ANIM_INFO,			/* sbAnimInfo_t -> sbAnimResult_t */
	SB_POSE,				/* sbPose_t + joint indices -> sbPoseResult_t + sbOrientation_t[] */
	SB_NUM_OPS
} sbOp_t;

typedef struct {
	int		op;
	int		size;
} sbHeader_t;

/* ---- commands ---- */

typedef struct {
	sbHeader_t	hdr;
	char		name[ SB_NAME_LEN ];	/* game path, e.g. "models/players/knight/knight.iqm" */
} sbRegisterModel_t;

typedef struct {
	sbHeader_t	hdr;
	int			model;
	char		name[ SB_NAME_LEN ];
} sbJointIndex_t;

typedef struct {
	sbHeader_t	hdr;
	int			model;
	int			anim;
} sbAnimInfo_t;

typedef struct {
	int			anim;		/* animation index; -1 = the model's whole frame list, without looping */
	float		frame;		/* frames from the animation's start; fractions interpolate, looping
							   animations wrap, others hold their first or last frame */
	float		weight;		/* 0..1; layer 0 is always applied in full */
	int			rootJoint;	/* -1 = every joint; else this joint and its descendants only */
} sbLayer_t;

/*
Poses the model from its layers and returns the orientation of each joint
listed after the command, in world space: model space moved by origin and
axis, which is how the renderer places an entity (refEntity_t origin and
axis). An all-zero axis means the identity, so model space comes back as is.
*/
typedef struct {
	sbHeader_t	hdr;
	int			model;
	int			numLayers;			/* 0 .. SB_MAX_LAYERS; 0 = the base pose */
	sbLayer_t	layers[ SB_MAX_LAYERS ];
	float		origin[3];
	float		axis[3][3];
	int			numJoints;			/* this many joint indices (ints) follow, at most SB_MAX_POSE_JOINTS */
} sbPose_t;

/* ---- results, one per command, in command order ---- */

typedef struct {
	sbHeader_t	hdr;				/* op of the command, size of this result */
	int			value;
} sbResult_t;

typedef struct {
	sbHeader_t	hdr;
	int			model;				/* SB_INVALID_MODEL if the file is missing or not a usable IQM */
	int			numJoints;
	int			numAnims;
	int			numFrames;
} sbModelResult_t;

typedef struct {
	sbHeader_t	hdr;
	char		name[ SB_NAME_LEN ];
	int			firstFrame;
	int			numFrames;
	float		framerate;			/* frames per second, as authored */
	int			loop;
} sbAnimResult_t;

/* as orientation_t: origin, and axis[0..2] the joint's x, y and z axes (with any scale) */
typedef struct {
	float		origin[3];
	float		axis[3][3];
} sbOrientation_t;

typedef struct {
	sbHeader_t	hdr;
	int			numJoints;			/* this many sbOrientation_t follow, in the order asked */
} sbPoseResult_t;

#endif /* SKEL_BATCH_H */
