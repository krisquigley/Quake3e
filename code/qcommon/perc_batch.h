/*
===========================================================================
trap_PerceptionBatch_KQ: what an AI character perceives, for game modules
(#374).

Discover it with trap_GetValue( buf, size, "trap_PerceptionBatch_KQ" ),
which gives the system call number (1004, game module only), and
"trap_PerceptionBatch_KQ_version", which gives PE_VERSION: a module needing
ops from a later version checks it before sending them. Then:

    int trap_PerceptionBatch_KQ( const void *cmds, int cmdBytes, void *results, int resultBytes );

It works like trap_SkeletonBatch_KQ (code/skeleton/skel_batch.h): the module
writes a buffer of commands, the engine runs them in order and writes one
result record per command, and returns how many ran. That is fewer than
were sent only when results ran out of room; the rest were not run. Every
record starts with peHeader_t, whose size is the whole record in bytes and
a multiple of 4. A record whose size is wrong for its op, or an unknown op,
stops the module with an error, like any other bad system call argument.

What it models, for one observer and one target:

- Vision. A view cone (peParams_t.fov, 120 degrees by default) around the
  observer's view direction. A target in the cone with line of sight is
  spotted after a delay: spotTime at the cone's centre within spotDistance,
  longer at the edge of the cone (edgeFactor), in proportion to distance
  beyond spotDistance, shorter for a moving target (motionSpeed), and
  longer for a target that is hard to see (visibility below 1). A spotted
  target stays spotted while it is in line of sight and inside the wider
  trackFov, which is the peripheral vision that keeps track of someone
  already seen.
- Memory. Where and when the target was last seen, and the last imprecise
  position the observer was given for it (PE_NOTICE: where a hit came
  from; later, a sound). Confidence in each fades from its starting value
  to 0 over memoryTime seconds. A target seen recently is spotted again
  faster: spotting starts from the confidence still left.

The engine keeps no state. Each command carries the module's peMemory_t for
that observer and target, and the result carries the updated one, which
the module stores in its place (all zero is "never perceived"). So a module
that saves or rolls back its state saves or rolls back what its characters
know, and the engine doesn't limit how many observers and targets there are.

Line of sight is the module's: it traces as it sees fit (through water,
fog, windows) and passes the result as visibility, 0 (blocked) to 1.

Times are the module's game time in milliseconds. Positions are game units.
The maths (DM_* in q_math.c) gives the same results on every platform, and
in QVM and native modules.

Plain C89 with no pointers, so the same structures work in QVM and native
modules. Version 1; a later version gets new ops, never changed ones.
===========================================================================
*/

#ifndef PERC_BATCH_H
#define PERC_BATCH_H

#define PE_VERSION			1

typedef enum {
	PE_SEE = 1,		/* peSee_t -> peResult_t: look at a target, update the memory of it */
	PE_NOTICE,		/* peNotice_t -> peResult_t: an imprecise position for a target (a hit, a sound) */
	PE_RECALL,		/* peRecall_t -> peResult_t: what the memory says at a time, without perceiving */
	PE_NUM_OPS
} peOp_t;

typedef struct {
	int		op;
	int		size;
} peHeader_t;

/*
How an observer perceives. A field left at 0 takes the default in
brackets, so an all-zero peParams_t is a reasonable observer.
*/
typedef struct {
	float	fov;			/* full view cone in degrees, 1 to 360 [120] */
	float	trackFov;		/* full cone in which a spotted target stays tracked, fov to 360 [180] */
	float	edgeFactor;		/* spotting speed at the edge of the cone, relative to its centre, 0 to 1 [0.35] */
	float	spotTime;		/* seconds to spot a still, fully visible target at the cone's centre [0.25] */
	float	spotDistance;	/* spotting takes longer in proportion to distance beyond this [512] */
	float	motionSpeed;	/* a target moving this fast (units/s) is spotted twice as fast [320] */
	float	memoryTime;		/* seconds for confidence to fade from 1 to 0 once contact is lost [4] */
} peParams_t;

