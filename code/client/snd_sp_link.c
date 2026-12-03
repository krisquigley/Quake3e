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
 * snd_sp_link.c -- the link between the spatial backend's game side and render side (#5)
 * (see snd_sp_local.h for how the files divide)
 */

#include "snd_sp_mixer.h"
#include "snd_noise.h"
#include "snd_sinc.h"

// ---- the link ----

spCmd_t		sp_cmds[SP_CMD_QUEUE];
sndAtomic_t	sp_cmdHead;			// game side: commands before it are published (mod 2 * SP_CMD_QUEUE)
sndAtomic_t	sp_cmdTail;			// render side: commands before it are taken
spSnapshot_t	sp_snapBufs[3];
spTriple_t	sp_snapLink;		// game side -> render side
spStats_t	sp_statsBufs[3];
spTriple_t	sp_statsLink;		// render side and drive -> game side
spSlotView_t	sp_slotBufs[3];
spTriple_t	sp_slotLink;		// render side -> game side
sndAtomic_t	sp_pubMixtime;		// render side's sp_mixtime after its last block
sndAtomic_t	sp_pubSoundtime;	// the drive's sp_soundtime
sndAtomic_t	sp_chanDone[MAX_CHANNELS];	// render side: the seq of each slot's last finished sound
sndAtomic_t	sp_loopPlaying[MAX_GENTITIES];	// render side: 1 + sfx index of each entity's playing loop, 0 = none
sndAtomic_t	sp_resets;			// render side: times it stopped everything itself (clock wrap)
sndAtomic_t	sp_statsResets;		// game side: s_info asks for the "since the last s_info" values to restart
const char *const sp_stageNames[SPS_COUNT] = {
	"commands", "reading", "sends", "occlusion and air", "renderer", "renderer tails",
	"pathed voices", "image sources", "renderer bus", "reflection slots", "reflection decode", "reflection lane", "the rest"
};
sndAtomic_t	sp_mixAheadFrames;	// game side: SP_MixAhead() for the drive
sndAtomic_t	sp_muteNow;			// game side: window unfocused or minimised
sndAtomic_t	sp_pullTestDelay;	// game side: s_spatialTestLateCallback, microseconds each device callback waits (tests)
sndAtomic_t	sp_idleNow;			// game side: sound disabled between levels (sp_muted)
sndAtomic_t	sp_clearRingAsks;	// game side: times S_ClearSoundBuffer asked the drive to clear the device ring
sndAtomic_t	sp_threadQuit;		// read by the mixer thread

// streamed audio (music, cinematics, VoIP), already at dma.speed, at the
// render clock's positions: the game side writes [sp_rawEnd, ...) and then
// publishes sp_rawEnd; the render side reads [sp_rawStart, sp_rawEnd) from
// sp_mixtime. After a gap the game side publishes sp_rawStart first, where
// the new stream begins.
float		sp_raw[SP_RAW_FRAMES][2];
sndAtomic_t	sp_rawStart;
sndAtomic_t	sp_rawEnd;


// =======================================================================
// The link
// =======================================================================

void SP_TripleInit( spTriple_t *t, void *a, void *b, void *c ) {
	t->bufs[0] = a;
	t->bufs[1] = b;
	t->bufs[2] = c;
	t->back = 0;
	t->front = 2;
	Snd_AtomicSet( &t->middle, 1 );
}

// the writer's buffer, to fill before SP_TriplePublish
void *SP_TripleBack( spTriple_t *t ) {
	return t->bufs[t->back];
}

void SP_TriplePublish( spTriple_t *t ) {
	t->back = Snd_AtomicExchange( &t->middle, t->back | SP_TB_FRESH ) & 3;
}

// the latest published value, or NULL if none came since the last take
const void *SP_TripleTake( spTriple_t *t ) {
	if ( !( Snd_AtomicGet( &t->middle ) & SP_TB_FRESH ) )
		return NULL;
	t->front = Snd_AtomicExchange( &t->middle, t->front ) & 3;
	return t->bufs[t->front];
}

// game side: qfalse if the queue is full (the render side has not run for a while)
qboolean SP_Push( const spCmd_t *cmd ) {
	const int head = Snd_AtomicGet( &sp_cmdHead );
	if ( ( ( head - Snd_AtomicGet( &sp_cmdTail ) ) & ( 2 * SP_CMD_QUEUE - 1 ) ) >= SP_CMD_QUEUE ) {
		Com_DPrintf( S_COLOR_YELLOW "spatial: command queue full\n" );
		return qfalse;
	}
	sp_cmds[head & ( SP_CMD_QUEUE - 1 )] = *cmd;
	Snd_AtomicSet( &sp_cmdHead, ( head + 1 ) & ( 2 * SP_CMD_QUEUE - 1 ) );
	return qtrue;
}

// game side: the render clock as of the render side's last block
int SP_MixTimeNow( void ) {
	return Snd_AtomicGet( &sp_pubMixtime );
}

// the reflection slots as the render side last published them
static spSlotView_t sp_slotLatest;
const spSlotView_t *SP_SlotView( void ) {
	const spSlotView_t *v = SP_TripleTake( &sp_slotLink );
	if ( v )
		sp_slotLatest = *v;
	return &sp_slotLatest;
}

// forget the last session's view (with the render side stopped)
void SP_SlotViewReset( void ) {
	Com_Memset( &sp_slotLatest, 0, sizeof( sp_slotLatest ) );
}
