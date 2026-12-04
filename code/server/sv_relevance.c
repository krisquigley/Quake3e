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
 * interest: bsp's set, with new states for a budget of them per client
 *           and frame, by priority, and the rest as last sent (below).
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


static const svRelevance_t sv_relevanceInterest;

/*
===============================================================================

interest: interest management (#170)

Every entity bsp would send a client is still in its snapshot: Q3 reads an
entity missing from a snapshot as removed, so leaving one out would make it
blink, restart its loop sound and lose its events. What the budget limits
is how many of them get a new state: the rest go out with the state the
client was last sent, which delta-compresses to nothing. Decisions on #170:
priority is distance x type, only the PVS set is ranked (the anti-wallhack
cull stays), players and anything near the client are always updated, and
the budget is a cvar (64).

Once per game frame (Frame), for each active client, with a priority
accumulator per (client, entity), as Tribes and Halo do:
  - candidates: linked entities that pass bsp's test from the client's
    view and the snapshot's own filters (SVF_NOCLIENT, SVF_SINGLECLIENT,
    SVF_NOTSINGLECLIENT, SVF_CLIENTMASK, for the player whose view it is);
    the client's own entity and SVF_BROADCAST ones are left out, and so
    always updated;
  - always updated: players (entity numbers below sv_maxclients), portals
    (SVF_PORTAL), entities with an event (s.event, or an eType from
    sv_interestEvents up: temporary event entities), and anything within
    sv_interestNear units;
  - the rest grow their accumulator by their priority, the type weight
    of their eType (sv_interestWeights) times a distance weight (8 within
    1024 units, 4 within 2048, 2 within 4096, else 1); the budget's worth
    with the highest accumulators are selected, ties to the lower number,
    and a selected entity's accumulator goes back to 0. Every candidate is
    eventually selected: none starves.
That state is game state: integer arithmetic on positions already in it
(distances in whole units),
the same on every machine, hashed (R lines) and saved for rollback.

The snapshots (SV_InterestSnapshotStates) depend on when they are built,
as they always have. An entity selected or always updated on any frame
since the client's last snapshot is due, and gets its current state;
another one that was in the client's last snapshot keeps the state it went
out with, unless what it is, how it moves (trajectory types) or its event
changed. That state is a pointer into the shared snapshot storage, which
is reused: the client frame's frameNum is lowered to the oldest storage it
points into, so the frame stops being a delta base (sv_snapshot.c, "out of
date frame") before that storage is. A kept state is refreshed once it is
half the storage's live history old, less the client's ack lag, and
nothing is held for a client whose acks lag beyond that (see
SV_InterestSnapshotStates): a held frame that went out of date before its
ack would cost a full snapshot. Players and portals are never held. The entity a client stands on is always updated, for
its prediction.

active[] follows the connection (CS_ACTIVE), close to but not the same as
the game's own view of the client.

===============================================================================
*/
#define INT_MAX_ACCUM		0x40000000
#define INT_MAX_TYPES		32

typedef struct {
	int		accum[MAX_CLIENTS][MAX_GENTITIES];		// priority accumulators
	byte	candidate[MAX_CLIENTS][MAX_GENTITIES / 8];	// ranked this frame
	byte	pass[MAX_CLIENTS][MAX_GENTITIES / 8];		// updated this frame: always, or selected
	byte	active[MAX_CLIENTS];						// has a selection
	short	numAlways[MAX_CLIENTS];						// this frame's counts
	short	numRanked[MAX_CLIENTS];
	short	numSelected[MAX_CLIENTS];
} interestState_t;

// what each client was last sent: network history, not game state, so
// neither hashed nor saved
typedef struct {
	const entityState_t	*state;		// in svs.snapshotEntities
	int					frameNum;	// the snapshot storage frame it is in
	int					build;		// the client's snapshot it was last in
	unsigned int		check;		// a hash of *state when it was sent
} interestSent_t;

static interestState_t	sv_int;
static interestSent_t	sv_intSent[MAX_CLIENTS][MAX_GENTITIES];
static int				sv_intBuild[MAX_CLIENTS];					// snapshots built, from 1
static byte				sv_intDue[MAX_CLIENTS][MAX_GENTITIES / 8];	// updated since the last snapshot
static int				sv_intBudget;
static int				sv_intEvents;
static int64_t			sv_intNearSq;
static int				sv_intOverwritten;		// held states found changed: a bug
static int				sv_intWeights[INT_MAX_TYPES];

