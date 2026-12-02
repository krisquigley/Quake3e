/*
===========================================================================
Skeletons and animation poses for client and server (#47).

Loads the skeleton and animations of an IQM model (the format the
renderers draw, code/renderercommon/tr_model_iqm.c), samples and blends
animation layers, and gives each joint's position and orientation in model
space. The engine exposes it to game and cgame modules as
trap_SkeletonBatch_KQ (code/skeleton/skel_batch.h).

Plain C with no engine dependencies, so tests can link it on its own.

Poses are a pure function of the model and the layers asked for: nothing
is kept between calls, so rolling back needs no saved state here. The
mod's own animation state (which animation, which frame) is the state.

Determinism: the pose code uses only +, -, *, /, sqrt and fmod, which IEEE
754 defines exactly. skel.c must therefore be compiled with strict IEEE
single precision whatever the rest of the engine uses: no fast-math, no
fused multiply-add, and SSE2 rather than the x87 FPU on 32-bit x86. The
Makefile, CMakeLists.txt and the MSVC 2017 projects set this for skel.c
alone (SKEL_CFLAGS); tests/skeleton checks that x86-64, 32-bit x86 and
-ffast-math builds give the same bits. Not yet checked: ARM64 and MSVC.
Rotations are blended with normalised linear interpolation, not the
renderer's slerp, for that reason. At whole frames the joints are the
renderer's tags (R_IQMLerpTag) to float precision. Between frames the two
differ by at most 0.01 degrees for a joint turning 20 degrees in a frame,
0.3 for 60 and 0.9 for 90 (tests/skeleton/README.md); the tests check the
difference against the renderer for the test model.
===========================================================================
*/

#ifndef SKEL_PUBLIC_H
#define SKEL_PUBLIC_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SKEL_MAX_JOINTS		128		/* as the renderers (IQM_MAX_JOINTS) */
#define SKEL_MAX_FRAMES		65536
#define SKEL_MAX_ANIMS		1024
#define SKEL_NAME_LEN		64		/* joint and animation names, with the terminating 0; longer ones are cut */

typedef struct {
	float	translate[3];
	float	rotate[4];		/* quaternion x y z w, normalised */
	float	scale[3];
} skelTransform_t;

typedef struct {
	char	name[ SKEL_NAME_LEN ];
	int		firstFrame;
	int		numFrames;
	float	framerate;
	int		loop;
} skelAnim_t;

/* how a joint's frames are stored: as in the file, offset + u16 value * scale per channel */
typedef struct {
	unsigned int	mask;			/* channels (translate xyz, rotate xyzw, scale xyz) with a value in each frame */
	int				first;			/* index of the joint's first value within a frame */
	float			offset[10];
	float			scale[10];
} skelChannels_t;

typedef struct skelModel_s {
	int					numJoints;
	int					numFrames;		/* 0: the model has only its base pose */
	int					numAnims;
	int					numChannels;	/* values per frame */
	char				(*jointNames)[ SKEL_NAME_LEN ];
	int					*parents;		/* -1 for a root; a parent always comes before its children */
	skelTransform_t		*base;			/* the base (bind) pose, joint-relative */
	skelChannels_t		*channels;		/* numJoints */
	unsigned short		*frameData;		/* numFrames * numChannels, decoded when sampled so memory
										   stays in proportion to the file */
	skelAnim_t			*anims;
} skelModel_t;

/* one animation layer of a pose */
typedef struct {
	int		anim;		/* index into anims; -1 = the model's whole frame list, without looping */
	float	frame;		/* frames from the start of the animation, fractions interpolated */
	float	weight;		/* 0..1; the first layer is always applied in full */
	int		rootJoint;	/* -1 = every joint; else only this joint and its descendants */
} skelLayer_t;

/*
Parses an IQM file (version 2). Returns a model in one block from alloc,
to be released with the matching free, or NULL with the reason in err.
Only the skeleton and animations are read; meshes are not needed. Every
offset and count is checked against the file, so any input is safe.
*/
skelModel_t	*Skel_LoadIQM( const void *data, int length, void *( *alloc )( size_t bytes ), char *err, int errSize );

/* index of the joint named name, or -1 */
int			Skel_JointIndex( const skelModel_t *model, const char *name );

/*
The joint-relative pose of every joint (numJoints transforms in out):
layer 0 sets it, each later layer blends towards its own pose by its
weight, for the joints it covers. Returns 0, leaving out untouched, when
a layer names an animation or joint the model doesn't have; 1 otherwise.
With no layers, or no frames in the model, the result is the base pose.
*/
int			Skel_Pose( const skelModel_t *model, const skelLayer_t *layers, int numLayers, skelTransform_t *out );

/*
Model-space matrices from a joint-relative pose: numJoints 3x4 row-major
matrices, the top three rows of a 4x4 with (0 0 0 1) below; column 3 is
the position. These are the matrices the renderer's tag lookup gives
(R_IQMLerpTag), apart from the interpolation.
*/
void		Skel_ModelSpace( const skelModel_t *model, const skelTransform_t *pose, float ( *mats )[12] );

#ifdef __cplusplus
}
#endif

#endif /* SKEL_PUBLIC_H */
