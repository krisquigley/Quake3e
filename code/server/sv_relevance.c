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
 * interest: bsp's set, cut to a budget per client by priority (below).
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


/*
===============================================================================

interest: interest management (#170)

The entities BSP would send a client, cut to sv_interestBudget of them per
snapshot by priority, with a priority accumulator per (client, entity), as
Tribes and Halo do. Decisions on #170: priority is distance x type, only
the PVS set is ranked (the anti-wallhack cull stays), players and anything
near the client are always sent, the budget is a cvar (64).

Once per game frame (Frame), for each active client:
  - candidates: linked entities that pass BSP's test from the client's
    view and the snapshot's own filters (SVF_NOCLIENT, SVF_SINGLECLIENT,
    SVF_NOTSINGLECLIENT, SVF_CLIENTMASK); the client's own entity and
    SVF_BROADCAST ones are left to the snapshot code;
  - always sent: players (entity numbers below sv_maxclients), portals
    (SVF_PORTAL, whose camera views depend on them), and anything within
    sv_interestNear units;
  - the rest grow their accumulator by their priority, the type weight
    of their eType (sv_interestWeights) times a distance weight (8 within
    1024 units, 4 within 2048, 2 within 4096, else 1); the budget's worth
    with the highest accumulators are selected, ties to the lower number,
    and a selected entity's accumulator goes back to 0. Every candidate is
    eventually sent: none starves.
Snapshots only read the selection: EntityRelevant passes an entity if BSP
does and it is always sent, selected, or wasn't a candidate this frame
(seen through a portal camera, or linked since).

Everything is integer arithmetic on game state, apart from squared
distances in float from positions already in it: the same on every
machine, and the same whenever the snapshots are built.

===============================================================================
*/
#define INT_MAX_ACCUM		0x40000000
#define INT_MAX_TYPES		32

typedef struct {
	int		accum[MAX_CLIENTS][MAX_GENTITIES];		// priority accumulators
	byte	candidate[MAX_CLIENTS][MAX_GENTITIES / 8];	// ranked this frame
	byte	pass[MAX_CLIENTS][MAX_GENTITIES / 8];		// always sent, or selected
	byte	active[MAX_CLIENTS];						// has a selection
	short	numAlways[MAX_CLIENTS];						// this frame's counts
	short	numRanked[MAX_CLIENTS];
	short	numSelected[MAX_CLIENTS];
} interestState_t;

static interestState_t	sv_int;
static int				sv_intBudget;
static float			sv_intNearSq;
static int				sv_intWeights[INT_MAX_TYPES];

static cvar_t	*sv_interestBudget;
static cvar_t	*sv_interestNear;
static cvar_t	*sv_interestWeights;

#define INT_BIT( set, n )		( ( set )[ ( n ) >> 3 ] & ( 1 << ( ( n ) & 7 ) ) )
#define INT_SET( set, n )		( ( set )[ ( n ) >> 3 ] |= ( 1 << ( ( n ) & 7 ) ) )

/*
sv_interestWeights: the type weight for each eType from 0 up, the last for
every eType from there on. The default follows baseq3's eTypes: general 2,
player 16, item 2, missile 8, mover 4, beam 4, portal 4, speaker 1, push
and teleport triggers 1, invisible 1, grapple 8, team 1, and events (13
and up) 16, since an event entity lives only a few frames.
*/
#define INT_DEFAULT_WEIGHTS	"2 16 2 8 4 4 4 1 1 1 1 8 1 16"

static void SV_Interest_Clear( void ) {
	const char *s;
	int i, n, last = 1;

	Com_Memset( &sv_int, 0, sizeof( sv_int ) );

	// read at map load and map_restart only, so a change mid-game can't make
	// two runs differ
	sv_interestBudget = Cvar_Get( "sv_interestBudget", "64", 0 );
	Cvar_CheckRange( sv_interestBudget, "1", va( "%i", MAX_SNAPSHOT_ENTITIES ), CV_INTEGER );
	Cvar_SetDescription( sv_interestBudget, "With sv_relevance interest: how many entities each snapshot may carry besides players, portals and those within sv_interestNear. Read at map load." );
	sv_interestNear = Cvar_Get( "sv_interestNear", "512", 0 );
	Cvar_CheckRange( sv_interestNear, "0", "8192", CV_INTEGER );
	Cvar_SetDescription( sv_interestNear, "With sv_relevance interest: entities this close to a client (and in its PVS) are always sent. Read at map load." );
	sv_interestWeights = Cvar_Get( "sv_interestWeights", INT_DEFAULT_WEIGHTS, 0 );
	Cvar_SetDescription( sv_interestWeights, "With sv_relevance interest: the priority weight of each entity type (eType) from 0 up; the last applies to every type from there on. Read at map load." );

	sv_intBudget = sv_interestBudget->integer;
	sv_intNearSq = (float)sv_interestNear->integer * (float)sv_interestNear->integer;

	s = sv_interestWeights->string;
	for ( i = 0; i < INT_MAX_TYPES; i++ ) {
		const char *tok = COM_ParseExt( &s, qfalse );
		if ( tok[0] ) {
			n = atoi( tok );
			last = n < 0 ? 0 : ( n > 1000 ? 1000 : n );
		}
		sv_intWeights[i] = last;	// past the list: the last one given
	}
}

