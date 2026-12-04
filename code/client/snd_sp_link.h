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

#ifndef SND_SP_LINK_H
#define SND_SP_LINK_H

#include "snd_sp_local.h"

// -----------------------------------------------------------------------
// The link (#5): the only state both sides touch
// -----------------------------------------------------------------------

typedef enum {
	SPC_START,				// a one-shot sound starts in a channel slot
	SPC_RESPATIALIZE,		// the snapshot of this S_Respatialize applies here
	SPC_STOP_ALL,			// every sound stops
	SPC_SETTINGS,			// the cvars the render side uses changed
	SPC_CAPTURE_START,		// video capture starts: on a block boundary, loops on a fresh cycle, limiter reset
	SPC_PATHS,				// the engine's paths for a reflection slot (#87)
	SPC_CLICK,				// s_latencyClick: a click into the output at the next block (#7)
	SPC_ROOM				// the room of a reflection slot, for the engine's late tail (#17)
} spCmdType_t;

typedef struct {
	int			slot;
	int			seq;
	spSfx_t		*sfx;				// complete before the command is published
	int			entnum;
	qboolean	fixedOrigin;
	vec3_t		origin;				// where it starts (the entity's position for entity sounds)
	float		masterVol;
	qboolean	headLocked;
	qboolean	local;				// a local sound (#155): head-locked, and nothing to the reflections
	qboolean	ambient;			// one of the map's one-shot speakers (#159): s_ambientRadius's width
	float		ambientSize;		// with s_ambientSizes, that speaker's own size (#159 item 3); 0: s_ambientRadius
	spOccl_t	occl;
} spStartCmd_t;

// the engine's paths for a slot: what PTHV_SetPaths reads of each
typedef struct {
	int			slot;
	int			n;					// 0: the slot's paths fade out
	vec3_t		arrival[PTH_MAX_PATHS];
	float		gain[PTH_MAX_PATHS][PTH_BANDS];
} spPathsCmd_t;

// a slot's room (SP_RoomUpdate): the room, with its model's calibration, and
// where it was estimated, when room is set; and how much of it the listener hears
typedef struct {
	int			slot;
	qboolean	room;
	vec3_t		at;
	spRoomParams_t	params;
	float		coupling;			// the share of the room's surfaces the listener sees, 0 to 1
} spRoomCmd_t;

typedef struct {
	spCmdType_t	type;
	union {
		spStartCmd_t	start;
		int				seq;
		spSettings_t	settings;
		spPathsCmd_t	paths;
		spRoomCmd_t		room;
	} u;
} spCmd_t;

// a playing channel, as of S_Respatialize
typedef struct {
	int			seq;				// the sound in the slot; 0 = free
	vec3_t		origin;
	qboolean	headLocked;
	spOccl_t	occl;
} spChanInput_t;

// an entity's loop, as of S_Respatialize
typedef struct {
	spSfx_t		*sfx;				// NULL: not in the loop set
	qboolean	mapSpeaker;			// one of the map's looping speakers (#92): sphere volume and s_ambientRadius
	float		size;				// with s_ambientSizes, the speaker's own size (#159 item 3); 0: s_ambientRadius
	vec3_t		origin;
	void		*voice;
	spOccl_t	occl;
} spLoopInput_t;

// an entity's loop as of the latest publish (S_Respatialize or S_Update)
typedef struct {
	qboolean	active;
	qboolean	doppler;
	float		dopplerScale;
} spLoopLive_t;

typedef struct {
	int				respatSeq;		// the S_Respatialize the respatialize part is from
	spListener_t	listener;
	int				glideSpan;
	int				updateSpan;		// frames of game time since the previous S_Respatialize; 0: none, or over a second (#15)
	spChanInput_t	chans[MAX_CHANNELS];
	spPoseSet_t		movers;			// the doors' and platforms' poses (#229)
	int				numLoops;		// loops and live below: entities past it have no loop
	spLoopInput_t	loops[MAX_GENTITIES];
	spLoopLive_t	live[MAX_GENTITIES];
} spSnapshot_t;