static cvar_t	*sv_interestBudget;
static cvar_t	*sv_interestNear;
static cvar_t	*sv_interestWeights;
static cvar_t	*sv_interestEvents;

// the parameters the game passed to trap_SetRelevance_KQ (SV_SetGameRelevance):
// each one given replaces its cvar for the map; -1 or "" = the cvar's
typedef struct {
	int		budget;
	int		nearDist;
	int		events;
	char	weights[MAX_STRING_CHARS];	// as sv_interestWeights: separated by spaces
} interestParams_t;

static interestParams_t	sv_intGame = { -1, -1, -1, "" };

#define INT_BIT( set, n )		( ( set )[ ( n ) >> 3 ] & ( 1 << ( ( n ) & 7 ) ) )
#define INT_SET( set, n )		( ( set )[ ( n ) >> 3 ] |= ( 1 << ( ( n ) & 7 ) ) )

/*
sv_interestWeights: the type weight for each eType from 0 up, the last for
every eType from there on, at least 1. The default follows baseq3's eTypes:
general 2, player 16, item 2, missile 8, mover 4, beam 4, portal 4, speaker
1, push and teleport triggers 1, invisible 1, grapple 8, team 1. Events
(sv_interestEvents, baseq3's ET_EVENTS, 13) are always updated.
*/
#define INT_DEFAULT_WEIGHTS	"2 16 2 8 4 4 4 1 1 1 1 8 1"

static void SV_Interest_ForgetClient( int c ) {
	Com_Memset( sv_intSent[c], 0, sizeof( sv_intSent[c] ) );
	Com_Memset( sv_intDue[c], 0, sizeof( sv_intDue[c] ) );
	sv_intBuild[c] = 1;		// a forgotten entry (build 0) is never the last snapshot
}

static void SV_Interest_Clear( void ) {
	const char *s;
	int i, n, last = 1;

	Com_Memset( &sv_int, 0, sizeof( sv_int ) );
	for ( i = 0; i < MAX_CLIENTS; i++ ) {
		SV_Interest_ForgetClient( i );
	}

	// read at map load and map_restart only, so a change mid-game can't make
	// two runs differ
	sv_interestBudget = Cvar_Get( "sv_interestBudget", "64", 0 );
	Cvar_CheckRange( sv_interestBudget, "1", va( "%i", MAX_GENTITIES ), CV_INTEGER );
	Cvar_SetDescription( sv_interestBudget, "With sv_relevance interest: how many entities each game frame may update per client, besides players, portals, events and those within sv_interestNear. The rest keep the state the client last got. Read at map load." );
	sv_interestNear = Cvar_Get( "sv_interestNear", "512", 0 );
	Cvar_CheckRange( sv_interestNear, "0", "8192", CV_INTEGER );
	Cvar_SetDescription( sv_interestNear, "With sv_relevance interest: entities this close to a client (and in its PVS) are always updated. Read at map load." );
	sv_interestWeights = Cvar_Get( "sv_interestWeights", INT_DEFAULT_WEIGHTS, 0 );
	Cvar_SetDescription( sv_interestWeights, "With sv_relevance interest: the priority weight (1 to 1000) of each entity type (eType) from 0 up; the last applies to every type from there on. Read at map load." );
	sv_interestEvents = Cvar_Get( "sv_interestEvents", "13", 0 );
	Cvar_CheckRange( sv_interestEvents, "0", "1024", CV_INTEGER );
	Cvar_SetDescription( sv_interestEvents, "With sv_relevance interest: the first event eType (the game's ET_EVENTS): entities of this type and up, and any with an event, are always updated. Read at map load." );

	sv_intBudget = sv_intGame.budget >= 0 ? sv_intGame.budget : sv_interestBudget->integer;
	sv_intEvents = sv_intGame.events >= 0 ? sv_intGame.events : sv_interestEvents->integer;
	n = sv_intGame.nearDist >= 0 ? sv_intGame.nearDist : sv_interestNear->integer;
	sv_intNearSq = (int64_t)n * n;
	sv_intOverwritten = 0;

	s = sv_intGame.weights[0] ? sv_intGame.weights : sv_interestWeights->string;
	for ( i = 0; i < INT_MAX_TYPES; i++ ) {
		const char *tok = COM_ParseExt( &s, qfalse );
		if ( tok[0] ) {
			n = atoi( tok );
			// 0 would never grow, and ties would starve the higher numbers
			last = n < 1 ? 1 : ( n > 1000 ? 1000 : n );
		}
		sv_intWeights[i] = last;	// past the list: the last one given
	}
}

