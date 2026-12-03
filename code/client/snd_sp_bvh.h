/*
===========================================================================
This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
/*
 * snd_sp_bvh.h -- a bounding volume hierarchy over the triangles of the
 * sound geometry (snd_geometry.c), for the legs of the image sources' paths
 * (#16) and the rays of the diffuse tracer (#17, snd_tracer.c)
 *
 * The legs are tested against the same faces that reflect, which the
 * collision brushes (clip and detail brushes) are not. A built tree is
 * read-only, so any thread may test segments against it; it needs no other
 * code of the engine.
 */

#ifndef SND_SP_BVH_H
#define SND_SP_BVH_H

#include "../qcommon/q_shared.h"

typedef struct bvhTree_s bvhTree_t;

// a copy of the triangles; NULL when there are none
bvhTree_t	*BVH_Build( const vec3_t *verts, const int (*tris)[3], int numTris );
void		BVH_Free( bvhTree_t **tree );
// whether a triangle (either side) crosses the segment from start to end,
// leaving out margin units at each end
qboolean	BVH_Blocked( const bvhTree_t *tree, const vec3_t start, const vec3_t end, float margin );
// the fraction of the way from start to end of the nearest crossing, 1 for none
float		BVH_Trace( const bvhTree_t *tree, const vec3_t start, const vec3_t end );
// the same, and which triangle (its number in BVH_Build's) is crossed; -1 for none
float		BVH_TraceTri( const bvhTree_t *tree, const vec3_t start, const vec3_t end, int *tri );
// the memory the tree holds
size_t		BVH_Bytes( const bvhTree_t *tree );
int			BVH_NumNodes( const bvhTree_t *tree );
int			BVH_Depth( const bvhTree_t *tree );

#endif
