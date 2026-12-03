/*
===========================================================================
The BSP collision provider (col_public.h): the collision map in cm_*.c,
unchanged. Its entries are the CM_* functions themselves, so a query through
the provider runs the same code as a legacy call and gives the same answer.
===========================================================================
*/

#include "q_shared.h"
#include "qcommon.h"
#include "cm_public.h"
#include "col_public.h"

static qboolean ColBSP_SolidSurface( int solid, colSurface_t *out ) {
	Com_Memset( out, 0, sizeof( *out ) );
	return CM_BrushSurface( solid, out->shader, sizeof( out->shader ), &out->surfaceFlags, &out->contents );
}

static qboolean ColBSP_CurveSurface( int curve, colSurface_t *out ) {
	Com_Memset( out, 0, sizeof( *out ) );
	return CM_PatchSurface( curve, out->shader, sizeof( out->shader ), &out->surfaceFlags, &out->contents );
}

static const colProvider_t col_bsp = {
	"bsp",
	COL_PROVIDER_API_VERSION,

	CM_InlineModel,
	CM_NumInlineModels,
	CM_TempBoxModel,
	CM_ModelBounds,

	CM_PointContents,
	CM_TransformedPointContents,
	CM_BoxTrace,
	CM_TransformedBoxTrace,

	CM_NumBrushes,
	CM_ModelBrushes,
	CM_BrushVertices,
	ColBSP_SolidSurface,
	CM_ModelPatches,
	CM_PatchFacets,
	CM_PatchFacetVertices,
	ColBSP_CurveSurface
};


const colProvider_t *Col_Provider( void ) {
	return &col_bsp;
}
