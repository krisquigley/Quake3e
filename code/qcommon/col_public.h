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

#define COL_PROVIDER_API_VERSION	2

// what a solid or curve is made of: the shader it came from (a BSP shader
// name; another provider names its own materials), its surface flags and
// contents. Physics chooses a material by it.
typedef struct {
	char			shader[MAX_QPATH];
	int				surfaceFlags;
	int				contents;
} colSurface_t;

typedef struct colProvider_s {
	const char		*name;
	int				apiVersion;		// COL_PROVIDER_API_VERSION

	// models: 0 is the world, 1 and up the inline models; a temporary box
	// is valid until the next temporary box, a temporary capsule until the
	// next temporary capsule (a box traced against a capsule makes a box)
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

	// version 2

	// what a solid is made of; qfalse for no such solid
	qboolean		(*SolidSurface)( int solid, colSurface_t *out );

	// curved surfaces (BSP patches), which have no volume: the collision map
	// splits each into flat pieces (facets) that block from the front. For
	// physics, each piece becomes a convex slab: its face, its edges, and a
	// back face thickness units behind it.
	// numbers of the model's curves with contents in contentsMask, as
	// ModelSolids; the world's are those its leaves list and no submodel
	// owns, which are the ones traces can find
	int				(*ModelCurves)( clipHandle_t model, int contentsMask, int *curves, int maxCurves );
	// how many pieces a curve has (0 for no such curve)
	int				(*CurvePieces)( int curve );
	// the corners of one piece as a slab; -1 if more than maxVerts, 0 for a
	// degenerate piece
	int				(*CurvePieceVertices)( int curve, int piece, float thickness, vec3_t *verts, int maxVerts );
	// what a curve is made of; qfalse for no such curve
	qboolean		(*CurveSurface)( int curve, colSurface_t *out );
} colProvider_t;

// the provider chosen for the loaded map (always BSP for now)
const colProvider_t	*Col_Provider( void );

// registers col_hash, which hashes the loaded map's collision answers for
// tests (col_hash.c, tests/collision)
void				Col_Init( void );

#endif // COL_PUBLIC_H