// lead of the mix over playback (sp_cursor - sp_soundtime) and the steps of
// the device position, over one-second windows of device time, for s_info
typedef struct {
	int		start;			// sp_soundtime when the window started
	int		fills;			// pumps in the window
	int		minBefore;		// lowest lead when a pump started: the margin left before an underrun
	int		maxAfter;		// highest lead after a fill: how far ahead of playback audio was mixed
	double	sumBefore, sumAfter;
	int		stepMin, stepMax;	// how far the device position moved between pumps, when it moved
	int		prevSoundtime;
} spLeadStats_t;

// the stages of a mix block that s_spatialProfile times (#148)
typedef enum {
	SPS_DRAIN,			// commands and snapshots (SP_Drain)
	SPS_READ,			// reading the voices' samples (SP_Read, with one-shot Doppler)
	SPS_SEND,			// their reflection and path sends (SP_ReflSend)
	SPS_FILTER,			// occlusion and air absorption (SP_Occlude, SP_AirAbsorb)
	SPS_RENDER,			// the gains and the HRTF renderer's Process, or the pan
	SPS_TAIL,			// renderers' tails after a sound ended (SP_MixTail)
	SPS_PATHS,			// the pathed voices (SP_MixPaths)
	SPS_IMAGES,			// the image sources' early reflections (SP_MixImages, #16)
	SPS_BUS,			// the renderer's bus and the spread bus (SP_MixBus, SP_MixSpread)
	SPS_REFL_SLOTS,		// each reflection slot: Steam Audio's effects, or the engine's tail
	SPS_REFL_OUT,		// their decode, and the slots' places to the simulation
	SPS_LANE,			// with the lane (#14), instead of those two: the slots' sends to it and its output (SP_MixLane);
						// a lane processed on the render side is in here too, else its thread has a row of its own
	SPS_OTHER,			// the rest: music, volume, limiter, click, the loops' upkeep
	SPS_COUNT
} spStage_t;

// what the render side and the drive report, for s_info
typedef struct {
	int				underruns;
	int				underrunLate;	// frames late at the last underrun
	spLeadStats_t	leadLast;		// the last complete window
	int				fillMax;		// longest fill on the mixer thread (ms), since the last s_info
	float			limMin;			// lowest limiter gain since the last s_info
	int64_t			hrtfUs;			// time in sp_renderer->Process
	int				hrtfBlocks;
	int64_t			busUs;			// time in sp_renderer->MixBus
	int				busBlocks;
	// pull rendering (#6): the device callbacks
	int				pullCalls;
	int				pullFrames;		// frames the last one asked for
	int64_t			pullUs;			// time in them
	int				pullUsMax;		// longest, since the last s_info
	int				pullLate;		// that took longer than the audio they rendered (an underrun only if the next starts late)
	int				pullGaps;		// that started a period or more late: underruns
	// s_spatialProfile (#148), since the last s_info: microseconds per stage
	// over the blocks profiled, and the most one block spent in it
	int64_t			stageUs[SPS_COUNT];
	int				stageMax[SPS_COUNT];
	int64_t			blockUs;		// whole blocks
	int				blockMax;
	int				stageBlocks;
	// image sources (#16): SP_MixImages
	int64_t			imageUs;
	int				imageBlocks;
	int64_t			imageVoices;	// image voices playing, summed over the blocks
	int64_t			imageTaps;
	int				imageAsked;		// voices that asked for an image voice, since the start
	int				imageRefused;	// of those, the ones that found none free
	int				imageFull;		// blocks with every image voice in use
	int				imageStolen;	// image voices given up for a louder sound (#212)
	int				imageLapsed;	// claims on one found it taken by another sound (#226)
	float			imageLoudShare;	// of the sends' loudness, the share of the sounds with an image voice (#212)
	int				imageTapsMax;	// most taps in a block
	int				imageCapped;	// blocks in which s_imageSourceMaxTaps held taps back
	int64_t			imageMuted;		// taps fading out for the limit, summed over the blocks
	int64_t			imageSilent;	// taps not rendered as their read was silent, summed over the blocks
	int				imageFirst;		// image voices whose first paths have come (#212)
	int64_t			imageFirstFrames;	// summed: frames from a voice's first send to its first paths
	int				imageFirstMax;	// the longest of those
	int				imageAnswers;	// the worker's answers for a sound it had answered before (#229 item 9)
	int64_t			imageHeld;		// summed over them: the paths valid both before and after
	int64_t			imageAppeared;	// paths new in them
	int64_t			imageWent;		// paths no longer valid in them
	// the early fill (#212): SP_FillMix
	int64_t			fillUs;
	int				fillUsMax;		// longest block
	int				fillBlocks;
	int64_t			fillSlots;		// slots filled, summed over the blocks
	int64_t			fillTaps;
	int				fillTapsMax;	// most taps in a block
} spStats_t;

