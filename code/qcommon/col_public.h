/*
===========================================================================
Collision providers (phase 5, #42)

A collision provider answers the world's collision queries: traces, point
contents, inline models, and the solid geometry that physics builds its
static bodies from. BSP (qcommon/cm_*) is the first provider, and so far the
only one.

Rules
  - The legacy collision system calls (trap_CM_* in the cgame, trap_Trace
    and the rest in the game) and the server's own entity clipping keep
    calling CM_* directly, exactly as before, whatever provider is chosen.
    Other providers are opt-in for code that asks for them.
  - Client and server must get bit-identical answers, because the client
    predicts with the same queries. A provider's answers depend only on the
    data it loaded and on the query's arguments: no clock, no randomness, and
    no state carried from one query to the next except the temporary box
    model. Its data must be the same on both sides (the map checksum for BSP).
  - Queries keep CM_*'s contract: trace_t, contents masks and
    SURFACE_CLIP_EPSILON, so movement code works unchanged on any provider.

The table is chosen when a map loads, not per call (plan principle 5).
===========================================================================
*/

#ifndef COL_PUBLIC_H
#define COL_PUBLIC_H

#define COL_PROVIDER_API_VERSION	1

typedef struct colProvider_s {
	const char		*name;
	int				apiVersion;		// COL_PROVIDER_API_VERSION

	// models: 0 is the world, 1 and up the inline models; a temporary box
	// or capsule model is valid until the next TempBoxModel call
	clipHandle_t	(*InlineModel)( int index );
	int				(*NumInlineModels)( void );
	clipHandle_t	(*TempBoxModel)( const vec3_t mins, const vec3_t maxs, int capsule );
	void			(*ModelBounds)( clipHandle_t model, vec3_t mins, vec3_t maxs );

	// queries
	int				(*PointContents)( const vec3_t p, clipHandle_t model );
	int				(*TransformedPointContents)( const vec3_t p, clipHandle_t model,
						const vec3_t origin, const vec3_t angles );
	void			(*BoxTrace)( trace_t *results, const vec3_t start, const vec3_t end,
						const vec3_t mins, const vec3_t maxs,
						clipHandle_t model, int brushmask, qboolean capsule );
	void			(*TransformedBoxTrace)( trace_t *results, const vec3_t start, const vec3_t end,
						const vec3_t mins, const vec3_t maxs,
						clipHandle_t model, int brushmask,
						const vec3_t origin, const vec3_t angles, qboolean capsule );

	// solid geometry, for physics: a model is made of convex solids (BSP
	// brushes), each given as the corners of its hull
	int				(*NumSolids)( void );
	// numbers of the model's solids with contents in contentsMask, written
	// to solids (which may be NULL, to count); returns how many there are
	int				(*ModelSolids)( clipHandle_t model, int contentsMask, int *solids, int maxSolids );
	// the corners of a solid; -1 if it has more than maxVerts
	int				(*SolidVertices)( int solid, vec3_t *verts, int maxVerts );
} colProvider_t;

// the provider chosen for the loaded map (always BSP for now)
const colProvider_t	*Col_Provider( void );

// registers col_hash, which hashes the loaded map's collision answers for
// tests (col_hash.c, tests/collision)
void				Col_Init( void );

#endif // COL_PUBLIC_H