static int SV_Interest_DistanceWeight( int64_t distSq ) {
	if ( distSq < 1024 * 1024 ) {
		return 8;
	}
	if ( distSq < 2048 * 2048 ) {
		return 4;
	}
	if ( distSq < 4096 * 4096 ) {
		return 2;
	}
	return 1;
}

// the snapshot's own per-client filters (sv_snapshot.c), for the player
// whose view the snapshot shows: a spectator's followed player
static qboolean SV_Interest_ClientMay( const sharedEntity_t *ent, int viewNum ) {
	if ( ent->r.svFlags & SVF_NOCLIENT ) {
		return qfalse;
	}
	if ( ( ent->r.svFlags & SVF_SINGLECLIENT ) && ent->r.singleClient != viewNum ) {
		return qfalse;
	}
	if ( ( ent->r.svFlags & SVF_NOTSINGLECLIENT ) && ent->r.singleClient == viewNum ) {
		return qfalse;
	}
	if ( ( ent->r.svFlags & SVF_CLIENTMASK ) && ( viewNum >= 32 || ( ~ent->r.singleClient & ( 1 << viewNum ) ) ) ) {
		return qfalse;
	}
	return qtrue;
}

// the selection's order: higher accumulator first, then lower number
static const int *sv_intSortAccum;

static int SV_Interest_Compare( const void *a, const void *b ) {
	const int ea = *(const int *)a, eb = *(const int *)b;
	if ( sv_intSortAccum[ea] != sv_intSortAccum[eb] ) {
		return sv_intSortAccum[ea] > sv_intSortAccum[eb] ? -1 : 1;
	}
	return ea - eb;
}

