// SPDX-License-Identifier: GPL-2.0-or-later
/*
Quake3e (#143): force-included (-include) into the engine's own files that
bspc links (code/botlib, code/qcommon and bspc_engine.c; see the Makefile).

bspc's own files define functions with the same names as the engine's maths
and winding code (l_math.c, l_poly.c, brushbsp.c's BoxOnPlaneSide), with
other types or other arithmetic. Renaming the engine's copies here means the
engine's collision and botlib code calls the engine's versions (q_math.c,
cm_polylib.c), as it does in the engine, and bspc's code keeps its own.
*/
#ifndef BSPC_ENGINE_NAMES_H
#define BSPC_ENGINE_NAMES_H

// q_math.c
#define AddPointToBounds		E_AddPointToBounds
#define AngleVectors			E_AngleVectors
#define AxisClear				E_AxisClear
#define BoxOnPlaneSide			E_BoxOnPlaneSide	// bspc's takes a plane_t, not a cplane_t
#define ClearBounds				E_ClearBounds
#define _DotProduct				E__DotProduct
#define PlaneFromPoints			E_PlaneFromPoints
#define RadiusFromBounds		E_RadiusFromBounds
#define vec3_origin				E_vec3_origin
#define _VectorAdd				E__VectorAdd
#define _VectorCopy				E__VectorCopy
#define _VectorMA				E__VectorMA
#define VectorNormalize			E_VectorNormalize
#define VectorNormalize2		E_VectorNormalize2
#define _VectorScale			E__VectorScale
#define _VectorSubtract			E__VectorSubtract

// cm_polylib.c
#define BaseWindingForPlane		E_BaseWindingForPlane
#define CheckWinding			E_CheckWinding
#define ChopWinding				E_ChopWinding
#define ChopWindingInPlace		E_ChopWindingInPlace
#define CopyWinding				E_CopyWinding
#define FreeWinding				E_FreeWinding
#define RemoveColinearPoints	E_RemoveColinearPoints
#define WindingBounds			E_WindingBounds
#define WindingCenter			E_WindingCenter
#define WindingOnPlaneSide		E_WindingOnPlaneSide
#define WindingPlane			E_WindingPlane

#endif
