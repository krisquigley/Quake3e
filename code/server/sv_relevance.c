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
 * bsp:      the collision map's PVS and area portals, as the server has
 *           always used them. Its code moved here unchanged from
 *           SV_LinkEntity (sv_world.c) and SV_AddEntitiesVisibleFromPoint
 *           (sv_snapshot.c), quirks included, so snapshots stay
 *           bit-identical.
 * everyone: every linked entity in every snapshot, and every area: what
 *           rollback needs, since every peer simulates everything.
 *
 * sv_relevance chooses one at map load. SV_SaveRelevanceState saves the
 * area portal state (doors) with the provider's own, for rollback (#49).
 */

#include "server.h"

/*
===============
SV_LinkEntityBSP

Finds the clusters and areas the entity's box touches.
===============
*/
#define MAX_TOTAL_ENT_LEAFS		128
qboolean SV_LinkEntityBSP( svEntity_t *ent, const sharedEntity_t *gEnt ) {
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
static void SV_BSP_SetView( svRelView_t *view, int clientNum, const vec3_t origin, byte *areabits, int *areabytes ) {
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
	SV_LinkEntityBSP,
	SV_BSP_SetView,
	SV_BSP_EntityRelevant,
	NULL, NULL, NULL, NULL, NULL		// no state of its own
};


/*
===============
everyone: every entity to every client
===============
*/
static void SV_Everyone_SetView( svRelView_t *view, int clientNum, const vec3_t origin, byte *areabits, int *areabytes ) {
	Com_Memset( view, 0, sizeof( *view ) );
	*areabytes = CM_WriteAreaBits( areabits, -1 );	// every area
}

static qboolean SV_Everyone_EntityRelevant( const svRelView_t *view, const svEntity_t *svEnt ) {
	return qtrue;
}

static const svRelevance_t sv_relevanceEveryone = {
	"everyone",
	RELEVANCE_API_VERSION,
	SV_LinkEntityBSP,		// unlinked outside the world, as for clipping
	SV_Everyone_SetView,
	SV_Everyone_EntityRelevant,
	NULL, NULL, NULL, NULL, NULL
};


static const svRelevance_t *sv_relevanceProviders[] = {
	&sv_relevanceBSP,
	&sv_relevanceEveryone
};

const svRelevance_t	*sv_relevance = &sv_relevanceBSP;
cvar_t				*sv_relevanceName;


/*
===============
SV_InitRelevance

Chooses the provider sv_relevance names for the map being loaded, and
clears its state. Called after the collision map loads and before any
entity links.
===============
*/
void SV_InitRelevance( void ) {
	const char *name;
	int i;

	// a latched change takes effect here
	sv_relevanceName = Cvar_Get( "sv_relevance", "bsp", CVAR_LATCH );
	name = sv_relevanceName->string;

	sv_relevance = &sv_relevanceBSP;
	for ( i = 0; i < (int)ARRAY_LEN( sv_relevanceProviders ); i++ ) {
		if ( !Q_stricmp( name, sv_relevanceProviders[i]->name ) ) {
			sv_relevance = sv_relevanceProviders[i];
			break;
		}
	}
	if ( i == (int)ARRAY_LEN( sv_relevanceProviders ) ) {
		Com_Printf( S_COLOR_YELLOW "sv_relevance: no provider \"%s\", using bsp\n", name );
	}
	if ( sv_relevance != &sv_relevanceBSP ) {
		Com_Printf( "Network relevance: %s\n", sv_relevance->name );
	}
	SV_ClearRelevance();
}


/*
===============
SV_ClearRelevance
===============
*/
void SV_ClearRelevance( void ) {
	if ( sv_relevance->Clear ) {
		sv_relevance->Clear();
	}
}


/*
===============
SV_RelevanceFrame
===============
*/
void SV_RelevanceFrame( void ) {
	if ( sv_relevance->Frame ) {
		sv_relevance->Frame( sv.time );
	}
}


/*
===============
SV_RelevanceStateSize, SV_SaveRelevanceState, SV_RestoreRelevanceState

The area portal state, then the provider's.
===============
*/
static int SV_ProviderStateSize( void ) {
	return sv_relevance->StateSize ? sv_relevance->StateSize() : 0;
}

int SV_RelevanceStateSize( void ) {
	return CM_AreaPortalStateSize() + SV_ProviderStateSize();
}

void SV_SaveRelevanceState( void *buf ) {
	CM_SaveAreaPortalState( buf );
	if ( sv_relevance->SaveState && SV_ProviderStateSize() > 0 ) {
		sv_relevance->SaveState( (byte *)buf + CM_AreaPortalStateSize() );
	}
}

void SV_RestoreRelevanceState( const void *buf ) {
	CM_RestoreAreaPortalState( buf );
	if ( sv_relevance->RestoreState && SV_ProviderStateSize() > 0 ) {
		sv_relevance->RestoreState( (const byte *)buf + CM_AreaPortalStateSize() );
	}
}


/*
===============
SV_RelevanceTest_f

relevance_test: checks, on the running map, what rollback and the
providers need, and prints one line per check for tests/relevance:

  portals   save the relevance state, open a closed door the way the game
            does (CM_AdjustAreaPortalState on the two areas a door
            entity straddles), restore: the areas must connect while it is
            open and not after, and a view's area bits and the saved bytes
            must be as they were.
  view      for each client: how many of the last snapshot's candidates
            (linked, not SVF_NOCLIENT) the provider sends ("everyone": all).
===============
*/
static void SV_RelevanceTest_f( void ) {
	int size, e, i, a1 = -1, a2 = -1;
	byte *saved, *again;
	byte bitsBefore[MAX_MAP_AREA_BYTES], bitsOpen[MAX_MAP_AREA_BYTES], bitsAfter[MAX_MAP_AREA_BYTES];
	int bytesBefore = 0, bytesAfter = 0;
	qboolean connectedOpen, connectedAfter, sameBits, sameBytes;
	svRelView_t view;
	vec3_t origin;

	if ( sv.state != SS_GAME ) {
		Com_Printf( "relevance_test: no map running\n" );
		return;
	}

	// a door: an entity straddling two areas that aren't connected now
	for ( e = 0; e < sv.num_entities; e++ ) {
		const svEntity_t *svEnt = &sv.svEntities[e];
		if ( !SV_GentityNum( e )->r.linked ) {
			continue;
		}
		if ( svEnt->areanum >= 0 && svEnt->areanum2 >= 0 && svEnt->areanum != svEnt->areanum2
			&& !CM_AreasConnected( svEnt->areanum, svEnt->areanum2 ) ) {
			a1 = svEnt->areanum;
			a2 = svEnt->areanum2;
			break;
		}
	}

	if ( a1 < 0 ) {
		Com_Printf( "relevance_test: portals none (no closed door)\n" );
	} else {
		Com_Memset( bitsBefore, 0, sizeof( bitsBefore ) );
		Com_Memset( bitsOpen, 0, sizeof( bitsOpen ) );
		Com_Memset( bitsAfter, 0, sizeof( bitsAfter ) );
		bytesBefore = CM_WriteAreaBits( bitsBefore, a1 );

		size = SV_RelevanceStateSize();
		saved = Z_Malloc( size ? size : 1 );
		again = Z_Malloc( size ? size : 1 );
		SV_SaveRelevanceState( saved );

		CM_AdjustAreaPortalState( a1, a2, qtrue );
		connectedOpen = CM_AreasConnected( a1, a2 );
		CM_WriteAreaBits( bitsOpen, a1 );

		SV_RestoreRelevanceState( saved );
		connectedAfter = CM_AreasConnected( a1, a2 );
		bytesAfter = CM_WriteAreaBits( bitsAfter, a1 );
		SV_SaveRelevanceState( again );

		sameBits = bytesBefore == bytesAfter && !memcmp( bitsBefore, bitsAfter, sizeof( bitsBefore ) );
		sameBytes = !memcmp( saved, again, size );
		Com_Printf( "relevance_test: portals %s (areas %i and %i: open %s, restored %s, area bits %s while open and %s after, state %s)\n",
			connectedOpen && !connectedAfter && sameBits && sameBytes && memcmp( bitsBefore, bitsOpen, sizeof( bitsOpen ) ) ? "ok" : "FAILED",
			a1, a2, connectedOpen ? "connected" : "NOT connected", connectedAfter ? "STILL connected" : "closed",
			memcmp( bitsBefore, bitsOpen, sizeof( bitsOpen ) ) ? "changed" : "UNCHANGED",
			sameBits ? "as saved" : "DIFFERENT", sameBytes ? "as saved" : "DIFFERENT" );
		Z_Free( again );
		Z_Free( saved );
	}

	for ( i = 0; i < sv.maxclients; i++ ) {
		const playerState_t *ps;
		byte bits[MAX_MAP_AREA_BYTES];
		int bytes, linked = 0, relevant = 0;
		if ( svs.clients[i].state < CS_ACTIVE ) {
			continue;
		}
		ps = SV_GameClientNum( i );
		VectorCopy( ps->origin, origin );
		origin[2] += ps->viewheight;
		Com_Memset( bits, 0, sizeof( bits ) );
		sv_relevance->SetView( &view, i, origin, bits, &bytes );
		for ( e = 0; svs.currFrame && e < svs.currFrame->count; e++ ) {
			linked++;
			relevant += sv_relevance->EntityRelevant( &view, &sv.svEntities[ svs.currFrame->ents[e]->number ] ) ? 1 : 0;
		}
		Com_Printf( "relevance_test: view %s client %i relevant %i of %i linked\n", sv_relevance->name, i, relevant, linked );
	}
}


void SV_AddRelevanceCommands( void ) {
	Cmd_AddCommand( "relevance_test", SV_RelevanceTest_f );
}