static void SV_Interest_Frame( int time ) {
	static int ranked[MAX_GENTITIES];
	int c, e, i, n;

	for ( c = 0; c < sv.maxclients && c < MAX_CLIENTS; c++ ) {
		const client_t *cl = &svs.clients[c];
		const playerState_t *ps;
		svRelView_t view;
		int leafnum, *accum = sv_int.accum[c];
		vec3_t origin;

		Com_Memset( sv_int.candidate[c], 0, sizeof( sv_int.candidate[c] ) );
		Com_Memset( sv_int.pass[c], 0, sizeof( sv_int.pass[c] ) );
		sv_int.active[c] = 0;
		sv_int.numAlways[c] = sv_int.numRanked[c] = sv_int.numSelected[c] = 0;
		if ( cl->state != CS_ACTIVE ) {
			Com_Memset( accum, 0, sizeof( sv_int.accum[c] ) );
			if ( sv_intBuild[c] != 1 ) {
				SV_Interest_ForgetClient( c );
			}
			continue;
		}
		sv_int.active[c] = 1;

		// the view the snapshot code uses (SV_BuildClientSnapshot), as
		// SV_BSP_SetView without the area bits
		ps = SV_GameClientNum( c );
		VectorCopy( ps->origin, origin );
		origin[2] += ps->viewheight;
		leafnum = CM_PointLeafnum( origin );
		view.bsp.area = CM_LeafArea( leafnum );
		view.bsp.pvs = CM_ClusterPVS( CM_LeafCluster( leafnum ) );

		n = 0;
		for ( e = 0; e < sv.num_entities; e++ ) {
			const sharedEntity_t *ent = SV_GentityNum( e );
			const svEntity_t *svEnt = &sv.svEntities[e];
			int64_t d, distSq;
			int k;

			if ( !ent->r.linked || e == ps->clientNum || ( ent->r.svFlags & SVF_BROADCAST )
				|| !SV_Interest_ClientMay( ent, ps->clientNum ) || !SV_BSP_EntityRelevant( &view, svEnt ) ) {
				accum[e] = 0;
				continue;
			}
			INT_SET( sv_int.candidate[c], e );

			// in whole units and integers: no float rounding, whatever the
			// compiler flags (MinGW builds use -ffast-math)
			distSq = 0;
			for ( k = 0; k < 3; k++ ) {
				d = ( (int64_t)(int)ent->r.absmin[k] + (int)ent->r.absmax[k] ) / 2 - (int)origin[k];
				distSq += d * d;
			}

			if ( e < sv.maxclients || ( ent->r.svFlags & SVF_PORTAL ) || ent->s.event || e == ps->groundEntityNum
				|| ent->s.eType >= sv_intEvents || distSq < sv_intNearSq ) {
				INT_SET( sv_int.pass[c], e );	// always updated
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
		// number: a total order, so any sort gives the same selection
		if ( n > sv_intBudget ) {
			sv_intSortAccum = accum;
			qsort( ranked, n, sizeof( ranked[0] ), SV_Interest_Compare );
		}
		for ( i = 0; i < n && i < sv_intBudget; i++ ) {
			INT_SET( sv_int.pass[c], ranked[i] );
			accum[ ranked[i] ] = 0;
		}
		sv_int.numRanked[c] = n;
		sv_int.numSelected[c] = i;

		// due until the client's next snapshot
		for ( i = 0; i < MAX_GENTITIES / 8; i++ ) {
			sv_intDue[c][i] |= sv_int.pass[c][i];
		}
	}
}


/*
===============
SV_InterestSnapshotStates

For SV_BuildClientSnapshot, once a client's frame has its entities and
their current states: with sv_relevance interest, an entity that isn't due
keeps the state the client was last sent (see above).
===============
*/
static unsigned int SV_Interest_Check( const entityState_t *s ) {
	const byte *p = (const byte *)s;
	unsigned int h = 2166136261u;
	int i;
	for ( i = 0; i < (int)sizeof( *s ); i++ ) {
		h = ( h ^ p[i] ) * 16777619u;
	}
	return h;
}

// whether the client can be left with what it has: only the same thing,
// with the same kinds of trajectory and no new event. A trajectory restarted
// with the same type (a train turning a corner) can be held until the
// entity is next due: only far entities are held, and only briefly
static qboolean SV_Interest_CanHold( const entityState_t *held, const entityState_t *now ) {
	return held->number == now->number && held->eType == now->eType && held->eType < sv_intEvents
		&& held->modelindex == now->modelindex && held->pos.trType == now->pos.trType
		&& held->apos.trType == now->apos.trType && held->event == now->event && !now->event;
}

void SV_InterestSnapshotStates( int clientNum, clientSnapshot_t *frame ) {
	const int c = clientNum;
	int i, build, keep;

	if ( sv_relevance != &sv_relevanceInterest || c < 0 || c >= MAX_CLIENTS || !svs.currFrame ) {
		return;
	}
	build = ++sv_intBuild[c];
	// Reading a held state is always safe: it is held only while its storage
	// frame is at or after lastValidFrame, storage is released oldest first,
	// the frame is written (and a bot's read) before the next storage frame
	// is built, and a frame stamped with old storage stops being a delta base
	// once lastValidFrame passes it. What keep limits is cost: a held frame
	// that goes out of date before the client acks it means a full snapshot.
	// So hold for at most half the storage's live history (shorter when many
	// entities fill it), less the storage frames the client's acks lag by
	// (and a margin of 8), and not at all while its last ack is out of date.
	{
		const client_t *cl = &svs.clients[c];
		const int history = svs.currFrame->frameNum - svs.lastValidFrame;
		const clientSnapshot_t *acked = &cl->frames[ cl->messageAcknowledge & PACKET_MASK ];
		int lag;

		if ( cl->netchan.remoteAddress.type == NA_BOT ) {
			lag = 0;	// reads its frame before the next storage frame
		} else if ( cl->netchan.outgoingSequence - cl->messageAcknowledge >= PACKET_BACKUP - 3
			|| acked->frameNum - svs.lastValidFrame < 0 ) {
			lag = history;	// no delta base now: hold nothing
		} else {
			lag = svs.currFrame->frameNum - acked->frameNum;
		}
		keep = history - lag - 8;
		if ( keep > history / 2 ) {
			keep = history / 2;
		}
	}
	for ( i = 0; i < frame->num_entities; i++ ) {
		const int e = frame->ents[i]->number;
		interestSent_t *sent;

		if ( e < 0 || e >= MAX_GENTITIES ) {
			continue;
		}
		sent = &sv_intSent[c][e];
		if ( keep > 0 && sv_int.active[c] && INT_BIT( sv_int.candidate[c], e ) && !INT_BIT( sv_intDue[c], e )
			&& e >= sv.maxclients && !( SV_GentityNum( e )->r.svFlags & SVF_PORTAL )
			&& sent->build == build - 1 && sent->state
			&& sent->frameNum - svs.lastValidFrame >= 0
			&& svs.currFrame->frameNum - sent->frameNum < keep ) {
			if ( com_developer->integer && SV_Interest_Check( sent->state ) != sent->check ) {
				// the storage was reused under it: the argument above says it
				// can't be; developer builds check it
				sv_intOverwritten++;
				Com_Printf( S_COLOR_YELLOW "relevance interest: held state of entity %i overwritten (%i)\n", e, sv_intOverwritten );
				sent->state = NULL;
			} else if ( SV_Interest_CanHold( sent->state, frame->ents[i] ) ) {
				// keep what the client has
				frame->ents[i] = (entityState_t *)sent->state;
				if ( sent->frameNum - frame->frameNum < 0 ) {
					frame->frameNum = sent->frameNum;
				}
				sent->build = build;
				continue;
			}
		}
		sent->state = frame->ents[i];
		sent->frameNum = svs.currFrame->frameNum;
		sent->check = com_developer->integer ? SV_Interest_Check( sent->state ) : 0;
		sent->build = build;
	}
	Com_Memset( sv_intDue[c], 0, sizeof( sv_intDue[c] ) );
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


/*
relevance_test's interest checks, on the live state, which is put back
after: the budget holds every frame; every ranked entity is updated within
some number of frames (none starves) when the client gets a snapshot every
frame, every 2nd and every 3rd; and save, 16 frames, restore, 16 frames
gives the same state byte for byte.
*/
#define INT_TEST_MAX_FRAMES		4096

static void SV_Interest_Test( void ) {
	interestState_t *saved = Z_Malloc( sizeof( *saved ) );
	interestState_t *after = Z_Malloc( sizeof( *after ) );
	static byte sent[MAX_CLIENTS][MAX_GENTITIES / 8], due[MAX_CLIENTS][MAX_GENTITIES / 8];
	static byte savedDue[MAX_CLIENTS][MAX_GENTITIES / 8];
	int c, e, f, every, worst[MAX_CLIENTS], within[MAX_CLIENTS], overBudget = 0;
	qboolean same;

	*saved = sv_int;
	Com_Memcpy( savedDue, sv_intDue, sizeof( savedDue ) );
	for ( c = 0; c < MAX_CLIENTS; c++ ) {
		worst[c] = 0;
	}

	// none starves: frames until every ranked entity was updated at least
	// once, with a snapshot every `every` frames
	for ( every = 1; every <= 3; every++ ) {
		sv_int = *saved;
		Com_Memset( sent, 0, sizeof( sent ) );
		Com_Memset( due, 0, sizeof( due ) );
		for ( c = 0; c < MAX_CLIENTS; c++ ) {
			within[c] = -1;
		}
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
					due[c][e] |= sv_int.pass[c][e];
					if ( f % every == 0 ) {
						sent[c][e] |= due[c][e];
						due[c][e] = 0;
					}
				}
				if ( within[c] < 0 ) {
					for ( e = 0; e < MAX_GENTITIES; e++ ) {
						if ( INT_BIT( sv_int.candidate[c], e ) && !INT_BIT( sent[c], e ) ) {
							break;
						}
					}
					if ( e == MAX_GENTITIES ) {
						within[c] = f;
					} else {
						all = qfalse;
					}
				}
			}
			if ( all ) {
				break;
			}
		}
		for ( c = 0; c < MAX_CLIENTS; c++ ) {
			if ( within[c] < 0 || worst[c] < 0 ) {
				worst[c] = -1;
			} else if ( within[c] > worst[c] ) {
				worst[c] = within[c];
			}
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
	Com_Memcpy( sv_intDue, savedDue, sizeof( savedDue ) );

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

static const svRelevance_t sv_relevanceInterest = {
	"interest",
	RELEVANCE_API_VERSION,
	SV_LinkEntityBSP,
	SV_BSP_SetView,			// every entity bsp sends: only states are cut
	SV_BSP_EntityRelevant,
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

// the one sv_relevance chose at map load, and whether the game module has
// replaced it with trap_SetRelevance_KQ (SV_SetGameRelevance)
static const svRelevance_t	*sv_relevanceMap = &sv_relevanceBSP;
static qboolean				sv_relevanceByGame;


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

	// a new module chooses afresh, even if the last one's shutdown failed
	// before SV_EndGameRelevance
	sv_relevanceByGame = qfalse;
	sv_intGame.budget = sv_intGame.nearDist = sv_intGame.events = -1;
	sv_intGame.weights[0] = '\0';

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
	sv_relevanceMap = sv_relevance;
	SV_ClearRelevance();
}


/*
===============
SV_Relevance_ParseInt

A whole decimal number from min to max, and nothing else.
===============
*/
static qboolean SV_Relevance_ParseInt( const char *s, int min, int max, int *out ) {
	int n = 0, digits = 0;

	for ( ; *s >= '0' && *s <= '9'; s++, digits++ ) {
		if ( digits >= 9 ) {
			return qfalse;		// beyond any range here, and int's
		}
		n = n * 10 + ( *s - '0' );
	}
	if ( !digits || *s || n < min || n > max ) {
		return qfalse;
	}
	*out = n;
	return qtrue;
}


/*
===============
SV_Relevance_ParseInterest

trap_SetRelevance_KQ's parameters for interest: words "name=value"
separated by spaces, each name at most once, any of

  budget=N     1 to MAX_GENTITIES     sv_interestBudget
  near=N       0 to 8192              sv_interestNear
  events=N     0 to 1024              sv_interestEvents
  weights=A,B  1 to 1000 each, at most INT_MAX_TYPES of them, separated by
               commas                 sv_interestWeights

A name left out keeps its cvar. Anything else fails, and *out is then
not to be used.
===============
*/
static qboolean SV_Relevance_ParseInterest( const char *params, interestParams_t *out ) {
	char word[MAX_STRING_CHARS], num[16];
	const char *p = params;
	int len, n, i, count;

	out->budget = out->nearDist = out->events = -1;
	out->weights[0] = '\0';

	while ( 1 ) {
		const char *value;

		while ( *p == ' ' || *p == '\t' ) {
			p++;
		}
		if ( !*p ) {
			return qtrue;
		}
		for ( len = 0; p[len] && p[len] != ' ' && p[len] != '\t'; len++ ) {
			if ( len >= (int)sizeof( word ) - 1 ) {
				return qfalse;
			}
			word[len] = p[len];
		}
		word[len] = '\0';
		p += len;

		value = strchr( word, '=' );
		if ( !value ) {
			return qfalse;
		}
		word[value - word] = '\0';
		value++;

		if ( !Q_stricmp( word, "budget" ) ) {
			if ( out->budget >= 0 || !SV_Relevance_ParseInt( value, 1, MAX_GENTITIES, &out->budget ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( word, "near" ) ) {
			if ( out->nearDist >= 0 || !SV_Relevance_ParseInt( value, 0, 8192, &out->nearDist ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( word, "events" ) ) {
			if ( out->events >= 0 || !SV_Relevance_ParseInt( value, 0, 1024, &out->events ) ) {
				return qfalse;
			}
		} else if ( !Q_stricmp( word, "weights" ) ) {
			if ( out->weights[0] ) {
				return qfalse;
			}
			for ( count = 0; ; count++ ) {
				for ( i = 0; value[i] && value[i] != ','; i++ ) {
					if ( i >= (int)sizeof( num ) - 1 ) {
						return qfalse;
					}
					num[i] = value[i];
				}
				num[i] = '\0';
				if ( count >= INT_MAX_TYPES || !SV_Relevance_ParseInt( num, 1, 1000, &n ) ) {
					return qfalse;
				}
				Q_strcat( out->weights, sizeof( out->weights ), va( "%s%i", count ? " " : "", n ) );
				if ( !value[i] ) {
					break;
				}
				value += i + 1;
			}
		} else {
			return qfalse;
		}
	}
}


/*
===============
SV_SetGameRelevance

trap_SetRelevance_KQ( provider, params ): the game module chooses the
provider for this map, replacing sv_relevance's choice, during GAME_INIT
only. bsp and everyone take no parameters; interest takes those of
SV_Relevance_ParseInterest. An unknown name, a bad parameter or a call
outside GAME_INIT returns qfalse and changes nothing. The choice lasts
until the module shuts down (SV_EndGameRelevance).

Every provider links entities the BSP way (SV_LinkEntityBSP), so entities
the game linked earlier in GAME_INIT stay as they are; the new provider
starts with its state cleared.
===============
*/
qboolean SV_SetGameRelevance( const char *provider, const char *params, qboolean inGameInit ) {
	const svRelevance_t *chosen = NULL;
	interestParams_t parsed;
	int i;

	if ( !inGameInit ) {
		Com_Printf( S_COLOR_YELLOW "trap_SetRelevance_KQ: only during GAME_INIT\n" );
		return qfalse;
	}
	if ( !provider ) {
		return qfalse;		// silently, as documented
	}
	if ( !params ) {
		params = "";
	}

	for ( i = 0; i < (int)ARRAY_LEN( sv_relevanceProviders ); i++ ) {
		if ( !Q_stricmp( provider, sv_relevanceProviders[i]->name ) ) {
			chosen = sv_relevanceProviders[i];
			break;
		}
	}
	if ( !chosen ) {
		Com_Printf( S_COLOR_YELLOW "trap_SetRelevance_KQ: no provider \"%s\"\n", provider );
		return qfalse;
	}

	if ( chosen == &sv_relevanceInterest ) {
		if ( !SV_Relevance_ParseInterest( params, &parsed ) ) {
			Com_Printf( S_COLOR_YELLOW "trap_SetRelevance_KQ: bad parameters for %s: \"%s\"\n", chosen->name, params );
			return qfalse;
		}
	} else {
		while ( *params == ' ' || *params == '\t' ) {
			params++;
		}
		if ( *params ) {
			Com_Printf( S_COLOR_YELLOW "trap_SetRelevance_KQ: %s takes no parameters: \"%s\"\n", chosen->name, params );
			return qfalse;
		}
		parsed.budget = parsed.nearDist = parsed.events = -1;
		parsed.weights[0] = '\0';
	}

	sv_intGame = parsed;
	sv_relevance = chosen;
	sv_relevanceByGame = qtrue;
	{
		// the parameters as read, in a fixed form
		char desc[MAX_STRING_CHARS] = "";
		if ( parsed.budget >= 0 ) {
			Q_strcat( desc, sizeof( desc ), va( " budget=%i", parsed.budget ) );
		}
		if ( parsed.nearDist >= 0 ) {
			Q_strcat( desc, sizeof( desc ), va( " near=%i", parsed.nearDist ) );
		}
		if ( parsed.events >= 0 ) {
			Q_strcat( desc, sizeof( desc ), va( " events=%i", parsed.events ) );
		}
		if ( parsed.weights[0] ) {
			char *c;
			Q_strcat( desc, sizeof( desc ), va( " weights=%s", parsed.weights ) );
			for ( c = strstr( desc, "weights=" ); *c; c++ ) {
				if ( *c == ' ' ) {
					*c = ',';
				}
			}
		}
		Com_Printf( "Network relevance: %s, chosen by the game%s%s\n", chosen->name, desc[0] ? " with" : "", desc );
	}
	SV_ClearRelevance();
	return qtrue;
}


/*
===============
SV_EndGameRelevance

The game module is shutting down (a map change, map_restart or the server
stopping): its choice ends, and the provider sv_relevance chose at map load
comes back, cleared. map_restart runs GAME_INIT again, where the game may
choose again.
===============
*/
void SV_EndGameRelevance( void ) {
	if ( !sv_relevanceByGame ) {
		return;
	}
	sv_relevanceByGame = qfalse;
	sv_intGame.budget = sv_intGame.nearDist = sv_intGame.events = -1;
	sv_intGame.weights[0] = '\0';
	sv_relevance = sv_relevanceMap;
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