static int SV_Interest_DistanceWeight( float distSq ) {
	if ( distSq < 1024.0f * 1024.0f ) {
		return 8;
	}
	if ( distSq < 2048.0f * 2048.0f ) {
		return 4;
	}
	if ( distSq < 4096.0f * 4096.0f ) {
		return 2;
	}
	return 1;
}

// the snapshot's own per-client filters (sv_snapshot.c)
static qboolean SV_Interest_ClientMay( const sharedEntity_t *ent, int clientNum ) {
	if ( ent->r.svFlags & SVF_NOCLIENT ) {
		return qfalse;
	}
	if ( ( ent->r.svFlags & SVF_SINGLECLIENT ) && ent->r.singleClient != clientNum ) {
		return qfalse;
	}
	if ( ( ent->r.svFlags & SVF_NOTSINGLECLIENT ) && ent->r.singleClient == clientNum ) {
		return qfalse;
	}
	if ( ( ent->r.svFlags & SVF_CLIENTMASK ) && ( clientNum >= 32 || ( ~ent->r.singleClient & ( 1 << clientNum ) ) ) ) {
		return qfalse;
	}
	return qtrue;
}

static void SV_Interest_SetView( svRelView_t *view, int clientNum, const vec3_t origin, byte *areabits, int *areabytes ) {
	SV_BSP_SetView( view, clientNum, origin, areabits, areabytes );
	view->interest.clientNum = clientNum;
}

static qboolean SV_Interest_EntityRelevant( const svRelView_t *view, const svEntity_t *svEnt ) {
	const int c = view->interest.clientNum;
	const int e = svEnt - sv.svEntities;

	if ( !SV_BSP_EntityRelevant( view, svEnt ) ) {
		return qfalse;
	}
	if ( c < 0 || c >= MAX_CLIENTS || !sv_int.active[c] || !INT_BIT( sv_int.candidate[c], e ) ) {
		return qtrue;	// not ranked this frame
	}
	return INT_BIT( sv_int.pass[c], e ) ? qtrue : qfalse;
}

static void SV_Interest_Frame( int time ) {
	static int ranked[MAX_GENTITIES];
	int c, e, i, j, n;

	for ( c = 0; c < sv.maxclients && c < MAX_CLIENTS; c++ ) {
		const client_t *cl = &svs.clients[c];
		const playerState_t *ps;
		svRelView_t view;
		byte areabits[MAX_MAP_AREA_BYTES];
		int areabytes, *accum = sv_int.accum[c];
		vec3_t origin;

		Com_Memset( sv_int.candidate[c], 0, sizeof( sv_int.candidate[c] ) );
		Com_Memset( sv_int.pass[c], 0, sizeof( sv_int.pass[c] ) );
		sv_int.active[c] = 0;
		sv_int.numAlways[c] = sv_int.numRanked[c] = sv_int.numSelected[c] = 0;
		if ( cl->state != CS_ACTIVE ) {
			Com_Memset( accum, 0, sizeof( sv_int.accum[c] ) );
			continue;
		}
		sv_int.active[c] = 1;

		// the view the snapshot code uses (SV_BuildClientSnapshot)
		ps = SV_GameClientNum( c );
		VectorCopy( ps->origin, origin );
		origin[2] += ps->viewheight;
		Com_Memset( areabits, 0, sizeof( areabits ) );
		SV_BSP_SetView( &view, c, origin, areabits, &areabytes );

		n = 0;
		for ( e = 0; e < sv.num_entities; e++ ) {
			const sharedEntity_t *ent = SV_GentityNum( e );
			const svEntity_t *svEnt = &sv.svEntities[e];
			vec3_t centre;
			float distSq;

			if ( !ent->r.linked || e == ps->clientNum || ( ent->r.svFlags & SVF_BROADCAST )
				|| !SV_Interest_ClientMay( ent, c ) || !SV_BSP_EntityRelevant( &view, svEnt ) ) {
				accum[e] = 0;
				continue;
			}
			INT_SET( sv_int.candidate[c], e );

			VectorAdd( ent->r.absmin, ent->r.absmax, centre );
			VectorScale( centre, 0.5f, centre );
			VectorSubtract( centre, origin, centre );
			distSq = DotProduct( centre, centre );

			if ( e < sv.maxclients || ( ent->r.svFlags & SVF_PORTAL ) || distSq < sv_intNearSq ) {
				INT_SET( sv_int.pass[c], e );	// always sent
				accum[e] = 0;
				sv_int.numAlways[c]++;
				continue;
			}

			accum[e] += sv_intWeights[ ent->s.eType < 0 ? 0 : ( ent->s.eType >= INT_MAX_TYPES ? INT_MAX_TYPES - 1 : ent->s.eType ) ]
				* SV_Interest_DistanceWeight( distSq );
			if ( accum[e] > INT_MAX_ACCUM ) {
				accum[e] = INT_MAX_ACCUM;
			}
			ranked[n++] = e;
		}

		// the budget's worth with the highest accumulators, ties to the lower
		// number: a partial selection sort, n is at most a few hundred
		for ( i = 0; i < n && i < sv_intBudget; i++ ) {
			int best = i;
			for ( j = i + 1; j < n; j++ ) {
				if ( accum[ ranked[j] ] > accum[ ranked[best] ]
					|| ( accum[ ranked[j] ] == accum[ ranked[best] ] && ranked[j] < ranked[best] ) ) {
					best = j;
				}
			}
			e = ranked[best];
			ranked[best] = ranked[i];
			ranked[i] = e;
			INT_SET( sv_int.pass[c], e );
			accum[e] = 0;
		}
		sv_int.numRanked[c] = n;
		sv_int.numSelected[c] = i;
	}
}