// the reflection slots as the render side last left them, for the game
// side's path search (#87)
typedef struct {
	qboolean	used;
	unsigned	opens;				// times it has opened (#302)
	qboolean	playing;			// its engine paths play or fade
	vec3_t		origin;
	int			lastPathFed;		// sp_mixtime of the last block with pathing input
	qboolean	havePathFed;		// lastPathFed is set: 0 is a real clock value too (#318)
} spSlotState_t;

typedef struct {
	int				mixtime;		// the render clock it is as of
	spSlotState_t	slots[SP_REFL_SLOTS];
} spSlotView_t;

// Triple buffer: one writer publishes whole values, one reader takes the
// latest. Neither waits; a value published twice before the reader looks
// is seen once, as its later version.
#define SP_TB_FRESH		4
typedef struct {
	sndAtomic_t	middle;				// index of the middle buffer, | SP_TB_FRESH after a publish
	int			back;				// the writer's
	int			front;				// the reader's
	void		*bufs[3];
} spTriple_t;

#define SP_CMD_QUEUE		4096		// power of two

// =======================================================================
// snd_sp_link.c
// =======================================================================

extern spCmd_t		sp_cmds[SP_CMD_QUEUE];
extern sndAtomic_t	sp_cmdHead;
extern sndAtomic_t	sp_cmdTail;
extern spSnapshot_t	sp_snapBufs[3];
extern spTriple_t	sp_snapLink;
extern spStats_t	sp_statsBufs[3];
extern spTriple_t	sp_statsLink;
extern spSlotView_t	sp_slotBufs[3];
extern spTriple_t	sp_slotLink;
extern sndAtomic_t	sp_pubMixtime;
extern sndAtomic_t	sp_pubSoundtime;
extern sndAtomic_t	sp_chanDone[MAX_CHANNELS];
extern sndAtomic_t	sp_loopPlaying[MAX_GENTITIES];
extern sndAtomic_t	sp_resets;
extern sndAtomic_t	sp_statsResets;
extern const char *const	sp_stageNames[SPS_COUNT];	// for s_info
extern sndAtomic_t	sp_mixAheadFrames;
extern sndAtomic_t	sp_muteNow;
extern sndAtomic_t	sp_pullTestDelay;
extern sndAtomic_t	sp_idleNow;
extern sndAtomic_t	sp_clearRingAsks;
extern sndAtomic_t	sp_threadQuit;
extern float		sp_raw[SP_RAW_FRAMES][2];
extern sndAtomic_t	sp_rawStart;
extern sndAtomic_t	sp_rawEnd;
void SP_TripleInit( spTriple_t *t, void *a, void *b, void *c );
void *SP_TripleBack( spTriple_t *t );
void SP_TriplePublish( spTriple_t *t );
const void *SP_TripleTake( spTriple_t *t );
qboolean SP_Push( const spCmd_t *cmd );
int SP_MixTimeNow( void );
const spSlotView_t *SP_SlotView( void );
void SP_SlotViewReset( void );

#endif // SND_SP_LINK_H