/* peMemory_t.flags */
#define PEM_SPOTTED		1		/* spotted and still in sight at updateTime */
#define PEM_SEEN		2		/* seenTime and seenOrigin are set */
#define PEM_NOTICED		4		/* noticeTime and noticeOrigin are set */

/*
What one observer knows of one target. The module stores it and passes it
back with every command about the pair; it should treat it as opaque, and
reading it directly is allowed but the result's fields are easier.
*/
typedef struct {
	int		flags;				/* PEM_* */
	int		updateTime;			/* time of the last PE_SEE, ms; 0 = never */
	float	spot;				/* spotting progress, 0 to 1 */
	int		spottedTime;		/* when the target was last spotted from unspotted, ms */
	int		seenTime;			/* when the target was last seen, ms */
	float	seenOrigin[3];
	float	seenVelocity[3];
	int		noticeTime;			/* when the last notice came, ms */
	float	noticeOrigin[3];	/* the imprecise position it gave */
	float	noticeRadius;		/* how far the target may be from noticeOrigin */
	float	noticeConfidence;	/* confidence at noticeTime, 0 to 1 */
} peMemory_t;

/* ---- commands ---- */

/*
Looks at a target. visibility is the module's line of sight check, 0 for
blocked; target is the point the observer looks at (a body's centre).
Updates spotting from the time since the memory's updateTime (none the
first time), and the seen position while the target is spotted.
*/
typedef struct {
	peHeader_t	hdr;
	peParams_t	params;
	int			time;
	float		eye[3];
	float		viewAngles[3];		/* pitch, yaw, roll in degrees, as playerState_t viewangles */
	float		target[3];
	float		velocity[3];		/* the target's, units per second */
	float		visibility;			/* 0 (no line of sight) to 1 */
	peMemory_t	memory;
} peSee_t;

/*
Gives the observer an imprecise position for a target: where a hit came
from, or (later) a sound. The engine moves origin by up to
minRadius + error * distance from the eye, in a direction and by an amount
taken from seed and time (the same arguments always give the same
position), and remembers that with the given confidence. It doesn't spot
the target; the observer has to look.
*/
typedef struct {
	peHeader_t	hdr;
	peParams_t	params;
	int			time;
	float		eye[3];
	float		origin[3];			/* the true position */
	float		error;				/* fraction of the distance, e.g. 0.25 */
	float		minRadius;			/* at least this far off, e.g. 64 */
	float		confidence;			/* 0 to 1 */
	int			seed;				/* e.g. observer * 1024 + target */
	peMemory_t	memory;
} peNotice_t;

/* what the memory says at time, without perceiving anything */
typedef struct {
	peHeader_t	hdr;
	peParams_t	params;
	int			time;
	peMemory_t	memory;
} peRecall_t;

/* ---- results, one per command, in command order ---- */

/* peResult_t.flags */
#define PER_IN_CONE		1		/* PE_SEE: the target is inside the view cone, fov */
#define PER_SPOTTED		2		/* spotted: in sight and noticed by the observer */
#define PER_NEW			4		/* PE_SEE: spotted by this command */
#define PER_LOST		8		/* PE_SEE: was spotted and no longer is */
#define PER_KNOWN		16		/* knownOrigin is set: confidence above 0 */
#define PER_IN_TRACK	32		/* PE_SEE: the target is inside trackFov */

typedef struct {
	peHeader_t	hdr;				/* op of the command, size of this result */
	int			flags;				/* PER_* */
	float		angle;				/* PE_SEE: degrees between the view direction and the target */
	float		distance;			/* PE_SEE and PE_NOTICE: from the eye to the target */
	float		confidence;			/* 1 while spotted, else the larger of the faded seen and notice confidences */
	float		knownOrigin[3];		/* where the observer thinks the target is: the true position while spotted,
									   else the last seen or noticed position, whichever has the higher confidence */
	float		knownRadius;		/* how far off knownOrigin may be: 0 for a seen position */
	int			knownTime;			/* when knownOrigin was perceived */
	peMemory_t	memory;				/* the updated memory, for the module to store */
} peResult_t;

#endif /* PERC_BATCH_H */
