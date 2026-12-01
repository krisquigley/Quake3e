// bg_physics.h -- trap_PhysicsBatch_KQ for game and cgame (see code/physics/phys_batch.h)

#ifndef BG_PHYSICS_H
#define BG_PHYSICS_H

#include "../physics/phys_batch.h"

// a command buffer being filled
typedef struct {
	byte	*data;
	int		size;
	int		used;
	int		count;		// commands added
} pbBuffer_t;

// qtrue when the engine has the extension; asks it once
qboolean	BG_PhysicsAvailable( void );

// runs the commands, returns how many ran (see phys_batch.h)
int			BG_PhysicsBatch( const void *cmds, int cmdBytes, void *results, int resultBytes );

void		BG_PB_Init( pbBuffer_t *buf, void *data, int size );
// a zeroed command record of size bytes with op and size filled in, or NULL when full
void		*BG_PB_Add( pbBuffer_t *buf, int op, int size );
int			BG_PB_Run( pbBuffer_t *buf, void *results, int resultBytes );
// the n-th result record, or NULL
const pbHeader_t	*BG_PB_Result( const void *results, int resultBytes, int n );

// a fixed scene, run twice through a rollback; prints a line the
// tests compare between game and cgame, interpreted and compiled
void		BG_PhysicsSelfTest( void (*print)( const char *msg ) );

#endif
