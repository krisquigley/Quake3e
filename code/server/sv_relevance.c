/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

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
 * sv_relevance.c -- network relevance providers (server.h, #42)
 *
 * The BSP provider: the collision map's PVS and area portals, as the
 * server has always used them. Its code moved here unchanged from
 * SV_LinkEntity (sv_world.c) and SV_AddEntitiesVisibleFromPoint
 * (sv_snapshot.c), quirks included, so snapshots stay bit-identical.
 */

#include "server.h"

/*
===============
SV_BSP_LinkEntity

Finds the clusters and areas the entity's box touches.
===============
*/
#define MAX_TOTAL_ENT_LEAFS		128
static qboolean SV_BSP_LinkEntity( svEntity_t *ent, const sharedEntity_t *gEnt ) {
	int			leafs[MAX_TOTAL_ENT_LEAFS];
	int			cluster;
	int			num_leafs;
	int			i;
	int			area;
	int			lastLeaf;

	// link to PVS leafs
	ent->numClusters = 0;
	ent->lastCluster = 0;
	ent->areanum = -1;
	ent->areanum2 = -1;

	//get all leafs, including solids
	num_leafs = CM_BoxLeafnums( gEnt->r.absmin, gEnt->r.absmax,
		leafs, MAX_TOTAL_ENT_LEAFS, &lastLeaf );

	// if none of the leafs were inside the map, the
	// entity is outside the world and can be considered unlinked
	if ( !num_leafs ) {
		return qfalse;
	}

	// set areas, even from clusters that don't fit in the entity array
	for (i=0 ; i<num_leafs ; i++) {
		area = CM_LeafArea (leafs[i]);
		if (area != -1) {
			// doors may legally straggle two areas,
			// but nothing should ever need more than that
			if (ent->areanum != -1 && ent->areanum != area) {
				if (ent->areanum2 != -1 && ent->areanum2 != area && sv.state == SS_LOADING) {
					Com_DPrintf ("Object %i touching 3 areas at %f %f %f\n",
					gEnt->s.number,
					gEnt->r.absmin[0], gEnt->r.absmin[1], gEnt->r.absmin[2]);
				}
				ent->areanum2 = area;
			} else {
				ent->areanum = area;
			}
		}
	}

	// store as many explicit clusters as we can
	ent->numClusters = 0;
	for (i=0 ; i < num_leafs ; i++) {
		cluster = CM_LeafCluster( leafs[i] );
		if ( cluster != -1 ) {
			ent->clusternums[ent->numClusters++] = cluster;
			if ( ent->numClusters == MAX_ENT_CLUSTERS ) {
				break;
			}
		}
	}

	// store off a last cluster if we need to
	if ( i != num_leafs ) {
		ent->lastCluster = CM_LeafCluster( lastLeaf );
	}

	return qtrue;
}


/*
===============
SV_BSP_SetView
===============
*/
static void SV_BSP_SetView( svRelView_t *view, const vec3_t origin, byte *areabits, int *areabytes ) {
	int		leafnum;
	int		clientcluster;

	leafnum = CM_PointLeafnum (origin);
	view->bsp.area = CM_LeafArea (leafnum);
	clientcluster = CM_LeafCluster (leafnum);

	// calculate the visible areas
	*areabytes = CM_WriteAreaBits( areabits, view->bsp.area );

	view->bsp.pvs = CM_ClusterPVS (clientcluster);
}


/*
===============
SV_BSP_EntityRelevant

The overflow test below (clusters past MAX_ENT_CLUSTERS, from the entity's
last stored cluster up to lastCluster) is as id wrote it: it drops an entity
seen only in lastCluster itself and keeps one seen in none of them. Fixing
it would change which entities are sent, so it is kept.
===============
*/
static qboolean SV_BSP_EntityRelevant( const svRelView_t *view, const svEntity_t *svEnt ) {
	const byte	*bitvector;
	int		i, l;

	// ignore if not touching a PV leaf
	// check area
	if ( !CM_AreasConnected( view->bsp.area, svEnt->areanum ) ) {
		// doors can legally straddle two areas, so
		// we may need to check another one
		if ( !CM_AreasConnected( view->bsp.area, svEnt->areanum2 ) ) {
			return qfalse;		// blocked by a door
		}
	}

	bitvector = view->bsp.pvs;

	// check individual leafs
	if ( !svEnt->numClusters ) {
		return qfalse;
	}
	l = 0;
	for ( i=0 ; i < svEnt->numClusters ; i++ ) {
		l = svEnt->clusternums[i];
		if ( bitvector[l >> 3] & (1 << (l&7) ) ) {
			break;
		}
	}

	// if we haven't found it to be visible,
	// check overflow clusters that couldn't be stored
	if ( i == svEnt->numClusters ) {
		if ( svEnt->lastCluster ) {
			for ( ; l <= svEnt->lastCluster ; l++ ) {
				if ( bitvector[l >> 3] & (1 << (l&7) ) ) {
					break;
				}
			}
			if ( l == svEnt->lastCluster ) {
				return qfalse;	// not visible
			}
		} else {
			return qfalse;
		}
	}

	return qtrue;
}


static const svRelevance_t sv_relevanceBSP = {
	"bsp",
	RELEVANCE_API_VERSION,
	SV_BSP_LinkEntity,
	SV_BSP_SetView,
	SV_BSP_EntityRelevant
};

const svRelevance_t *sv_relevance = &sv_relevanceBSP;
