// bg_skeleton.h -- trap_SkeletonBatch_KQ for game and cgame (see code/skeleton/skel_batch.h)

#ifndef BG_SKELETON_H
#define BG_SKELETON_H

#include "../skeleton/skel_batch.h"

// a command buffer being filled
typedef struct {
	byte	*data;
	int		size;
	int		used;
	int		count;		// commands added
} sbBuffer_t;

// qtrue when the engine has the extension; asks it once
qboolean	BG_SkeletonAvailable( void );

// runs the commands, returns how many ran (see skel_batch.h)
int			BG_SkeletonBatch( const void *cmds, int cmdBytes, void *results, int resultBytes );

void		BG_SB_Init( sbBuffer_t *buf, void *data, int size );
// a zeroed command record of size bytes with op and size filled in, or NULL when full
void		*BG_SB_Add( sbBuffer_t *buf, int op, int size );
int			BG_SB_Run( sbBuffer_t *buf, void *results, int resultBytes );
// the n-th result record, or NULL
const sbHeader_t	*BG_SB_Result( const void *results, int resultBytes, int n );

// the renderer's tag lookup for a model (cgame only), to check poses against
typedef qboolean ( *bgLerpTagFunc_t )( orientation_t *tag, const char *model, int startFrame, int endFrame,
	float frac, const char *tagName );

#define BG_SKELTEST_MODEL	"models/skeltest/skeltest.iqm"

// poses the test model (tests/skeleton/iqm.py, installed as BG_SKELTEST_MODEL)
// and prints a "skeltest:" line with a hash of every pose; with lerpTag, also
// how far the joints are from the renderer's tags
void		BG_SkeletonSelfTest( void (*print)( const char *msg ), bgLerpTagFunc_t lerpTag );

#endif