/*
relevance_test's interest checks, on the live state, which is put back
after: the budget holds every frame; every ranked entity is sent within
some number of frames (none starves); and save, 16 frames, restore, 16
frames gives the same state byte for byte.
*/
#define INT_TEST_MAX_FRAMES		4096

static void SV_Interest_Test( void ) {
	interestState_t *saved = Z_Malloc( sizeof( *saved ) );
	interestState_t *after = Z_Malloc( sizeof( *after ) );
	static byte sent[MAX_CLIENTS][MAX_GENTITIES / 8];
	int c, e, f, worst[MAX_CLIENTS], overBudget = 0;
	qboolean same;

	*saved = sv_int;
	Com_Memset( sent, 0, sizeof( sent ) );
	for ( c = 0; c < MAX_CLIENTS; c++ ) {
		worst[c] = -1;
	}

	// none starves: frames until every ranked entity was sent at least once
	for ( f = 1; f <= INT_TEST_MAX_FRAMES; f++ ) {
		qboolean all = qtrue;
		SV_Interest_Frame( sv.time );
		for ( c = 0; c < MAX_CLIENTS; c++ ) {
			if ( !sv_int.active[c] ) {
				continue;
			}
			if ( sv_int.numSelected[c] > sv_intBudget ) {
				overBudget++;
			}
			for ( e = 0; e < MAX_GENTITIES / 8; e++ ) {
				sent[c][e] |= sv_int.pass[c][e];
			}
			if ( worst[c] < 0 ) {
				for ( e = 0; e < MAX_GENTITIES; e++ ) {
					if ( INT_BIT( sv_int.candidate[c], e ) && !INT_BIT( sent[c], e ) ) {
						break;
					}
				}
				if ( e == MAX_GENTITIES ) {
					worst[c] = f;
				} else {
					all = qfalse;
				}
			}
		}
		if ( all ) {
			break;
		}
	}

	// save, run, restore, run
	sv_int = *saved;
	for ( f = 0; f < 16; f++ ) {
		SV_Interest_Frame( sv.time );
	}
	*after = sv_int;
	sv_int = *saved;
	for ( f = 0; f < 16; f++ ) {
		SV_Interest_Frame( sv.time );
	}
	same = !memcmp( after, &sv_int, sizeof( sv_int ) );
	sv_int = *saved;

	for ( c = 0; c < MAX_CLIENTS; c++ ) {
		if ( !saved->active[c] ) {
			continue;
		}
		Com_Printf( "relevance_test: interest client %i ranked %i always %i selected %i budget %i starve %s (all sent within %i frames) over %i restore %s\n",
			c, saved->numRanked[c], saved->numAlways[c], saved->numSelected[c], sv_intBudget,
			worst[c] > 0 ? "none" : "SOME", worst[c], overBudget, same ? "ok" : "FAILED" );
	}
	Z_Free( after );
	Z_Free( saved );
}

static int SV_Interest_StateSize( void ) {
	return sizeof( sv_int );
}

static void SV_Interest_SaveState( void *buf ) {
	Com_Memcpy( buf, &sv_int, sizeof( sv_int ) );
}

static void SV_Interest_RestoreState( const void *buf ) {
	Com_Memcpy( &sv_int, buf, sizeof( sv_int ) );
}

static const svRelevance_t sv_relevanceInterest = {
	"interest",
	RELEVANCE_API_VERSION,
	SV_LinkEntityBSP,
	SV_Interest_SetView,
	SV_Interest_EntityRelevant,
	SV_Interest_Clear,
	SV_Interest_Frame,
	SV_Interest_StateSize,
	SV_Interest_SaveState,
	SV_Interest_RestoreState
};


static const svRelevance_t *sv_relevanceProviders[] = {
	&sv_relevanceBSP,
	&sv_relevanceEveryone,
	&sv_relevanceInterest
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
  interest  with sv_relevance interest, for each client: this frame's
            counts, whether every ranked entity is sent within some frames,
            whether the budget held, and whether save, run, restore, run
            gives the same state (SV_Interest_Test).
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

	if ( sv_relevance == &sv_relevanceInterest ) {
		SV_Interest_Test();
	}
}


void SV_AddRelevanceCommands( void ) {
	Cmd_AddCommand( "relevance_test", SV_RelevanceTest_f );
}
