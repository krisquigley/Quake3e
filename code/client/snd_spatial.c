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
 * snd_spatial.c -- "spatial" sound backend (s_backend spatial)
 *
 * A replacement for the classic mixer in snd_dma.c/snd_mix.c, built so that
 * per-voice spatial processing (HRTF, occlusion, reflections) can be added.
 * It implements soundInterface_t and reuses the platform device layer
 * (SNDDMA_*) and the decoders (S_Codec*).
 *
 * Differences from the classic mixer:
 *  - Forward-only mixing. The classic mixer re-mixes the next s_mixAhead
 *    seconds from scratch every frame. That cannot work with stateful
 *    filters (HRTF convolution), so here every output frame is mixed exactly
 *    once, in fixed blocks of sp_block frames (s_spatialBlock), with a small lead over the
 *    device playback position (s_spatialMixAhead).
 *  - Floating point mixing, output at >= 44.1 kHz (48 kHz requested).
 *  - Sounds are resampled to the output rate once, at load time, with a
 *    windowed-sinc filter (the classic loader uses nearest-sample, which
 *    adds aliasing above the source Nyquist frequency).
 *  - Gains are ramped across each block, so moving sounds do not click.
 *  - All positional processing goes through SP_Spatialize() and
 *    SP_MixVoice(). With Steam Audio loaded (snd_steamaudio.c) each
 *    positioned voice gets its own HRTF filter, so height and front/back
 *    are audible on headphones. Without it, the classic left/right pan law.
 *
 * Quake's up axis is Z. The listener axis is forward, left, up.
 */

#include "snd_local.h"
#include "snd_codec.h"
#include "snd_noise.h"
#include "snd_sinc.h"
#include "snd_renderer.h"
#include "snd_ambisonics.h"
#include "snd_hrtfdata.h"
#include "snd_pathing.h"
#include "snd_pathvoice.h"
#include "client.h"

#include "snd_thread.h"

// =======================================================================
// Constants
// =======================================================================

#define SP_MAX_BLOCK		256			// largest mix block (s_spatialBlock); arrays are sized by it
#define SP_DEVICE_FRAMES	512			// device period asked of the driver (dmaHints.deviceSamples)

// mix-ahead when s_spatialMixAhead is 0, from #3's lead test (q3dm6, 8 bots,
// 125 fps, 5 minutes, quake3e-engine-plan.md): with the mixer thread 0.02 s
// ran with no underrun and a margin of 9.3 ms over a 3 ms longest lock wait,
// with Steam Audio's HRTF, reflections and pathing as without them; mixing
// on the main thread needs 0.04 s, as it waits for the game's frames
#define SP_MIX_AHEAD_THREAD	0.02f
#define SP_MIX_AHEAD_MAIN	0.04f
#define SP_MAX_SFX			4096
#define SP_SFX_HASH			256
#define SP_RAW_FRAMES		32768		// power of two
#define SP_RAW_AHEAD		16384		// how far ahead music is decoded
#define SP_MIN_SPEED		44100

// classic loudness model, kept so the backends match in level
#define SP_FULLVOLUME		80.0f
#define SP_ATTENUATE		0.0008f
#define SP_MASTER_VOL		127.0f
#define SP_SPHERE_VOL		90.0f

// In HRTF mode a sound straight ahead gets the same per-ear level as with
// the classic pan law (0.5 per ear). The HRTF's own gain is measured at
// startup (SR_FrontResponse), since datasets and renderers are normalised differently.
#define SP_HRTF_FRONT_LEVEL	0.5f

// occlusion
#define SP_OCCL_RAYS		5			// centre plus four around the source
#define SP_OCCL_RADIUS		24.0f		// apparent size of a sound source, in game units
#define SP_OCCL_PULLBACK	4.0f		// stop short of the source so it doesn't block itself
#define SP_OCCL_RATE		30			// traces per second per voice
#define SP_OCCL_GLIDE		0.08f		// seconds for occlusion to change by 60 dB
#define SP_GLIDE_SNAP_MS	100			// a longer gap between updates is not glided across (s_spatialGlide)
#define SP_GAINS			5			// glided gains: left, right, mono (HRTF), reflection send, path send
#define SP_OCCL_BANDS		3			// below 500 Hz, 500 Hz - 2 kHz, above 2 kHz
#define SP_OCCL_STEP		8.0f		// stepping through walls, in game units
#define SP_OCCL_MAX_WALLS	8
#define SP_OCCL_MAX_THICK	256.0f		// thicker than this counts as this
#define SP_OCCL_REF_THICK	16.0f		// the wall the reference losses are for (about 0.5 m)
#define SP_MAX_MOVERS		128
#define SP_UNITS_PER_METRE	32.0f		// as Steam Audio is given positions			// doors, platforms and other brush entities traced for occlusion

// reflections
#define SP_REFL_SLOTS		32			// sound positions simulated at once
#define SP_REFL_HOLD		4.0f		// longest a slot may ring out after its last input
#define SP_REFL_GROUP		160.0f		// sounds this close (about 5 m) share reflections

#ifdef _WIN32
#define SP_STEAMAUDIO_LIB	"phonon.dll"
#else
#define SP_STEAMAUDIO_LIB	"libphonon" DLL_EXT
#endif

// resampler
#define SP_RS_HALFWIDTH		12			// input samples each side of the centre
#define SP_RS_MAXPHASES		4096		// filter phases for unusual rate ratios
#define SP_RS_BETA			8.0			// Kaiser window shape

// =======================================================================
// Types
//
// The backend has two sides (#5). The game side is everything the game
// thread calls: sound registration, channel choice, the loop set, the
// listener, occlusion traces, music decoding, cvars. The render side mixes:
// voices, spatialization, reflections, the limiter. The render side reads
// no cvars, collision map, file system or console; it hears from the game
// side only through the link: a queue of commands, in order, and a snapshot
// of the game state that the latest S_Respatialize and S_Update published.
// The drive turns render output into device audio, on the mixer thread when
// there is one, otherwise on the main thread in S_Update (push mode); with
// push mode the render side takes every command and snapshot as soon as it
// is published, so the output is what it was with one shared lock.
// =======================================================================

typedef struct spSfx_s {
	char			name[MAX_QPATH];
	short			*data;			// interleaved, at dma.speed; data, frames and channels never change once loaded
	int				frames;
	int				channels;
	qboolean		defaultSound;
	int				lastTimeUsed;
	struct spSfx_s	*hashNext;
} spSfx_t;

typedef struct {
	vec3_t	origin;
	vec3_t	axis[3];				// forward, left, up
	int		entnum;
} spListener_t;

// what occlusion takes off a sound, from the game side's traces
typedef struct {
	float		amount;				// fraction of rays blocked (for reporting)
	float		loss[3];			// dB per band: below 500 Hz, to 2 kHz, above
} spOccl_t;

// the cvars the render side uses, as the game side last published them
typedef struct {
	float		volume;				// s_volume
	qboolean	hrtf;				// s_spatialHRTF
	qboolean	testsound;			// s_testsound
	qboolean	limiter;			// s_limiter
	int			reflSources;		// s_reflectionSources
	int			reflBounces;		// s_reflectionBounces
	int			reflInterval;		// s_reflectionInterval
	float		reflGain;			// s_reflectionGain
	qboolean	reflMagLS;			// s_reflectionDecoder magls
	qboolean	pathing;			// s_pathing, and the level's pathing (the engine's graph or Steam Audio's probes) is in place
	qboolean	enginePathing;		// s_pathing with s_pathingEngine engine
	qboolean	slotsActive;		// reflection slots run: Steam Audio's reflections, or the engine's pathing
	float		pathingGain;		// s_pathingGain
	qboolean	pathSource;			// s_pathingRender "source" (with s_spatialHRTF)
	int			glide;				// s_spatialGlide
} spSettings_t;

// per-voice spatial state (render side)
typedef struct {
	float		target[2];			// per-ear gains wanted after the next block (pan mode, head-locked sounds)
	float		current[2];			// per-ear gains applied at the end of the last block
	float		monoTarget;			// distance gain for HRTF mode
	float		monoCurrent;
	vec3_t		dir;				// direction to the source in the listener frame (forward, left, up)
	qboolean	headLocked;			// the listener's own sounds: not positioned
	qboolean	primed;				// current values are valid
	void		*hrtf;				// binaural state, NULL without Steam Audio
	qboolean	tail;				// binaural state may still have output after the input stopped
	// occlusion, from the game side's traces
	float		occlAmount;			// fraction of rays blocked (for reporting)
	float		occlTarget[3];		// loss per band in dB: below 500 Hz, to 2 kHz, above
	float		occlCurrent[3];		// smoothed values applied at the end of the last block
	qboolean	occlEngaged;		// filter running (state valid)
	float		occlState[2][4];	// band-split filter state per channel
	// reflections
	vec3_t		origin;				// world position (the listener's for head-locked sounds)
	int			reflKey;			// voices with the same key share reflections; 0 = none
	float		reflTarget;			// send level into the reflection simulation
	float		reflCurrent;
	// pathing: what occlusion takes off the direct sound goes round the obstacles
	float		pathTarget;			// send level into the path simulation
	float		pathCurrent;
	// glide (s_spatialGlide): each update's targets are reached over glideLen
	// frames of output, from the values the voice had when the update came
	float		from[SP_GAINS];		// gains when the update came (SP_GainCurrents order)
	float		end[SP_GAINS];		// gains at the end of the block being mixed
	vec3_t		fromDir;			// direction when the update came
	vec3_t		toDir;				// direction the glide ends at: dir, or extrapolated from prevDir
	vec3_t		prevDir;			// the previous update's dir
	vec3_t		endDir;				// direction at the end of the block being mixed
	int			glideLen;			// frames from the update to its targets
	int			glidePos;			// frames mixed since the update
} spSpatial_t;

// a one-shot sound playing in a channel slot (render side)
typedef struct {
	spSfx_t		*sfx;				// NULL: the slot is free
	int			seq;				// the START that put it there
	float		masterVol;			// 0..255 before spatialization
	int			pos;				// next frame to play
	spSpatial_t	spatial;
} spChannel_t;

// an entity's looping sound (render side)
typedef struct {
	qboolean	active;				// in the game's loop set, as last published
	qboolean	doppler;
	float		dopplerScale;
	spSfx_t		*playing;			// NULL: silent
	double		phase;
	spSpatial_t	spatial;
} spEntity_t;

// the game side's occlusion schedule for one voice: traced when the voice
// starts, then at most SP_OCCL_RATE times a second
typedef struct {
	spOccl_t	occl;
	int			time;				// render clock (sp_mixtime) of the last trace
} spOcclState_t;

// a channel slot as the game side sees it
typedef struct {
	spSfx_t		*sfx;
	int			seq;				// its START; 0 = free. Busy until the render side reports this seq done
	int			allocTime;
	int			entnum;
	int			entchannel;
	qboolean	fixedOrigin;
	vec3_t		origin;
	spOcclState_t	occl;
} spGameChannel_t;

// an entity as the game side sees it: set by the game every frame
typedef struct {
	vec3_t		origin;				// also the entity's position for entity-following sounds
	vec3_t		velocity;
	spSfx_t		*sfx;
	qboolean	active;
	qboolean	kill;				// AddLoopingSound (cleared each frame) vs AddRealLoopingSound
	qboolean	doppler;
	float		dopplerScale;
	void		*voice;				// its loop's renderer voice, made at its first loop
	spOcclState_t	occl;
} spGameEntity_t;

// -----------------------------------------------------------------------
// The link (#5): the only state both sides touch
// -----------------------------------------------------------------------

typedef enum {
	SPC_START,				// a one-shot sound starts in a channel slot
	SPC_RESPATIALIZE,		// the snapshot of this S_Respatialize applies here
	SPC_STOP_ALL,			// every sound stops
	SPC_SETTINGS,			// the cvars the render side uses changed
	SPC_CAPTURE_START,		// video capture starts: on a block boundary, loops on a fresh cycle, limiter reset
	SPC_PATHS				// the engine's paths for a reflection slot (#87)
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
	spOccl_t	occl;
} spStartCmd_t;

// the engine's paths for a slot: what PTHV_SetPaths reads of each
typedef struct {
	int			slot;
	int			n;					// 0: the slot's paths fade out
	vec3_t		arrival[PTH_MAX_PATHS];
	float		gain[PTH_MAX_PATHS][PTH_BANDS];
} spPathsCmd_t;

typedef struct {
	spCmdType_t	type;
	union {
		spStartCmd_t	start;
		int				seq;
		spSettings_t	settings;
		spPathsCmd_t	paths;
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
	qboolean	kill;				// full volume (AddLoopingSound) or sphere volume (AddRealLoopingSound)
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
	spChanInput_t	chans[MAX_CHANNELS];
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
} spStats_t;

// the reflection slots as the render side last left them, for the game
// side's path search (#87)
typedef struct {
	qboolean	used;
	qboolean	playing;			// its engine paths play or fade
	vec3_t		origin;
	int			lastPathFed;		// sp_mixtime of the last block with pathing input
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

// =======================================================================
// State
// =======================================================================

// ---- read-only while sound runs: set at init, cleared at shutdown ----

static qboolean		sp_started;
static int			sp_block = SP_MAX_BLOCK;	// frames per mix block (s_spatialBlock, latched)
static float		sp_hrtfGain = SP_HRTF_FRONT_LEVEL;	// direct sound, through sp_renderer
static float		sp_saGain = SP_HRTF_FRONT_LEVEL;	// reflections and paths, through Steam Audio's HRTF
static const sndRenderer_t	*sp_renderer;		// HRTF of the direct sound; NULL: stereo pan
static void			*sp_bus;				// the main mix's bus, for a renderer with buses
static qboolean		sp_reflActive;
static spSfx_t		sp_sfx[SP_MAX_SFX];		// appended by the game side; entries never move

// ---- the link ----

#define SP_CMD_QUEUE		4096		// power of two
static spCmd_t		sp_cmds[SP_CMD_QUEUE];
static sndAtomic_t	sp_cmdHead;			// game side: commands before it are published (mod 2 * SP_CMD_QUEUE)
static sndAtomic_t	sp_cmdTail;			// render side: commands before it are taken
static spSnapshot_t	sp_snapBufs[3];
static spTriple_t	sp_snapLink;		// game side -> render side
static spStats_t	sp_statsBufs[3];
static spTriple_t	sp_statsLink;		// render side and drive -> game side
static spSlotView_t	sp_slotBufs[3];
static spTriple_t	sp_slotLink;		// render side -> game side
static sndAtomic_t	sp_pubMixtime;		// render side's sp_mixtime after its last block
static sndAtomic_t	sp_pubSoundtime;	// the drive's sp_soundtime
static sndAtomic_t	sp_chanDone[MAX_CHANNELS];	// render side: the seq of each slot's last finished sound
static sndAtomic_t	sp_loopPlaying[MAX_GENTITIES];	// render side: 1 + sfx index of each entity's playing loop, 0 = none
static sndAtomic_t	sp_resets;			// render side: times it stopped everything itself (clock wrap)
static sndAtomic_t	sp_statsResets;		// game side: s_info asks for the "since the last s_info" values to restart
static sndAtomic_t	sp_mixAheadFrames;	// game side: SP_MixAhead() for the drive
static sndAtomic_t	sp_muteNow;			// game side: window unfocused or minimised
static sndAtomic_t	sp_idleNow;			// game side: sound disabled between levels (sp_muted)
static sndAtomic_t	sp_clearRingAsks;	// game side: times S_ClearSoundBuffer asked the drive to clear the device ring
static sndAtomic_t	sp_threadQuit;		// read by the mixer thread

// streamed audio (music, cinematics, VoIP), already at dma.speed, at the
// render clock's positions: the game side writes [sp_rawEnd, ...) and then
// publishes sp_rawEnd; the render side reads [sp_mixtime, sp_rawEnd)
static float		sp_raw[SP_RAW_FRAMES][2];
static sndAtomic_t	sp_rawEnd;

// ---- game side ----

static qboolean		sp_muted;			// sound disabled between levels
static int			sp_numSfx;
static spSfx_t		*sp_sfxHash[SP_SFX_HASH];
static spGameChannel_t	sp_gameChannels[MAX_CHANNELS];
static spGameEntity_t	sp_gameEntities[MAX_GENTITIES];
static int			sp_gameLoopsHigh;	// entities below it may have a loop
static spListener_t	sp_gameListener;
static int			sp_respatializeTime;	// cls.realtime at the last S_Spatial_Respatialize
static int			sp_glideSpanNext;		// the glide span the next snapshot carries
static int			sp_startSeq;		// last START's seq
static int			sp_respatSeq;		// last S_Respatialize's
static spSnapshot_t	sp_snapBuild;		// the next snapshot, built in place
static spSettings_t	sp_settingsSent;
static qboolean		sp_settingsValid;
static int			sp_resetsSeen;
static qboolean		sp_pathReady;		// pathing probes are in place for this level
static char			sp_reflMap[MAX_QPATH];
static qboolean		sp_threadRunning;
static qboolean		sp_threadWanted;	// s_spatialThread, with a driver that allows it; cleared if the thread can't start
static qboolean		sp_capturing;		// video capture renders on the main thread
static int			sp_underrunsShown;
static int			sp_statsResetsSent;
static int			sp_clearRingAsked;
static double		sp_rawFrac;
static float		sp_rawPrev[2];
static snd_stream_t	*sp_music;
static char			sp_musicLoop[MAX_QPATH];

// ---- render side ----

static spChannel_t	sp_channels[MAX_CHANNELS];
static spEntity_t	sp_entities[MAX_GENTITIES];
static spListener_t	sp_listener;
static int			sp_glideSpan;			// frames over which SP_Spatialize's targets are reached (0: one block)
static spSettings_t	sp_rs;					// settings as last received
static int			sp_respatApplied;		// the last snapshot whose respatialize part was applied
static int			sp_mixtime;				// next frame to be mixed
static int			sp_loopEpoch;			// loops start on a cycle counted from here (reset when capture starts)
// one binaural state per channel slot, kept across sounds so tails can finish
static spSpatial_t	sp_chanTail[MAX_CHANNELS];
static void			*sp_chanHRTF[MAX_CHANNELS];
// mixed but not yet delivered output (one partial block at most)
static float		sp_stage[SP_MAX_BLOCK * 2];
static int			sp_stageStart;		// first undelivered frame in sp_stage
static int			sp_stageEnd;		// frames valid in sp_stage
static spStats_t	sp_stats;			// the render side's and the drive's, published with SP_PublishStats
static int			sp_statsResetsSeen;

// ---- the drive ----

// sample-frame clocks
static int			sp_soundtime;		// device playback position
static int			sp_cursor;			// next frame to be written to the device ring
static int			sp_clearedTo;		// ring frames before this were zeroed after playback
static int			sp_dmaBuffers;
static int			sp_oldSamplePos;
static qboolean		sp_clockValid;
static int			sp_clearRingDone;
static spLeadStats_t	sp_lead;		// the window in progress
static sndThread_t	sp_thread;

// ---- cvars (game side) ----

static cvar_t		*s_spatialMixAhead;
static cvar_t		*s_spatialBlock;
static cvar_t		*s_spatialShow;
static cvar_t		*s_spatialHRTF;
static cvar_t		*s_spatialGlide;
static cvar_t		*s_steamAudioLib;
static cvar_t		*s_hrtfFile;
static cvar_t		*s_hrtfInterpolation;
static cvar_t		*s_hrtfRenderer;
static cvar_t		*s_occlusion;
static cvar_t		*s_occlusionStrength;
static cvar_t		*s_occlusionMaxLoss;
static cvar_t		*s_occlusionMovers;
static cvar_t		*s_spatialThread;
static cvar_t		*s_pathing;
static cvar_t		*s_pathingGain;
static cvar_t		*s_pathingRender;
static cvar_t		*s_pathingSpacing;
static cvar_t		*s_limiter;
static cvar_t		*s_reflections;
static cvar_t		*s_reflectionGain;
static cvar_t		*s_reflectionDecoder;
static cvar_t		*s_pathingEngine;
static qboolean		SP_EnginePathing( void );		// s_pathing on, with s_pathingEngine engine
static qboolean		SP_SlotsActive( void );			// Steam Audio's reflections, or the engine's pathing
static cvar_t		*s_reflectionType;
static cvar_t		*s_reflectionRays;
static cvar_t		*s_reflectionDuration;
static cvar_t		*s_reflectionBounces;
static cvar_t		*s_reflectionInterval;
static cvar_t		*s_reflectionEmbree;
static cvar_t		*s_reflectionSources;
extern cvar_t		*s_khz;
extern cvar_t		*s_show;

// =======================================================================
// The link
// =======================================================================

static void SP_TripleInit( spTriple_t *t, void *a, void *b, void *c ) {
	t->bufs[0] = a;
	t->bufs[1] = b;
	t->bufs[2] = c;
	t->back = 0;
	t->front = 2;
	Snd_AtomicSet( &t->middle, 1 );
}

// the writer's buffer, to fill before SP_TriplePublish
static void *SP_TripleBack( spTriple_t *t ) {
	return t->bufs[t->back];
}

static void SP_TriplePublish( spTriple_t *t ) {
	t->back = Snd_AtomicExchange( &t->middle, t->back | SP_TB_FRESH ) & 3;
}

// the latest published value, or NULL if none came since the last take
static const void *SP_TripleTake( spTriple_t *t ) {
	if ( !( Snd_AtomicGet( &t->middle ) & SP_TB_FRESH ) )
		return NULL;
	t->front = Snd_AtomicExchange( &t->middle, t->front ) & 3;
	return t->bufs[t->front];
}

// game side: qfalse if the queue is full (the render side has not run for a while)
static qboolean SP_Push( const spCmd_t *cmd ) {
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
static int SP_MixTimeNow( void ) {
	return Snd_AtomicGet( &sp_pubMixtime );
}

// the reflection slots as the render side last published them
static const spSlotView_t *SP_SlotView( void ) {
	static spSlotView_t latest;
	const spSlotView_t *v = SP_TripleTake( &sp_slotLink );
	if ( v )
		latest = *v;
	return &latest;
}

// =======================================================================
// Resampling (load time only)
// =======================================================================

static float	*sp_rsPoly;				// [phases][taps]
static int		sp_rsPhases, sp_rsTaps, sp_rsHalf;
static int		sp_rsIn = -1, sp_rsOut = -1;

static int SP_Gcd( int a, int b ) {
	while ( b ) {
		const int t = a % b;
		a = b;
		b = t;
	}
	return a;
}


/*
================
SP_BuildPolyphase

Kaiser-windowed sinc filter bank for inRate -> outRate (snd_sinc.c). For
a rational ratio in/out = M/L every output sample falls on one of L
fractional input positions, so the filter is precomputed per position
("phase") and each output sample is a plain dot product. Rows are
normalised to unity DC gain. Downsampling widens the kernel so the cutoff
follows the output Nyquist.
================
*/
static void SP_BuildPolyphase( int inRate, int outRate ) {
	const double scale = ( outRate < inRate ) ? (double)outRate / inRate : 1.0;
	const double fc = 0.97 * scale;		// cutoff relative to the input Nyquist frequency
	int L;

	if ( sp_rsPoly && sp_rsIn == inRate && sp_rsOut == outRate )
		return;

	L = outRate / SP_Gcd( inRate, outRate );
	sp_rsPhases = ( L > SP_RS_MAXPHASES ) ? SP_RS_MAXPHASES : L;
	sp_rsHalf = (int)ceil( SP_RS_HALFWIDTH / scale );
	sp_rsTaps = sp_rsHalf * 2;

	free( sp_rsPoly );
	sp_rsPoly = malloc( sp_rsPhases * sp_rsTaps * sizeof( float ) );
	SND_SincTable( sp_rsPoly, sp_rsPhases, sp_rsHalf, fc, SP_RS_BETA );

	sp_rsIn = inRate;
	sp_rsOut = outRate;
}


/*
================
SP_Resample

in: interleaved floats at inRate. out: interleaved shorts at outRate.
================
*/
static void SP_Resample( const float *in, int inFrames, int channels, int inRate, int outRate, short *out, int outFrames ) {
	float *padded;
	int o, c, j;

	SP_BuildPolyphase( inRate, outRate );

	// zero padding on both sides removes all bounds checks from the inner loop
	padded = calloc( ( inFrames + sp_rsTaps + 2 ) * channels, sizeof( float ) );
	Com_Memcpy( padded + sp_rsHalf * channels, in, inFrames * channels * sizeof( float ) );

	for ( o = 0; o < outFrames; o++ ) {
		const long long num = (long long)o * inRate;
		int centre = (int)( num / outRate );
		int phase = (int)( (double)( num % outRate ) * sp_rsPhases / outRate + 0.5 );
		const float *row;
		const float *src;

		if ( phase >= sp_rsPhases ) {
			phase = 0;
			centre++;
		}
		row = sp_rsPoly + phase * sp_rsTaps;
		// padded index of input sample (centre - half + 1) is centre + 1
		src = padded + ( centre + 1 ) * channels;

		for ( c = 0; c < channels; c++ ) {
			float acc = 0.0f;
			int s;
			for ( j = 0; j < sp_rsTaps; j++ )
				acc += row[j] * src[j * channels + c];
			s = (int)lrintf( acc * 32767.0f );
			if ( s > 32767 ) s = 32767;
			else if ( s < -32768 ) s = -32768;
			out[o * channels + c] = (short)s;
		}
	}

	free( padded );
}

// =======================================================================
// Sound effects
// =======================================================================

static unsigned int SP_HashName( const char *name ) {
	unsigned int hash = 0;
	int i;
	for ( i = 0; name[i]; i++ ) {
		char c = tolower( name[i] );
		if ( c == '.' ) break;
		if ( c == '\\' ) c = '/';
		hash += (unsigned int)c * ( i + 119 );
	}
	return hash & ( SP_SFX_HASH - 1 );
}


static qboolean SP_LoadSfx( spSfx_t *sfx ) {
	snd_info_t info;
	byte *data;
	float *pcm;
	int i, n, outFrames;

	data = S_CodecLoad( sfx->name, &info );
	if ( !data )
		return qfalse;

	if ( ( info.width != 1 && info.width != 2 ) || info.channels < 1 || info.channels > 2 || info.samples <= 0 ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: %s: unsupported format (%d channels, %d bytes per sample)\n",
			sfx->name, info.channels, info.width );
		Hunk_FreeTempMemory( data );
		return qfalse;
	}

	n = info.samples * info.channels;
	pcm = malloc( n * sizeof( float ) );
	for ( i = 0; i < n; i++ ) {
		if ( info.width == 2 )
			pcm[i] = ((short *)( data + info.dataofs ))[i] * ( 1.0f / 32768.0f );
		else
			pcm[i] = ( (int)( data + info.dataofs )[i] - 128 ) * ( 1.0f / 128.0f );
	}
	Hunk_FreeTempMemory( data );

	outFrames = (int)( (double)info.samples * dma.speed / info.rate );
	if ( outFrames < 1 )
		outFrames = 1;

	sfx->data = malloc( outFrames * info.channels * sizeof( short ) );
	sfx->frames = outFrames;
	sfx->channels = info.channels;

	if ( info.rate == dma.speed ) {
		for ( i = 0; i < n; i++ )
			sfx->data[i] = (short)lrintf( pcm[i] * 32767.0f );
	} else {
		SP_Resample( pcm, info.samples, info.channels, info.rate, dma.speed, sfx->data, outFrames );
	}

	free( pcm );
	return qtrue;
}


static spSfx_t *SP_FindSfx( const char *name ) {
	unsigned int hash;
	spSfx_t *sfx;
	int i;

	if ( !name || !name[0] ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Sound name is empty\n" );
		return NULL;
	}
	if ( strlen( name ) >= MAX_QPATH ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Sound name is too long: %s\n", name );
		return NULL;
	}
	if ( name[0] == '*' ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Tried to load player sound directly: %s\n", name );
		return NULL;
	}

	hash = SP_HashName( name );
	for ( sfx = sp_sfxHash[hash]; sfx; sfx = sfx->hashNext ) {
		if ( !Q_stricmp( sfx->name, name ) )
			return sfx;
	}

	if ( sp_numSfx >= SP_MAX_SFX ) {
		Com_Error( ERR_FATAL, "SP_FindSfx: out of sfx slots" );
	}

	i = sp_numSfx++;
	sfx = &sp_sfx[i];
	Com_Memset( sfx, 0, sizeof( *sfx ) );
	Q_strncpyz( sfx->name, name, sizeof( sfx->name ) );
	sfx->hashNext = sp_sfxHash[hash];
	sp_sfxHash[hash] = sfx;

	if ( !SP_LoadSfx( sfx ) ) {
		Com_DPrintf( S_COLOR_YELLOW "WARNING: couldn't load sound: %s\n", sfx->name );
		sfx->defaultSound = qtrue;
	}

	return sfx;
}


static void SP_FreeAllSfx( void ) {
	int i;
	for ( i = 0; i < sp_numSfx; i++ ) {
		free( sp_sfx[i].data );
	}
	Com_Memset( sp_sfx, 0, sizeof( sp_sfx ) );
	Com_Memset( sp_sfxHash, 0, sizeof( sp_sfxHash ) );
	sp_numSfx = 0;
}

// =======================================================================
// Spatialization
//
// Everything that decides how a positioned sound reaches the two ears lives
// here. With Steam Audio loaded (and s_spatialHRTF 1) every positioned voice
// goes through its own HRTF filter, which carries height and front/back.
// Otherwise the classic pan law is used (left/right only).
// =======================================================================

/*
================
Movers

Doors, platforms and other brush entities, as of the latest snapshot,
placed where they are at the client's current time. Gathered once per
frame on the main thread (SP_UpdateMovers) and traced with the world.
================
*/
typedef struct {
	clipHandle_t	model;
	vec3_t			origin;
	vec3_t			angles;
	vec3_t			absmin, absmax;		// world-space bounds (a sphere's box if rotated)
} spMover_t;

static spMover_t	sp_movers[SP_MAX_MOVERS];
static int			sp_numMovers;
static int			sp_moversMap;		// CM_NumInlineModels() when they were collected


// the game's BG_EvaluateTrajectory, which the engine doesn't have
static void SP_EvaluateTrajectory( const trajectory_t *tr, int atTime, vec3_t result ) {
	float deltaTime, phase;

	switch ( tr->trType ) {
	case TR_LINEAR:
		deltaTime = ( atTime - tr->trTime ) * 0.001f;
		VectorMA( tr->trBase, deltaTime, tr->trDelta, result );
		break;
	case TR_LINEAR_STOP:
		if ( atTime > tr->trTime + tr->trDuration )
			atTime = tr->trTime + tr->trDuration;
		deltaTime = ( atTime - tr->trTime ) * 0.001f;
		if ( deltaTime < 0.0f )
			deltaTime = 0.0f;
		VectorMA( tr->trBase, deltaTime, tr->trDelta, result );
		break;
	case TR_SINE:
		phase = tr->trDuration ? sinf( (float)( atTime - tr->trTime ) / tr->trDuration * 2.0f * (float)M_PI ) : 0.0f;
		VectorMA( tr->trBase, phase, tr->trDelta, result );
		break;
	case TR_GRAVITY:
		deltaTime = ( atTime - tr->trTime ) * 0.001f;
		VectorMA( tr->trBase, deltaTime, tr->trDelta, result );
		result[2] -= 0.5f * 800.0f * deltaTime * deltaTime;		// DEFAULT_GRAVITY
		break;
	default:	// TR_STATIONARY, TR_INTERPOLATE
		VectorCopy( tr->trBase, result );
		break;
	}
}


static void SP_UpdateMovers( void ) {
	const int numModels = CM_NumInlineModels();
	int i;

	sp_numMovers = 0;
	sp_moversMap = numModels;
	if ( cls.state != CA_ACTIVE || !cl.snap.valid || numModels <= 1 )
		return;

	for ( i = 0; i < cl.snap.numEntities && sp_numMovers < SP_MAX_MOVERS; i++ ) {
		const entityState_t *es = &cl.parseEntities[( cl.snap.parseEntitiesNum + i ) & ( MAX_PARSE_ENTITIES - 1 )];
		spMover_t *m;
		vec3_t mins, maxs;

		if ( es->solid != SOLID_BMODEL || es->modelindex <= 0 || es->modelindex >= numModels )
			continue;
		m = &sp_movers[sp_numMovers];
		m->model = CM_InlineModel( es->modelindex );
		SP_EvaluateTrajectory( &es->pos, cl.serverTime, m->origin );
		SP_EvaluateTrajectory( &es->apos, cl.serverTime, m->angles );
		CM_ModelBounds( m->model, mins, maxs );
		if ( m->angles[0] || m->angles[1] || m->angles[2] ) {
			const float r = RadiusFromBounds( mins, maxs );
			VectorSet( mins, -r, -r, -r );
			VectorSet( maxs, r, r, r );
		}
		VectorAdd( m->origin, mins, m->absmin );
		VectorAdd( m->origin, maxs, m->absmax );
		sp_numMovers++;
	}
}


static qboolean SP_Solid( const vec3_t p, const spMover_t *mover ) {
	if ( mover )
		return ( CM_TransformedPointContents( p, mover->model, mover->origin, mover->angles ) & CONTENTS_SOLID ) != 0;
	return ( CM_PointContents( p, 0 ) & CONTENTS_SOLID ) != 0;
}


// does the segment a-b (grown by pad) touch the box?
static qboolean SP_SegmentTouchesBox( const vec3_t a, const vec3_t b, float pad, const vec3_t mins, const vec3_t maxs ) {
	float t0 = 0.0f, t1 = 1.0f;
	int i;

	for ( i = 0; i < 3; i++ ) {
		const float lo = mins[i] - pad, hi = maxs[i] + pad, d = b[i] - a[i];
		if ( fabsf( d ) < 1e-6f ) {
			if ( a[i] < lo || a[i] > hi )
				return qfalse;
		} else {
			float ta = ( lo - a[i] ) / d, tb = ( hi - a[i] ) / d;
			if ( ta > tb ) { const float t = ta; ta = tb; tb = t; }
			if ( ta > t0 ) t0 = ta;
			if ( tb < t1 ) t1 = tb;
			if ( t0 > t1 )
				return qfalse;
		}
	}
	return qtrue;
}


/*
================
SP_WallThickness

Distance from entry (just inside a wall of the world, or of mover) along
dir until the point is no longer solid, up to maxDist.
================
*/
static float SP_WallThickness( const vec3_t entry, const vec3_t dir, float maxDist, const spMover_t *mover ) {
	vec3_t p;
	float inside = 0.0f, outside, step = SP_OCCL_STEP;
	int i;

	for ( outside = step; outside < maxDist; outside += step ) {
		VectorMA( entry, outside, dir, p );
		if ( !SP_Solid( p, mover ) )
			break;
		inside = outside;
	}
	if ( outside >= maxDist )
		return maxDist;
	// narrow down the exit
	for ( i = 0; i < 3; i++ ) {
		const float mid = 0.5f * ( inside + outside );
		VectorMA( entry, mid, dir, p );
		if ( SP_Solid( p, mover ) )
			inside = mid;
		else
			outside = mid;
	}
	return 0.5f * ( inside + outside );
}


/*
================
SP_RayLoss

Sound lost along one ray, per band (dB), from every wall it passes through.
Each wall follows the mass law: 6 dB more per octave and per doubling of
mass (thickness times density). A 16-unit stone wall costs 6/18/30 dB in
the low/mid/high bands. Returns qfalse if the ray starts inside a wall.
================
*/
static const float sp_wallRefLoss[SP_OCCL_BANDS] = { 6.0f, 18.0f, 30.0f };

static void SP_AddWallLoss( float loss[SP_OCCL_BANDS], float thick, int surfaceFlags ) {
	// metal surfaces count as denser
	const float mass = MAX( thick, 1.0f ) * ( ( surfaceFlags & SURF_METALSTEPS ) ? 2.0f : 1.0f );
	int b;
	for ( b = 0; b < SP_OCCL_BANDS; b++ ) {
		const float l = sp_wallRefLoss[b] + 20.0f * log10f( mass / SP_OCCL_REF_THICK );
		if ( l > 0.0f )
			loss[b] += l;
	}
}

static qboolean SP_RayLoss( const vec3_t start, const vec3_t end, const spMover_t **movers, int numMovers,
	float loss[SP_OCCL_BANDS], qboolean *blocked ) {
	vec3_t dir, pos;
	trace_t tr;
	float remaining, length;
	int walls, b, m;

	for ( b = 0; b < SP_OCCL_BANDS; b++ )
		loss[b] = 0.0f;
	*blocked = qfalse;

	VectorSubtract( end, start, dir );
	length = remaining = VectorNormalize( dir );
	VectorCopy( start, pos );

	// doors and platforms: each one the ray passes through, once
	for ( m = 0; m < numMovers; m++ ) {
		vec3_t entry;
		float thick;

		if ( !SP_SegmentTouchesBox( start, end, 0.0f, movers[m]->absmin, movers[m]->absmax ) )
			continue;
		CM_TransformedBoxTrace( &tr, start, end, vec3_origin, vec3_origin, movers[m]->model, CONTENTS_SOLID,
			movers[m]->origin, movers[m]->angles, qfalse );
		if ( tr.startsolid || tr.fraction >= 1.0f )
			continue;		// listener inside it (riding it), or clear
		*blocked = qtrue;
		VectorMA( tr.endpos, 0.5f, dir, entry );
		thick = SP_WallThickness( entry, dir, MIN( length * ( 1.0f - tr.fraction ), SP_OCCL_MAX_THICK ), movers[m] );
		SP_AddWallLoss( loss, thick, tr.surfaceFlags );
	}


	for ( walls = 0; walls < SP_OCCL_MAX_WALLS && remaining > 0.0f; walls++ ) {
		vec3_t entry;
		float travelled, thick;

		CM_BoxTrace( &tr, pos, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
		if ( tr.startsolid && walls == 0 )
			return qfalse;
		if ( tr.fraction >= 1.0f )
			break;
		*blocked = qtrue;

		travelled = Distance( pos, tr.endpos );
		remaining -= travelled;
		VectorMA( tr.endpos, 0.5f, dir, entry );
		thick = SP_WallThickness( entry, dir, MIN( remaining, SP_OCCL_MAX_THICK ), NULL );
		if ( thick < 1.0f )
			thick = 1.0f;
		SP_AddWallLoss( loss, thick, tr.surfaceFlags );

		VectorMA( entry, thick + 0.5f, dir, pos );
		remaining -= thick + 1.0f;
	}
	return qtrue;
}


/*
================
SP_Occlusion

How much of a sound at source is hidden from the listener by world
geometry, per band: traces from the listener to the source and to four
points on a disc around it (facing the listener), and averages what gets
through each ray by energy, so open rays dominate. Fills loss[] in dB and
returns the fraction of rays blocked. Doors, platforms and other brush
entities count too (s_occlusionMovers), except one the sound comes from.
================
*/
static float SP_Occlusion( const vec3_t listener, const vec3_t source, float loss[SP_OCCL_BANDS] ) {
	const float strength = s_occlusionStrength->value, maxLoss = s_occlusionMaxLoss->value;
	const spMover_t *movers[SP_MAX_MOVERS];
	vec3_t dir, side, up, end;
	double through[SP_OCCL_BANDS] = { 0.0, 0.0, 0.0 };
	float dist, rayLoss[SP_OCCL_BANDS];
	qboolean blockedRay;
	int i, b, rays = 0, blocked = 0, numMovers = 0;

	for ( b = 0; b < SP_OCCL_BANDS; b++ )
		loss[b] = 0.0f;
	if ( CM_NumInlineModels() <= 0 )
		return 0.0f;	// no map loaded

	VectorSubtract( source, listener, dir );
	dist = VectorNormalize( dir );
	if ( dist <= SP_OCCL_PULLBACK * 2.0f )
		return 0.0f;
	PerpendicularVector( side, dir );
	CrossProduct( dir, side, up );

	// movers near the path, other than one the sound comes from (a door's
	// own sound plays from inside the door)
	// movers are collected once per cgame frame: after a map change, until
	// the new map's first frame, the list still names the old map's models
	if ( sp_numMovers && ( sp_moversMap != CM_NumInlineModels() || cls.state != CA_ACTIVE ) )
		sp_numMovers = 0;
	if ( s_occlusionMovers->integer ) {
		for ( i = 0; i < sp_numMovers; i++ ) {
			const spMover_t *m = &sp_movers[i];
			if ( !SP_SegmentTouchesBox( listener, source, SP_OCCL_RADIUS, m->absmin, m->absmax ) )
				continue;
			if ( SP_SegmentTouchesBox( source, source, 8.0f, m->absmin, m->absmax ) )
				continue;
			movers[numMovers++] = m;
		}
	}

	for ( i = 0; i < SP_OCCL_RAYS; i++ ) {
		VectorCopy( source, end );
		if ( i == 1 ) VectorMA( end, SP_OCCL_RADIUS, side, end );
		else if ( i == 2 ) VectorMA( end, -SP_OCCL_RADIUS, side, end );
		else if ( i == 3 ) VectorMA( end, SP_OCCL_RADIUS, up, end );
		else if ( i == 4 ) VectorMA( end, -SP_OCCL_RADIUS, up, end );

		// an offset point inside a wall says nothing about the path to the sound
		if ( i > 0 && ( CM_PointContents( end, 0 ) & CONTENTS_SOLID ) )
			continue;

		VectorMA( end, -SP_OCCL_PULLBACK, dir, end );
		if ( !SP_RayLoss( listener, end, movers, numMovers, rayLoss, &blockedRay ) ) {
			for ( b = 0; b < SP_OCCL_BANDS; b++ )
				loss[b] = 0.0f;
			return 0.0f;	// listener inside geometry (noclip): don't muffle everything
		}
		rays++;
		if ( blockedRay )
			blocked++;
		// cap the loss but keep its tilt, so heavily blocked sounds stay
		// audible and still sound muffled rather than just quiet
		{
			float worst = 0.0f, scale = strength;
			for ( b = 0; b < SP_OCCL_BANDS; b++ )
				worst = MAX( worst, rayLoss[b] * strength );
			if ( worst > maxLoss )
				scale *= maxLoss / worst;
			for ( b = 0; b < SP_OCCL_BANDS; b++ )
				through[b] += pow( 10.0, -rayLoss[b] * scale / 10.0 );
		}
	}
	if ( !rays )
		return 0.0f;

	for ( b = 0; b < SP_OCCL_BANDS; b++ )
		loss[b] = (float)MAX( 0.0, -10.0 * log10( through[b] / rays ) ) + 0.0f;	// no -0
	return (float)blocked / rays;
}


/*
================
SP_Occlude

Applies occlusion to one block of a voice (a, and b when stereo): moves
each band's loss towards its target (gliding, in dB), then splits the
signal into low/mid/high (complementary one-pole pairs at 500 Hz and 2 kHz,
which add back to the input exactly) and weights the bands, ramping
across the block. Unoccluded voices are left untouched.
================
*/
static void SP_Occlude( spSpatial_t *sp, float *a, float *b ) {
	const float maxStep = 60.0f * sp_block / ( SP_OCCL_GLIDE * dma.speed );
	float g0[SP_OCCL_BANDS], dg[SP_OCCL_BANDS];
	float c1, c2;
	float *chans[2];
	qboolean any = qfalse;
	int c, i, k;

	for ( k = 0; k < SP_OCCL_BANDS; k++ ) {
		float from = sp->occlCurrent[k], to, d;
		d = sp->occlTarget[k] - from;
		if ( d > maxStep ) d = maxStep;
		else if ( d < -maxStep ) d = -maxStep;
		to = from + d;
		if ( to < 0.01f ) to = 0.0f;
		sp->occlCurrent[k] = to;
		if ( from > 0.0f || to > 0.0f )
			any = qtrue;
		g0[k] = powf( 10.0f, -from / 20.0f );
		dg[k] = ( powf( 10.0f, -to / 20.0f ) - g0[k] ) / sp_block;
	}
	if ( !any ) {
		sp->occlEngaged = qfalse;
		return;
	}

	c1 = 1.0f - expf( -2.0f * (float)M_PI * 500.0f / dma.speed );
	c2 = 1.0f - expf( -2.0f * (float)M_PI * 2000.0f / dma.speed );

	chans[0] = a;
	chans[1] = b;
	for ( c = 0; c < 2 && chans[c]; c++ ) {
		float *x = chans[c];
		float *st = sp->occlState[c];
		if ( !sp->occlEngaged ) {
			// start settled on the signal to avoid a click
			st[0] = st[1] = x[0];
			st[2] = st[3] = 0.0f;
		}
		for ( i = 0; i < sp_block; i++ ) {
			float low, rest, mid;
			st[0] += c1 * ( x[i] - st[0] );
			st[1] += c1 * ( st[0] - st[1] );
			low = st[1];
			rest = x[i] - low;
			st[2] += c2 * ( rest - st[2] );
			st[3] += c2 * ( st[2] - st[3] );
			mid = st[3];
			x[i] = low * ( g0[0] + dg[0] * i ) + mid * ( g0[1] + dg[1] * i ) + ( rest - mid ) * ( g0[2] + dg[2] * i );
		}
	}
	sp->occlEngaged = qtrue;
}


/*
================
Reflection slots

Each slot is one sound position in the reflection simulation and the
pathing. Sounds close together reflect almost the same way, so voices within
SP_REFL_GROUP of a slot are summed into it, and the slot sits at their
level-weighted centre. Slots run with Steam Audio's reflections, or with the
engine's own pathing (#87) alone.
At most s_reflectionSources slots run; beyond that, sounds join the nearest
one. A slot keeps running after its last input until its reverb has rung
out.
================
*/
typedef struct {
	qboolean	used;
	vec3_t		origin;
	vec3_t		sumPos;				// this block's voices, weighted by level
	float		sumWeight;
	int			lastFed;			// sp_mixtime of the last block with input
	qboolean	fed;				// has input this block
	float		in[SP_MAX_BLOCK];
	qboolean	pathFed;
	float		pathIn[SP_MAX_BLOCK];	// the blocked part of the slot's sounds, for pathing
	int			lastPathFed;		// sp_mixtime of the last block with pathing input
	// the engine's pathing (#87): the paths' voices (searched on the game side, played here)
	pthVoices_t	paths;
} spReflSlot_t;

static spReflSlot_t	sp_refl[SP_REFL_SLOTS];		// render side


static spReflSlot_t *SP_ReflSlot( const vec3_t origin ) {
	const int limit = MIN( sp_rs.reflSources, SP_REFL_SLOTS );
	spReflSlot_t *slot, *nearest = NULL, *free = NULL;
	float best = 0.0f;
	int i, used = 0;

	for ( i = 0, slot = sp_refl; i < SP_REFL_SLOTS; i++, slot++ ) {
		float d;
		if ( !slot->used ) {
			if ( !free )
				free = slot;
			continue;
		}
		used++;
		d = DistanceSquared( slot->origin, origin );
		if ( !nearest || d < best ) {
			nearest = slot;
			best = d;
		}
	}
	if ( nearest && ( best < SP_REFL_GROUP * SP_REFL_GROUP || used >= limit || !free ) )
		return nearest;
	if ( !free )
		return NULL;

	free->used = qtrue;
	free->fed = qfalse;
	free->sumWeight = 0.0f;
	free->lastFed = sp_mixtime;
	VectorCopy( origin, free->origin );
	SPH_ReflectionsReset( free - sp_refl );
	return free;
}


static void SP_ReflSend( spSpatial_t *sp, const float *src ) {
	// to the block's end values (SP_GlideBlock)
	const float g0 = sp->reflCurrent, dg = ( sp->end[3] - sp->reflCurrent ) / sp_block;
	const float p0 = sp->pathCurrent, dp = ( sp->end[4] - sp->pathCurrent ) / sp_block;
	spReflSlot_t *slot;
	int i;

	if ( !sp_rs.slotsActive || !sp->reflKey || ( g0 == 0.0f && sp->end[3] == 0.0f && p0 == 0.0f && sp->end[4] == 0.0f ) )
		return;
	slot = SP_ReflSlot( sp->origin );
	if ( !slot )
		return;
	if ( sp_reflActive ) {
		if ( !slot->fed ) {
			Com_Memset( slot->in, 0, sizeof( slot->in ) );
			slot->fed = qtrue;
		}
		for ( i = 0; i < sp_block; i++ )
			slot->in[i] += src[i] * ( g0 + dg * i );
	}
	if ( p0 != 0.0f || sp->end[4] != 0.0f ) {
		if ( !slot->pathFed ) {
			Com_Memset( slot->pathIn, 0, sizeof( slot->pathIn ) );
			slot->pathFed = qtrue;
		}
		for ( i = 0; i < sp_block; i++ )
			slot->pathIn[i] += src[i] * ( p0 + dp * i );
		slot->lastPathFed = sp_mixtime;
	}
	VectorMA( slot->sumPos, sp->reflTarget + 1e-6f, sp->origin, slot->sumPos );
	slot->sumWeight += sp->reflTarget + 1e-6f;
	slot->lastFed = sp_mixtime;
}


/*
Runs every live slot through its reflections and adds the decoded result
to out (interleaved stereo), then tells the simulation where everything is.
*/
// =======================================================================
// The engine's own decoder of the reflections (s_reflectionDecoder magls, #11)
//
// Steam Audio's reflections come as Ambisonics in the game's world frame
// (SPH_ReflectionsBus). Each block they are rotated into the listener's
// frame, the rotation moving from the last block's orientation to this
// block's, and decoded by the tables' MagLS decoder of the bus's order
// (s_hrtfData, snd_ambisonics.c). The level follows the HRTF's, as the
// renderers' does: the tables' highest-order decoder (DEC5, within 0.1 dB of
// the HRTF at the front for SADIE II D1) plays pink noise from straight
// ahead at SP_HRTF_FRONT_LEVEL (AMB_FrontResponse), as hoa5's direct sound
// does. A low-order decoder's own front response is lower (order 1: 0.7 dB
// for D1), and would lift every reflection by the difference. The sends
// carry Steam Audio's normalisation (sp_saGain), so the decoded sound is
// scaled by the ratio of the two.
// =======================================================================

typedef struct {
	ambBus_t	*bus;
	float		R[AMB_MAX_CHANNELS * AMB_MAX_CHANNELS];	// the last block's rotation
	qboolean	primed;
} spReflDecode_t;

static ambDecoder_t		sp_reflDecoder;		// loaded when there are reflections and tables
static ambRotator_t		sp_reflRotator;
static float			sp_reflDecodeGain;
static spReflDecode_t	sp_reflDecode;		// the main mix's

// a decode state of its own, for a mix apart from the main one (the tests)
static void SP_NewReflDecode( spReflDecode_t *d ) {
	Com_Memset( d, 0, sizeof( *d ) );
	if ( sp_reflDecoder.h )
		d->bus = AMB_CreateBus( &sp_reflDecoder, sp_block );
}

static void SP_FreeReflDecode( spReflDecode_t *d ) {
	AMB_FreeBus( &d->bus );
}

static void SP_ReflDecodeInit( void ) {
	const int order = SPH_ReflectionsOrder();
	const char *path = HD_Path();
	const char *error;
	ambDecoder_t reference;
	float response;

	if ( order < 0 || !path[0] )
		return;
	error = AMB_LoadDecoder( &sp_reflDecoder, path, dma.speed, order );
	if ( error ) {
		Com_Printf( S_COLOR_YELLOW "reflections: no MagLS decoder (%s: %s); s_reflectionDecoder magls plays Steam Audio's\n", path, error );
		return;
	}
	AMB_InitRotator( &sp_reflRotator, order );
	// the level reference: the tables' highest-order decoder, else this one
	if ( !AMB_LoadDecoder( &reference, path, dma.speed, SND_SH_MAX_ORDER ) ) {
		response = AMB_FrontResponse( &reference, sp_block );
		AMB_FreeDecoder( &reference );
	} else {
		response = AMB_FrontResponse( &sp_reflDecoder, sp_block );
	}
	sp_reflDecodeGain = ( response > 1e-6f && sp_saGain > 0.0f ) ? SP_HRTF_FRONT_LEVEL / response / sp_saGain : 0.0f;
	SP_NewReflDecode( &sp_reflDecode );
	Com_Printf( "reflections: MagLS decoder of %s, order %i, %i taps, level from a front response of %.3f\n",
		COM_SkipPath( (char *)path ), order, sp_reflDecoder.taps, response );
}

static void SP_ReflDecodeShutdown( void ) {
	SP_FreeReflDecode( &sp_reflDecode );
	AMB_FreeDecoder( &sp_reflDecoder );
}

// render side, from the settings
static qboolean SP_ReflDecodeMagLS( const spReflDecode_t *d ) {
	return d->bus && sp_rs.hrtf && sp_rs.reflMagLS;
}

/*
================
SP_ReflectionsOut

This block's reflections and paths into l and r, through the decoder that
s_reflectionDecoder picks; axis is the listener's (forward, left, up).
================
*/
static void SP_ReflectionsOut( spReflDecode_t *d, vec3_t axis[3], float *l, float *r ) {
	float world[AMB_MAX_CHANNELS][SP_MAX_BLOCK], pl[SP_MAX_BLOCK], pr[SP_MAX_BLOCK];
	float *w[AMB_MAX_CHANNELS], *in[AMB_MAX_CHANNELS];
	float R[AMB_MAX_CHANNELS * AMB_MAX_CHANNELS], m[3][3];
	const int channels = sp_reflDecoder.channels;
	int c, i;

	if ( !SP_ReflDecodeMagLS( d ) ) {
		SPH_ReflectionsOutput( l, r, sp_rs.hrtf );
		return;
	}
	for ( c = 0; c < channels; c++ )
		w[c] = world[c];
	if ( SPH_ReflectionsBus( w, pl, pr ) < 0 ) {
		Com_Memset( l, 0, sp_block * sizeof( float ) );
		Com_Memset( r, 0, sp_block * sizeof( float ) );
		return;
	}
	for ( i = 0; i < 3; i++ )
		VectorCopy( axis[i], m[i] );
	AMB_Rotation( &sp_reflRotator, (const float (*)[3])m, R );
	if ( !d->primed ) {
		Com_Memcpy( d->R, R, sizeof( float ) * channels * channels );
		d->primed = qtrue;
	}
	for ( c = 0; c < channels; c++ )
		in[c] = AMB_BusInput( d->bus, c );
	AMB_Rotate( channels, d->R, R, (const float *const *)w, in, sp_block );
	Com_Memcpy( d->R, R, sizeof( float ) * channels * channels );
	AMB_Decode( d->bus, l, r );
	for ( i = 0; i < sp_block; i++ ) {
		l[i] = l[i] * sp_reflDecodeGain + pl[i];
		r[i] = r[i] * sp_reflDecodeGain + pr[i];
	}
}

static void SP_MixReflections( float *out ) {
	const int hold = (int)( SP_REFL_HOLD * dma.speed );
	vec3_t origins[SP_REFL_SLOTS];
	qboolean active[SP_REFL_SLOTS];
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	spReflSlot_t *slot;
	int i;

	if ( !sp_rs.slotsActive )
		return;

	if ( sp_reflActive ) {
		SPH_ReflectionsSetLive( sp_rs.reflBounces, sp_rs.reflInterval );
		SPH_PathingSetRender( sp_rs.pathSource ? 1 : 0 );
	}
	for ( i = 0, slot = sp_refl; i < SP_REFL_SLOTS; i++, slot++ ) {
		if ( slot->used && !slot->fed && sp_mixtime - slot->lastFed > hold )
			slot->used = qfalse;		// rung out
		if ( slot->sumWeight > 0.0f ) {
			VectorScale( slot->sumPos, 1.0f / slot->sumWeight, slot->origin );
			VectorClear( slot->sumPos );
			slot->sumWeight = 0.0f;
		}
		active[i] = slot->used;
		VectorCopy( slot->origin, origins[i] );
		if ( slot->used && sp_reflActive
			&& !SPH_ReflectionsProcess( i, slot->fed ? slot->in : NULL, slot->pathFed && !sp_rs.enginePathing ? slot->pathIn : NULL ) )
			slot->used = qfalse;		// rung out
		slot->fed = qfalse;
		slot->pathFed = qfalse;
	}
	if ( !sp_reflActive )
		return;		// the engine's pathing alone: the slots' paths are played by SP_MixPaths

	SP_ReflectionsOut( &sp_reflDecode, sp_listener.axis, l, r );
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}

	SPH_ReflectionsUpdate( sp_listener.origin, sp_listener.axis, (const vec3_t *)origins, active );
}


/*
================
SP_PlaceProbes

Pathing probes for the level in the collision map: on a grid of
s_pathingSpacing, one a little above every walkable floor in each column
(every storey, not just the top one), where a player could stand.
================
*/
#define SP_PROBE_HEIGHT		40.0f		// above the floor (about ear height)
#define SP_PROBE_STEP		16.0f		// when working down through solid
#define SP_MAX_PROBES		16384

static void SP_PlaceProbes( spGeometry_t *geom ) {
	const float spacing = s_pathingSpacing->value;
	vec3_t mins, maxs, p, end;
	trace_t tr;
	float x, y, z;
	int n = 0;

	if ( CM_NumInlineModels() <= 0 )
		return;
	CM_ModelBounds( 0, mins, maxs );
	geom->probes = malloc( SP_MAX_PROBES * sizeof( vec3_t ) );
	geom->probeSpacing = spacing;

	for ( x = mins[0] + 0.5f * spacing; x < maxs[0]; x += spacing ) {
		for ( y = mins[1] + 0.5f * spacing; y < maxs[1]; y += spacing ) {
			z = maxs[2] - 1.0f;
			while ( z > mins[2] && n < SP_MAX_PROBES ) {
				vec3_t probe, up;
				VectorSet( p, x, y, z );
				if ( CM_PointContents( p, 0 ) & CONTENTS_SOLID ) {
					z -= SP_PROBE_STEP;		// work down through the brush
					continue;
				}
				VectorSet( end, x, y, mins[2] - 1.0f );
				CM_BoxTrace( &tr, p, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
				if ( tr.fraction >= 1.0f || tr.allsolid )
					break;
				z = tr.endpos[2] - 1.0f;	// next time, below this floor
				if ( tr.plane.normal[2] < 0.7f || ( tr.surfaceFlags & SURF_SKY ) )
					continue;				// too steep to stand on
				VectorCopy( tr.endpos, probe );
				probe[2] += SP_PROBE_HEIGHT;
				// room to stand, and inside the level (the void outside has no cluster)
				VectorCopy( tr.endpos, up );
				up[2] += 1.0f;
				CM_BoxTrace( &tr, up, probe, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
				if ( tr.fraction < 1.0f || tr.startsolid )
					continue;
				if ( CM_LeafCluster( CM_PointLeafnum( probe ) ) < 0 )
					continue;
				VectorCopy( probe, geom->probes[n] );
				n++;
			}
		}
	}
	if ( n >= SP_MAX_PROBES )
		Com_Printf( S_COLOR_YELLOW "pathing: stopped at %i probes; raise s_pathingSpacing\n", n );
	geom->numProbes = n;
}


// =======================================================================
// The engine's own pathing graph (#87, snd_pathing.c)
// =======================================================================

static char		sp_pathMap[MAX_QPATH];		// the level of the engine's graph

static const char *SP_PathGraphName( const char *bspName ) {
	char base[MAX_QPATH];
	COM_StripExtension( COM_SkipPath( (char *)bspName ), base, sizeof( base ) );
	return va( "spatial/%s.graph", base );
}

#define SP_PATH_BAKE_MS		2		// main thread's time per frame for baking the graph
#define SP_PATH_SEARCHES	4		// slots searched per frame, at most

static int		sp_pathSearches, sp_pathsFound;		// since the start, for s_info
static int64_t	sp_pathSearchUs;

static qboolean SP_EnginePathing( void ) {
	return s_pathing->integer && !Q_stricmp( s_pathingEngine->string, "engine" );
}

static qboolean SP_SlotsActive( void ) {
	return sp_reflActive || SP_EnginePathing();
}

// the level loaded, as a path in the game's file system, into map; "" if none
static void SP_LoadedMap( char *map, int size ) {
	if ( cl.mapname[0] )
		Q_strncpyz( map, cl.mapname, size );
	else if ( Cvar_VariableString( "mapname" )[0] )
		Com_sprintf( map, size, "maps/%s.bsp", Cvar_VariableString( "mapname" ) );
	else
		map[0] = '\0';
}

/*
The engine's graph for the level map, from the probes of SP_PlaceProbes and
its saved bake if there is one. Main thread; the level's collision map must
be loaded.
*/
static void SP_PathSetLevel( const char *map ) {
	spGeometry_t probes;
	void *cache = NULL;
	int size;

	Q_strncpyz( sp_pathMap, map, sizeof( sp_pathMap ) );
	Com_Memset( &probes, 0, sizeof( probes ) );
	SP_PlaceProbes( &probes );
	size = FS_ReadFile( SP_PathGraphName( map ), &cache );
	PTH_SetLevel( (const vec3_t *)probes.probes, probes.numProbes, cache, size > 0 ? size : 0 );
	if ( cache )
		FS_FreeFile( cache );
	free( probes.probes );
}

// saves a finished bake of the graph, once
static void SP_PathSaveBake( void ) {
	int size;
	byte *bake = PTH_TakeBake( &size );
	if ( bake ) {
		FS_WriteFile( SP_PathGraphName( sp_pathMap ), bake, size );
		free( bake );
		Com_Printf( "pathing graph: %s, %s, saved\n", sp_pathMap, PTH_Describe() );
	}
}

/*
The engine's graph for the level map, baked now if it isn't saved (the test
commands). Main thread.
*/
static void SP_PathGraphForLevel( const char *map ) {
	if ( Q_stricmp( map, sp_pathMap ) || !PTH_Ready() )
		SP_PathSetLevel( map );
	while ( PTH_Baking() )
		PTH_Bake( 1000 );
	SP_PathSaveBake();
	Com_Printf( "pathing graph: %s, %s\n", map, PTH_Describe() );
}

/*
Keeps the engine's graph on the level being played and bakes it a slice per
frame. Main thread, without the mixer's lock (the graph is the main
thread's).
*/
static void SP_PathUpdateLevel( void ) {
	const char *want = ( cls.state >= CA_PRIMED && cl.mapname[0] ) ? cl.mapname : "";
	if ( !SP_EnginePathing() || !want[0] )
		return;
	if ( Q_stricmp( want, sp_pathMap ) )
		SP_PathSetLevel( want );
	// video capture isn't played live, and keeps its sound repeatable: baked at once
	if ( !PTH_Ready() && PTH_Bake( CL_VideoRecording() ? 0x7fffffff : SP_PATH_BAKE_MS ) )
		SP_PathSaveBake();
}

/*
Searches the paths of the slots with pathing input, each every
s_reflectionInterval ms of sound and at most SP_PATH_SEARCHES a frame, and
fades the paths of the others. Main thread, under the mixer's lock.
*/
static int		sp_gamePathSearched[SP_REFL_SLOTS];	// game side: render clock of each slot's last search

static void SP_PathSearch( void ) {
	static int next;
	const spSlotView_t *view = SP_SlotView();
	const int mixtime = view->mixtime;
	const int hold = dma.speed;		// a second after a slot's last pathing input
	const int interval = s_reflectionInterval->integer * dma.speed / 1000;
	const qboolean on = SP_EnginePathing() && PTH_Ready() && !Q_stricmp( sp_pathMap,
		( cls.state >= CA_PRIMED && cl.mapname[0] ) ? cl.mapname : "" );
	pthPath_t paths[PTH_MAX_PATHS];
	spCmd_t cmd;
	int i, k, searched = 0;

	cmd.type = SPC_PATHS;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		const int s = ( next + i ) % SP_REFL_SLOTS;
		const spSlotState_t *slot = &view->slots[s];
		const qboolean wanted = on && slot->used && mixtime - slot->lastPathFed < hold;
		cmd.u.paths.slot = s;
		if ( !wanted ) {
			if ( slot->playing ) {
				cmd.u.paths.n = 0;
				SP_Push( &cmd );
			}
			continue;
		}
		if ( searched >= SP_PATH_SEARCHES || ( mixtime - sp_gamePathSearched[s] < interval && mixtime - sp_gamePathSearched[s] >= 0 ) )
			continue;
		{
			const int64_t t0 = Sys_Microseconds();
			const int found = PTH_FindPaths( sp_gameListener.origin, slot->origin, paths, PTH_MAX_PATHS );
			sp_pathSearchUs += Sys_Microseconds() - t0;
			cmd.u.paths.n = found;
			for ( k = 0; k < found; k++ ) {
				VectorCopy( paths[k].arrival, cmd.u.paths.arrival[k] );
				Com_Memcpy( cmd.u.paths.gain[k], paths[k].gain, sizeof( cmd.u.paths.gain[k] ) );
			}
			if ( !SP_Push( &cmd ) )
				continue;		// the queue is full: searched again next frame
			sp_pathSearches++;
			sp_pathsFound += found;
		}
		sp_gamePathSearched[s] = mixtime;
		searched++;
	}
	next = ( next + 1 ) % SP_REFL_SLOTS;
}

// the slots' path voices, on this mix's renderer and bus
static void SP_PathVoicesInit( void ) {
	int i;
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		PTHV_Init( &sp_refl[i].paths, sp_renderer, sp_bus, (float)dma.speed );
}

static void SP_PathVoicesFree( void ) {
	int i;
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		PTHV_Free( &sp_refl[i].paths );
}

// the slots' paths into out (interleaved stereo); before the bus is mixed
static void SP_MixPaths( float *out ) {
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	qboolean any = qfalse;
	int i;

	if ( !sp_rs.slotsActive )
		return;
	Com_Memset( l, 0, sizeof( l ) );
	Com_Memset( r, 0, sizeof( r ) );
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		spReflSlot_t *slot = &sp_refl[i];
		if ( !PTHV_Playing( &slot->paths ) )
			continue;
		PTHV_Render( &slot->paths, slot->pathFed ? slot->pathIn : NULL, sp_listener.axis, sp_block, l, r );
		any = qtrue;
	}
	if ( !any )
		return;
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}
}


static const char *SP_PathCacheName( const char *bspName ) {
	char base[MAX_QPATH];
	COM_StripExtension( COM_SkipPath( (char *)bspName ), base, sizeof( base ) );
	return va( "spatial/%s.paths", base );
}


/*
Saves pathing bakes as they finish, so the next visit loads them. Main thread.
*/
static void SP_PathingSaveBakes( void ) {
	char name[MAX_QPATH];
	byte *data;
	int size;

	if ( !sp_reflActive )
		return;
	if ( SPH_PathingTakeCache( name, sizeof( name ), &data, &size ) ) {
		FS_WriteFile( SP_PathCacheName( name ), data, size );
		Com_Printf( "pathing: baked %s, saved as %s\n", name, SP_PathCacheName( name ) );
		free( data );
	}
	sp_pathReady = SPH_PathingReady();
}


/*
Keeps the reflection scene on the level being played. Main thread. Waits
for the client to have the level's collision map (for the pathing probes).
*/
static void SP_ReflUpdateLevel( const char *override ) {
	const char *want = override ? override : ( cls.state >= CA_PRIMED && cl.mapname[0] ) ? cl.mapname : "";

	if ( !sp_reflActive || !Q_stricmp( want, sp_reflMap ) )
		return;
	Q_strncpyz( sp_reflMap, want, sizeof( sp_reflMap ) );
	if ( want[0] ) {
		spGeometry_t *geom = SP_LoadMapGeometry( want );
		if ( geom && s_pathing->integer ) {
			void *cache;
			const int size = FS_ReadFile( SP_PathCacheName( want ), &cache );
			SP_PlaceProbes( geom );
			if ( size > 0 ) {
				geom->pathCache = malloc( size );
				Com_Memcpy( geom->pathCache, cache, size );
				geom->pathCacheSize = size;
				FS_FreeFile( cache );
			}
		}
		sp_pathReady = qfalse;
		if ( geom )
			Com_Printf( "reflections: %s, %i triangles, %i pathing probes%s\n", want, geom->numTris, geom->numProbes,
				geom->pathCache ? "" : geom->numProbes ? " (baking)" : "" );
		else
			Com_Printf( S_COLOR_YELLOW "reflections: no usable geometry in %s\n", want );
		SPH_ReflectionsSetGeometry( geom );
	} else {
		SPH_ReflectionsSetGeometry( NULL );
	}
}


/*
================
SP_Spatialize

Sets the targets for the next block of a voice of volume masterVol (0..255)
at origin. Head-locked voices (the listener's own sounds) are centred at
full volume, as in the classic mixer.
================
*/
// the glided gains, in one order: left, right, mono (HRTF), reflection send, path send
static void SP_GainCurrents( const spSpatial_t *sp, float g[SP_GAINS] ) {
	g[0] = sp->current[0];
	g[1] = sp->current[1];
	g[2] = sp->monoCurrent;
	g[3] = sp->reflCurrent;
	g[4] = sp->pathCurrent;
}

static void SP_GainTargets( const spSpatial_t *sp, float g[SP_GAINS] ) {
	g[0] = sp->target[0];
	g[1] = sp->target[1];
	g[2] = sp->monoTarget;
	g[3] = sp->reflTarget;
	g[4] = sp->pathTarget;
}

static void SP_SetCurrents( spSpatial_t *sp, const float g[SP_GAINS] ) {
	sp->current[0] = g[0];
	sp->current[1] = g[1];
	sp->monoCurrent = g[2];
	sp->reflCurrent = g[3];
	sp->pathCurrent = g[4];
}


/*
================
SP_GlideBlock

Sets the gains and the direction for the end of the next block: the share
of the glide that block completes, from the values at the last update to
its targets. The gains ramp per sample within the block, from the end of
the previous block to these. Targets changed without an update (a loop
fading out) are followed as well.
================
*/
static void SP_GlideBlock( spSpatial_t *sp ) {
	float to[SP_GAINS], f = 1.0f;
	int i;

	if ( sp->glideLen > sp_block && sp->glidePos + sp_block < sp->glideLen )
		f = (float)( sp->glidePos + sp_block ) / sp->glideLen;
	SP_GainTargets( sp, to );
	for ( i = 0; i < SP_GAINS; i++ )	// at f = 1 the targets themselves, not from + (to - from)
		sp->end[i] = f >= 1.0f ? to[i] : sp->from[i] + ( to[i] - sp->from[i] ) * f;
	if ( f >= 1.0f ) {
		VectorCopy( sp->toDir, sp->endDir );
	} else {
		vec3_t d;
		for ( i = 0; i < 3; i++ )
			d[i] = sp->fromDir[i] + ( sp->toDir[i] - sp->fromDir[i] ) * f;
		// opposite directions blend through zero: keep the target there
		if ( VectorNormalize( d ) > 1e-3f )
			VectorCopy( d, sp->endDir );
		else
			VectorCopy( sp->toDir, sp->endDir );
	}
}


// occl: the game side's occlusion for the voice (SP_OcclUpdate)
static void SP_Spatialize( spSpatial_t *sp, const spListener_t *listener, const vec3_t origin, float masterVol, qboolean headLocked,
	const spOccl_t *occl ) {
	vec3_t dir;
	float dist, atten = 1.0f, lscale, rscale, dot, straight = 0.0f;

	sp->headLocked = headLocked;
	VectorCopy( headLocked ? listener->origin : origin, sp->origin );
	// reflections handle their own distance falloff
	sp->reflTarget = masterVol * sp_rs.reflGain * sp_saGain / 256.0f;

	if ( headLocked ) {
		sp->target[0] = sp->target[1] = masterVol / 256.0f;
		sp->monoTarget = 0.0f;
		VectorSet( sp->dir, 1.0f, 0.0f, 0.0f );
	} else {
		VectorSubtract( origin, listener->origin, dir );
		dist = VectorNormalize( dir );
		straight = dist;

		if ( dist < 1.0f ) {
			// on top of the listener: no meaningful direction
			VectorSet( sp->dir, 1.0f, 0.0f, 0.0f );
		} else {
			VectorRotate( dir, listener->axis, sp->dir );
		}

		dist -= SP_FULLVOLUME;
		if ( dist < 0.0f )
			dist = 0.0f;
		atten = 1.0f - dist * SP_ATTENUATE;
		if ( atten < 0.0f )
			atten = 0.0f;

		dot = -sp->dir[1];	// +1 = fully right, -1 = fully left
		if ( dma.channels == 1 ) {
			lscale = rscale = 1.0f;
		} else {
			rscale = 0.5f * ( 1.0f + dot );
			lscale = 0.5f * ( 1.0f - dot );
			if ( rscale < 0.0f ) rscale = 0.0f;
			if ( lscale < 0.0f ) lscale = 0.0f;
		}

		sp->target[0] = masterVol * atten * lscale / 256.0f;
		sp->target[1] = masterVol * atten * rscale / 256.0f;
		sp->monoTarget = masterVol * atten * sp_hrtfGain / 256.0f;
	}

	sp->occlAmount = occl->amount;
	VectorCopy( occl->loss, sp->occlTarget );

	// pathing carries what occlusion takes off the direct sound (judged by
	// the mid band) round the obstacles, so a sound behind a wall is heard
	// from the doorway it would come through. Steam Audio scales each path
	// by 1/length (in metres) and filters it for the bends; the send undoes
	// that 1/r for the straight-line distance and applies the game's own
	// falloff instead, so an unobstructed path would match the direct sound
	// and a detour costs straight/path length on top of the bends.
	if ( sp_rs.pathing && !headLocked && sp->occlTarget[1] > 0.0f ) {
		// the engine's paths play through the direct sound's renderer, Steam Audio's through its HRTF
		const float norm = sp_rs.enginePathing ? sp_hrtfGain : sp_saGain;
		const float lost = 1.0f - powf( 10.0f, -sp->occlTarget[1] / 20.0f );
		const float metres = MAX( straight / SP_UNITS_PER_METRE, 1.0f );
		sp->pathTarget = masterVol * atten * metres * sp_rs.pathingGain * norm * lost / 256.0f;
	} else {
		sp->pathTarget = 0.0f;
	}

	if ( !sp->primed ) {
		sp->current[0] = sp->target[0];
		sp->current[1] = sp->target[1];
		sp->monoCurrent = sp->monoTarget;
		sp->reflCurrent = sp->reflTarget;
		sp->pathCurrent = sp->pathTarget;
		VectorCopy( sp->occlTarget, sp->occlCurrent );
		sp->occlEngaged = qfalse;
		sp->primed = qtrue;
		VectorCopy( sp->dir, sp->fromDir );
		VectorCopy( sp->dir, sp->toDir );
		VectorCopy( sp->dir, sp->prevDir );
		VectorCopy( sp->dir, sp->endDir );
	} else {
		// an update to a playing voice: glide on from where it is now
		VectorCopy( sp->endDir, sp->fromDir );
		VectorCopy( sp->dir, sp->toDir );
		if ( sp_rs.glide == 2 && sp_glideSpan > 0 ) {
			// reach where the direction will be by the next update, if it keeps turning as it did
			vec3_t ahead;
			int i;
			for ( i = 0; i < 3; i++ )
				ahead[i] = 2.0f * sp->dir[i] - sp->prevDir[i];
			if ( VectorNormalize( ahead ) > 1e-3f )
				VectorCopy( ahead, sp->toDir );
		}
		VectorCopy( sp->dir, sp->prevDir );
	}
	SP_GainCurrents( sp, sp->from );
	sp->glideLen = MAX( sp_glideSpan, sp_block );
	sp->glidePos = 0;
}


// voices of sp_renderer; without one there is no HRTF and sounds are panned.
// bus: the voice's mix's bus (sp_bus, or a test's own from SP_NewBus)
static void *SP_NewVoice( void *bus ) {
	return sp_renderer ? sp_renderer->CreateVoice( bus ) : NULL;
}

// a bus for a mix of its own; NULL for a renderer without buses
static void *SP_NewBus( void ) {
	return ( sp_renderer && sp_renderer->CreateBus ) ? sp_renderer->CreateBus() : NULL;
}

static void SP_FreeBus( void **bus ) {
	if ( *bus && sp_renderer )
		sp_renderer->ReleaseBus( bus );
	*bus = NULL;
}

// adds a block of the bus's sound to out (interleaved stereo), after its voices
static void SP_MixBus( void *bus, float *out ) {
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	int64_t t0;
	int i;
	if ( !bus )
		return;
	t0 = Sys_Microseconds();
	sp_renderer->MixBus( bus, l, r );
	sp_stats.busUs += Sys_Microseconds() - t0;
	sp_stats.busBlocks++;
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}
}

static void SP_FreeVoice( void **voice ) {
	if ( *voice && sp_renderer )
		sp_renderer->ReleaseVoice( voice );
	*voice = NULL;
}

static void SP_ClearVoice( void *voice ) {
	if ( voice && sp_renderer )
		sp_renderer->ResetVoice( voice );
}


/*
================
SP_HRTFMode

How the direct sound is rendered, for s_info and the test commands.
================
*/
static const char *SP_HRTFMode( void ) {
	if ( !sp_renderer || !s_spatialHRTF->integer )
		return "stereo pan";
	if ( sp_renderer == &sr_steamAudio )
		return va( "HRTF, %s interpolation", s_hrtfInterpolation->string );
	return va( "HRTF, %s renderer", sp_renderer->name );
}


static qboolean SP_UseHRTF( const spSpatial_t *sp ) {
	return sp->hrtf && !sp->headLocked && sp_rs.hrtf && dma.channels == 2;
}


/*
================
SP_Read

Reads up to sp_block frames of a voice from *phase, advancing by rate per
frame, into left/right (or mono when right is NULL, stereo sounds are
averaged). Unread frames are zeroed. Returns the frames read (less than
sp_block only for a one-shot that ended).
================
*/
static int SP_Read( const spSfx_t *sfx, double *phase, double rate, qboolean loop, float *left, float *right ) {
	const short *data = sfx->data;
	const int frames = sfx->frames;
	const float scale = 1.0f / 32768.0f;
	int i, n = 0;

	if ( data && frames > 0 && rate == 1.0 && !loop ) {
		// one-shot at native rate: integer stepping
		const int p = (int)*phase;
		n = frames - p;
		if ( n > sp_block ) n = sp_block;
		if ( n < 0 ) n = 0;
		for ( i = 0; i < n; i++ ) {
			float l, r;
			if ( sfx->channels == 2 ) {
				l = data[( p + i ) * 2] * scale;
				r = data[( p + i ) * 2 + 1] * scale;
			} else {
				l = r = data[p + i] * scale;
			}
			if ( right ) {
				left[i] = l;
				right[i] = r;
			} else {
				left[i] = 0.5f * ( l + r );
			}
		}
		*phase = p + n;
	} else if ( data && frames > 0 ) {
		// looping and/or resampled (doppler): linear interpolation
		for ( i = 0; i < sp_block; i++ ) {
			double ph = *phase;
			int a, b;
			float f, l, r;

			if ( ph >= frames ) {
				if ( !loop )
					break;
				ph = fmod( ph, frames );
			}
			a = (int)ph;
			b = a + 1;
			if ( b >= frames )
				b = loop ? 0 : a;
			f = (float)( ph - a );

			if ( sfx->channels == 2 ) {
				l = ( data[a * 2] + f * ( data[b * 2] - data[a * 2] ) ) * scale;
				r = ( data[a * 2 + 1] + f * ( data[b * 2 + 1] - data[a * 2 + 1] ) ) * scale;
			} else {
				l = r = ( data[a] + f * ( data[b] - data[a] ) ) * scale;
			}
			if ( right ) {
				left[i] = l;
				right[i] = r;
			} else {
				left[i] = 0.5f * ( l + r );
			}
			*phase = ph + rate;
			n++;
		}
	}

	for ( i = n; i < sp_block; i++ ) {
		left[i] = 0.0f;
		if ( right )
			right[i] = 0.0f;
	}
	return n;
}


/*
================
SP_MixVoice

Mixes one block of a voice into out (interleaved stereo), ramping gains
from the previous block's values to the targets. Returns the frames read.
================
*/
static int SP_MixVoice( const spSfx_t *sfx, double *phase, double rate, qboolean loop, spSpatial_t *sp, float *out ) {
	float a[SP_MAX_BLOCK], b[SP_MAX_BLOCK];
	const float step = 1.0f / sp_block;
	int i, n;

	vec3_t startDir;

	VectorCopy( sp->endDir, startDir );
	SP_GlideBlock( sp );

	if ( SP_UseHRTF( sp ) ) {
		float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
		const float g0 = sp->monoCurrent, dg = ( sp->end[2] - sp->monoCurrent ) * step;
		n = SP_Read( sfx, phase, rate, loop, a, NULL );
		SP_ReflSend( sp, a );
		SP_Occlude( sp, a, NULL );
		for ( i = 0; i < sp_block; i++ )
			a[i] *= g0 + dg * i;
		{
			const int64_t t0 = Sys_Microseconds();
			sp_renderer->Process( sp->hrtf, a, startDir, sp->endDir, l, r );
			sp_stats.hrtfUs += Sys_Microseconds() - t0;
			sp_stats.hrtfBlocks++;
		}
		for ( i = 0; i < sp_block; i++ ) {
			out[i * 2] += l[i];
			out[i * 2 + 1] += r[i];
		}
		sp->tail = qtrue;
	} else {
		const float l0 = sp->current[0], dl = ( sp->end[0] - sp->current[0] ) * step;
		const float r0 = sp->current[1], dr = ( sp->end[1] - sp->current[1] ) * step;
		n = SP_Read( sfx, phase, rate, loop, a, b );
		if ( sp_rs.slotsActive && sp->reflKey ) {
			float m[SP_MAX_BLOCK];
			for ( i = 0; i < sp_block; i++ )
				m[i] = 0.5f * ( a[i] + b[i] );
			SP_ReflSend( sp, m );
		}
		SP_Occlude( sp, a, b );
		for ( i = 0; i < sp_block; i++ ) {
			out[i * 2] += a[i] * ( l0 + dl * i );
			out[i * 2 + 1] += b[i] * ( r0 + dr * i );
		}
	}

	SP_SetCurrents( sp, sp->end );
	sp->glidePos += sp_block;
	return n;
}


/*
================
SP_MixTail

Mixes the remaining output of a voice's HRTF filter after its sound ended.
================
*/
static void SP_MixTail( spSpatial_t *sp, float *out ) {
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	int i;
	if ( !sp->hrtf || !sp->tail )
		return;
	sp->tail = sp_renderer->Tail( sp->hrtf, l, r );
	for ( i = 0; i < sp_block; i++ ) {
		out[i * 2] += l[i];
		out[i * 2 + 1] += r[i];
	}
}

// =======================================================================
// Mixing (render side)
// =======================================================================

static void SP_ChannelFree( spChannel_t *ch ) {
	const int i = ch - sp_channels;
	// hand the filter over so its tail can play out
	sp_chanTail[i].hrtf = ch->spatial.hrtf;
	sp_chanTail[i].tail = ch->spatial.tail;
	if ( ch->sfx )
		Snd_AtomicSet( &sp_chanDone[i], ch->seq );		// the game side may use the slot again
	Com_Memset( ch, 0, sizeof( *ch ) );
}


static void SP_LoopStopped( int entnum ) {
	sp_entities[entnum].playing = NULL;
	sp_entities[entnum].spatial.primed = qfalse;
	Snd_AtomicSet( &sp_loopPlaying[entnum], 0 );
}


// =======================================================================
// Master limiter
//
// HRTF, reflections and sound coming round corners all add energy, so a
// loud fight can go over full scale, and hard clipping it is heard as pops.
// Before conversion the mix goes through a peak limiter with no lookahead
// (#2: nothing on the direct path may delay it): when a frame would go over
// the ceiling the gain drops at once to what that frame needs, then recovers
// over about 80 ms. Only the first peak of a loud sound is flattened; the
// rest pass at the reduced gain instead of being clipped one after another.
// Audio below the ceiling passes unchanged.
// =======================================================================

#define SP_LIM_CEILING	0.98f
#define SP_LIM_RELEASE	0.08f	// seconds

static float	sp_limGain;

static void SP_LimiterReset( void ) {
	sp_limGain = 1.0f;
}

static void SP_Limit( float *buf, int frames ) {
	const float release = 1.0f - expf( -1.0f / ( SP_LIM_RELEASE * dma.speed ) );
	int i;

	for ( i = 0; i < frames; i++ ) {
		const float peak = MAX( fabsf( buf[i * 2] ), fabsf( buf[i * 2 + 1] ) );
		sp_limGain += ( 1.0f - sp_limGain ) * release;
		if ( peak * sp_limGain > SP_LIM_CEILING )
			sp_limGain = SP_LIM_CEILING / peak;
		if ( sp_limGain < sp_stats.limMin )
			sp_stats.limMin = sp_limGain;
		buf[i * 2] *= sp_limGain;
		buf[i * 2 + 1] *= sp_limGain;
	}
}

// =======================================================================
// Taking what the game side sent (render side)
//
// Commands are taken in the order they were pushed. S_Respatialize's
// snapshot applies where its SPC_RESPATIALIZE stands in the queue, so a
// sound started after it in the same frame is placed with the new pose;
// the loop set and the doppler rates of each later publish apply before the
// next block. With the mixer thread the game side can be ahead: a marker
// then applies the latest snapshot, and markers already covered are skipped.
// =======================================================================

static const spSnapshot_t	*sp_snapFront;	// the last snapshot taken

static void SP_ApplyStart( const spStartCmd_t *c ) {
	spChannel_t *ch = &sp_channels[c->slot];

	Com_Memset( ch, 0, sizeof( *ch ) );
	ch->sfx = c->sfx;
	ch->seq = c->seq;
	ch->masterVol = c->masterVol;

	// this slot's HRTF filter: drop any tail from its previous sound
	ch->spatial.hrtf = sp_chanHRTF[c->slot];
	sp_chanTail[c->slot].tail = qfalse;
	SP_ClearVoice( ch->spatial.hrtf );

	// reflections are shared per entity, or per channel for sounds at a fixed spot
	ch->spatial.reflKey = 1 + ( c->fixedOrigin ? MAX_GENTITIES + c->slot : c->entnum );

	// spatialize now so the first block has the right gains
	SP_Spatialize( &ch->spatial, &sp_listener, c->origin, ch->masterVol, c->headLocked, &c->occl );
}


static void SP_ApplyRespatialize( const spSnapshot_t *snap ) {
	spChannel_t *ch;
	spEntity_t *ent;
	int i;

	sp_respatApplied = snap->respatSeq;
	sp_glideSpan = snap->glideSpan;
	sp_listener = snap->listener;

	for ( i = 0, ch = sp_channels; i < MAX_CHANNELS; i++, ch++ ) {
		const spChanInput_t *in = &snap->chans[i];
		// a slot the game side has since given another sound is placed by its START
		if ( !ch->sfx || in->seq != ch->seq )
			continue;
		// the listener's own sounds are always full volume and centred
		SP_Spatialize( &ch->spatial, &sp_listener, in->origin, ch->masterVol, in->headLocked, &in->occl );
	}

	for ( i = 0, ent = sp_entities; i < MAX_GENTITIES; i++, ent++ ) {
		const spLoopInput_t *in = ( i < snap->numLoops ) ? &snap->loops[i] : NULL;
		if ( in && in->sfx ) {
			if ( ent->playing != in->sfx ) {
				// new or changed loop: start on the shared cycle, like the classic mixer
				ent->playing = in->sfx;
				ent->phase = (unsigned)( sp_mixtime - sp_loopEpoch ) % in->sfx->frames;
				ent->spatial.primed = qfalse;
				ent->spatial.reflKey = 1 + i;
				if ( !ent->spatial.hrtf )
					ent->spatial.hrtf = in->voice;
				SP_ClearVoice( ent->spatial.hrtf );
				Snd_AtomicSet( &sp_loopPlaying[i], 1 + (int)( in->sfx - sp_sfx ) );
			}
			SP_Spatialize( &ent->spatial, &sp_listener, in->origin, in->kill ? SP_MASTER_VOL : SP_SPHERE_VOL, qfalse, &in->occl );
		} else if ( ent->playing ) {
			// fade out over the next block instead of cutting off
			ent->spatial.target[0] = ent->spatial.target[1] = 0.0f;
			ent->spatial.monoTarget = 0.0f;
			ent->spatial.reflTarget = 0.0f;
			ent->spatial.pathTarget = 0.0f;
		}
	}
}


static void SP_ApplyLive( const spSnapshot_t *snap ) {
	int i;
	for ( i = 0; i < MAX_GENTITIES; i++ ) {
		spEntity_t *ent = &sp_entities[i];
		if ( i < snap->numLoops ) {
			ent->active = snap->live[i].active;
			ent->doppler = snap->live[i].doppler;
			ent->dopplerScale = snap->live[i].dopplerScale;
		} else {
			ent->active = qfalse;
		}
	}
}


// respatialize: at an SPC_RESPATIALIZE, apply the pose too if it is newer
static void SP_TakeSnapshot( qboolean respatialize ) {
	const spSnapshot_t *snap = SP_TripleTake( &sp_snapLink );
	if ( snap ) {
		sp_snapFront = snap;
		SP_ApplyLive( snap );
	}
	if ( respatialize && sp_snapFront && sp_snapFront->respatSeq - sp_respatApplied > 0 )
		SP_ApplyRespatialize( sp_snapFront );
}


// the engine's paths of a slot (SP_PathSearch)
static void SP_ApplyPaths( const spPathsCmd_t *c ) {
	pthPath_t paths[PTH_MAX_PATHS];
	int i;
	if ( c->slot < 0 || c->slot >= SP_REFL_SLOTS || c->n < 0 || c->n > PTH_MAX_PATHS )
		return;
	for ( i = 0; i < c->n; i++ ) {
		VectorCopy( c->arrival[i], paths[i].arrival );
		Com_Memcpy( paths[i].gain, c->gain[i], sizeof( paths[i].gain ) );
	}
	PTHV_SetPaths( &sp_refl[c->slot].paths, paths, c->n );
}


// the reflection slots, for the game side's path search
static void SP_PublishSlots( void ) {
	spSlotView_t *v = SP_TripleBack( &sp_slotLink );
	int i;
	v->mixtime = sp_mixtime;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		const spReflSlot_t *slot = &sp_refl[i];
		v->slots[i].used = slot->used;
		v->slots[i].playing = PTHV_Playing( &slot->paths );
		VectorCopy( slot->origin, v->slots[i].origin );
		v->slots[i].lastPathFed = slot->lastPathFed;
	}
	SP_TriplePublish( &sp_slotLink );
}


// voices only: the game side clears its own tables (SP_GameStopAll)
static void SP_StopAllVoices( void ) {
	int i;
	for ( i = 0; i < MAX_CHANNELS; i++ ) {
		SP_ChannelFree( &sp_channels[i] );
		sp_chanTail[i].tail = qfalse;
		SP_ClearVoice( sp_chanHRTF[i] );
	}
	for ( i = 0; i < MAX_GENTITIES; i++ ) {
		sp_entities[i].active = qfalse;
		SP_LoopStopped( i );
	}
}


/*
================
SP_Drain

Takes every command the game side has pushed, then its latest snapshot.
Render side: before each block, and in push mode right after each push.
================
*/
static void SP_Drain( void ) {
	const int head = Snd_AtomicGet( &sp_cmdHead );
	int tail = Snd_AtomicGet( &sp_cmdTail );

	while ( tail != head ) {
		const spCmd_t *c = &sp_cmds[tail & ( SP_CMD_QUEUE - 1 )];
		switch ( c->type ) {
		case SPC_START:
			SP_ApplyStart( &c->u.start );
			break;
		case SPC_RESPATIALIZE:
			SP_TakeSnapshot( qtrue );
			break;
		case SPC_STOP_ALL:
			SP_StopAllVoices();
			// the loops stopped: the next respatialize starts them from the latest pose again
			if ( sp_snapFront )
				sp_respatApplied = sp_snapFront->respatSeq - 1;
			break;
		case SPC_SETTINGS:
			sp_rs = c->u.settings;
			break;
		case SPC_CAPTURE_START:
			// how much of the current block was played before depends on
			// timing (more so with the mixer thread): start on a boundary
			sp_stageStart = sp_stageEnd = 0;
			sp_loopEpoch = sp_mixtime;
			SP_LimiterReset();
			break;
		case SPC_PATHS:
			SP_ApplyPaths( &c->u.paths );
			break;
		}
		tail = ( tail + 1 ) & ( 2 * SP_CMD_QUEUE - 1 );
	}
	Snd_AtomicSet( &sp_cmdTail, tail );
	SP_TakeSnapshot( qfalse );
	SP_PublishSlots();
}


// the clocks wrapped (SP_GetSoundtime): everything stops, mixing restarts at t
static void SP_RenderRestart( int t ) {
	SP_StopAllVoices();
	sp_mixtime = t;
	sp_stageStart = sp_stageEnd = 0;
	Snd_AtomicSet( &sp_pubMixtime, sp_mixtime );
	Snd_AtomicSet( &sp_resets, Snd_AtomicGet( &sp_resets ) + 1 );
}


// the render side's and the drive's statistics, for s_info
static void SP_PublishStats( void ) {
	const int asked = Snd_AtomicGet( &sp_statsResets );
	if ( asked != sp_statsResetsSeen ) {
		// s_info printed the values "since the last s_info"
		sp_statsResetsSeen = asked;
		sp_stats.limMin = 1.0f;
		sp_stats.fillMax = 0;
	}
	*(spStats_t *)SP_TripleBack( &sp_statsLink ) = sp_stats;
	SP_TriplePublish( &sp_statsLink );
}


/*
================
SP_MixBlock

Mixes exactly sp_block frames starting at sp_mixtime into out.
================
*/
static void SP_MixBlock( float *out ) {
	// classic mixer: sample * vol(0..255) * (s_volume * 255) / 65536
	float master;
	spChannel_t *ch;
	spEntity_t *ent;
	int i, t, rawEnd;

	SP_Drain();
	master = sp_rs.volume * 255.0f / 256.0f;
	Com_Memset( out, 0, sp_block * 2 * sizeof( float ) );

	// streamed audio is not scaled by s_volume (matches the classic mixer);
	// positions further ahead than the ring holds are not written yet
	rawEnd = Snd_AtomicGet( &sp_rawEnd );
	for ( t = sp_mixtime, i = 0; i < sp_block; i++, t++ ) {
		if ( t - rawEnd >= 0 || rawEnd - t > SP_RAW_FRAMES )
			break;
		out[i * 2] = sp_raw[t & ( SP_RAW_FRAMES - 1 )][0];
		out[i * 2 + 1] = sp_raw[t & ( SP_RAW_FRAMES - 1 )][1];
	}

	if ( master > 0.0f ) {
		float tmp[SP_MAX_BLOCK * 2];
		Com_Memset( tmp, 0, sizeof( tmp ) );

		// one-shot sounds
		for ( i = 0, ch = sp_channels; i < MAX_CHANNELS; i++, ch++ ) {
			double phase;
			if ( !ch->sfx ) {
				SP_MixTail( &sp_chanTail[i], tmp );
				continue;
			}
			phase = ch->pos;
			SP_MixVoice( ch->sfx, &phase, 1.0, qfalse, &ch->spatial, tmp );
			ch->pos = (int)phase;
			if ( ch->pos >= ch->sfx->frames )
				SP_ChannelFree( ch );
		}

		// looping sounds
		for ( i = 0, ent = sp_entities; i < MAX_GENTITIES; i++, ent++ ) {
			const double rate = ent->doppler ? ent->dopplerScale : 1.0;
			if ( !ent->playing )
				continue;
			if ( !ent->active ) {
				ent->spatial.target[0] = ent->spatial.target[1] = 0.0f;
				ent->spatial.monoTarget = 0.0f;
				ent->spatial.reflTarget = 0.0f;
				ent->spatial.pathTarget = 0.0f;
			}
			SP_MixVoice( ent->playing, &ent->phase, rate, qtrue, &ent->spatial, tmp );
			if ( !ent->active && ent->spatial.current[0] == 0.0f && ent->spatial.current[1] == 0.0f
				&& ent->spatial.monoCurrent == 0.0f && ent->spatial.reflCurrent == 0.0f && ent->spatial.pathCurrent == 0.0f ) {
				SP_LoopStopped( i );		// faded out
			}
		}

		SP_MixPaths( tmp );
		SP_MixBus( sp_bus, tmp );
		SP_MixReflections( tmp );

		for ( i = 0; i < sp_block * 2; i++ )
			out[i] += tmp[i] * master;
	}

	if ( sp_rs.testsound ) {
		for ( i = 0; i < sp_block; i++ )
			out[i * 2] = out[i * 2 + 1] = sin( ( sp_mixtime + i ) * 0.1 ) * ( 20000.0f / 32768.0f );
	}

	if ( sp_rs.limiter )
		SP_Limit( out, sp_block );

	sp_mixtime += sp_block;
	Snd_AtomicSet( &sp_pubMixtime, sp_mixtime );
	SP_PublishSlots();
}


/*
================
SP_Render

Produces exactly 'frames' frames of output, mixing whole blocks as needed.
================
*/
static void SP_Render( float *out, int frames ) {
	while ( frames > 0 ) {
		int n;
		if ( sp_stageStart >= sp_stageEnd ) {
			SP_MixBlock( sp_stage );
			sp_stageStart = 0;
			sp_stageEnd = sp_block;
		}
		n = sp_stageEnd - sp_stageStart;
		if ( n > frames )
			n = frames;
		Com_Memcpy( out, sp_stage + sp_stageStart * 2, n * 2 * sizeof( float ) );
		sp_stageStart += n;
		out += n * 2;
		frames -= n;
	}
}

// =======================================================================
// Device output (the drive)
//
// The only code that reads the device clock. It runs on the mixer thread,
// or on the main thread from S_Update (push mode) and for video capture.
// =======================================================================

/*
================
SP_Convert

Converts interleaved stereo float to the device sample format.
Writes dma.channels samples per frame.
================
*/
static void SP_Convert( const float *in, int frames, byte *out, qboolean mute ) {
	int i, c;
	for ( i = 0; i < frames; i++ ) {
		float v[2];
		v[0] = mute ? 0.0f : in[i * 2];
		v[1] = mute ? 0.0f : in[i * 2 + 1];
		if ( dma.channels == 1 )
			v[0] = 0.5f * ( v[0] + v[1] );
		for ( c = 0; c < (int)dma.channels; c++ ) {
			float s = ( c < 2 ) ? v[c] : 0.0f;
			if ( s > 1.0f ) s = 1.0f;
			else if ( s < -1.0f ) s = -1.0f;
			if ( dma.isfloat && dma.samplebits == 32 ) {
				( (float *)out )[i * dma.channels + c] = s;
			} else if ( dma.samplebits == 16 ) {
				( (short *)out )[i * dma.channels + c] = (short)lrintf( s * 32767.0f );
			} else {
				out[i * dma.channels + c] = (byte)( lrintf( s * 127.0f ) + 128 );
			}
		}
	}
}


static void SP_RingWrite( int start, const byte *src, int frames ) {
	const int bpf = dma.channels * dma.samplebits / 8;
	while ( frames > 0 ) {
		const int pos = start % dma.fullsamples;
		int n = dma.fullsamples - pos;
		if ( n > frames )
			n = frames;
		if ( src )
			Com_Memcpy( dma.buffer + pos * bpf, src, n * bpf );
		else
			Com_Memset( dma.buffer + pos * bpf, ( dma.samplebits == 8 ) ? 0x80 : 0, n * bpf );
		if ( src )
			src += n * bpf;
		start += n;
		frames -= n;
	}
}


static void SP_ClearRing( void ) {
	if ( dma.buffer )
		Com_Memset( dma.buffer, ( dma.samplebits == 8 ) ? 0x80 : 0, dma.samples * dma.samplebits / 8 );
}


// clears the device ring if S_ClearSoundBuffer asked since the last time
static void SP_DriveClearRing( void ) {
	const int asks = Snd_AtomicGet( &sp_clearRingAsks );
	if ( asks == sp_clearRingDone )
		return;
	sp_clearRingDone = asks;
	SNDDMA_BeginPainting();
	SP_ClearRing();
	SNDDMA_Submit();
}


static void SP_GetSoundtime( void ) {
	const int samplepos = SNDDMA_GetDMAPos();

	if ( samplepos < sp_oldSamplePos ) {
		sp_dmaBuffers++;
		if ( sp_soundtime > 0x40000000 ) {
			// avoid 32 bit overflow of the frame clocks
			sp_dmaBuffers = 0;
			sp_oldSamplePos = samplepos;
			sp_soundtime = sp_cursor = sp_clearedTo = samplepos / dma.channels;
			SP_RenderRestart( sp_soundtime );
			Snd_AtomicSet( &sp_pubSoundtime, sp_soundtime );
			return;
		}
	}
	sp_oldSamplePos = samplepos;
	sp_soundtime = sp_dmaBuffers * dma.fullsamples + samplepos / dma.channels;

	if ( !sp_clockValid ) {
		sp_cursor = sp_clearedTo = sp_soundtime;
		sp_clockValid = qtrue;
	}
	Snd_AtomicSet( &sp_pubSoundtime, sp_soundtime );
}


static void SP_WriteVideoFrame( void ) {
	// fixed amount of audio per video frame, so captures are deterministic
	const float duration = MAX( (float)dma.speed / cl_aviFrameRate->value, 1.0f );
	const float frameDuration = duration + clc.aviSoundFrameRemainder;
	const int n = (int)frameDuration;
	const int bpf = dma.channels * dma.samplebits / 8;
	static float fbuf[4096 * 2];
	static byte pbuf[4096 * 2 * 4];
	int done;

	clc.aviSoundFrameRemainder = frameDuration - n;
	SPH_ReflectionsSimulate();

	for ( done = 0; done < n; ) {
		int k = n - done;
		if ( k > 4096 )
			k = 4096;
		SP_Render( fbuf, k );
		SP_Convert( fbuf, k, pbuf, qfalse );
		CL_WriteAVIAudioFrame( pbuf, k * bpf );
		done += k;
	}

	sp_cursor += n;
	sp_soundtime = sp_cursor;
	clc.aviFrameEndTime = sp_cursor;
	Snd_AtomicSet( &sp_pubSoundtime, sp_soundtime );

	// the device clock kept running independently: re-sync when recording stops
	sp_clockValid = qfalse;

	// keep the device quiet while recording
	SP_ClearRing();
	SP_PublishStats();
}


/*
================
SP_Idle

While sound is disabled (between levels), keeps the device playing silence
and the clocks in step, so nothing stale replays and resuming isn't an
underrun. Takes the game side's commands, so the queue doesn't fill. Mixer
thread only: the main thread doesn't update while disabled.
================
*/
static void SP_Idle( void ) {
	SP_Drain();
	SP_DriveClearRing();
	SP_GetSoundtime();
	SNDDMA_BeginPainting();
	if ( sp_soundtime - sp_clearedTo > 0 ) {
		int c = sp_soundtime - sp_clearedTo;
		if ( c > dma.fullsamples )
			c = dma.fullsamples;
		SP_RingWrite( sp_soundtime - c, NULL, c );
		sp_clearedTo = sp_soundtime;
	}
	SNDDMA_Submit();
	if ( sp_cursor - sp_soundtime < 0 )
		sp_cursor = sp_soundtime;
}


/*
================
SP_LeadSample

Adds one pump's lead before and after its fill to the current one-second
window, and closes the window after a second of device time.
================
*/
static void SP_LeadSample( int before, int after ) {
	spLeadStats_t *s = &sp_lead;
	const int step = sp_soundtime - s->prevSoundtime;

	if ( !s->fills ) {
		Com_Memset( s, 0, sizeof( *s ) );
		s->start = sp_soundtime;
		s->minBefore = s->stepMin = 0x7fffffff;
	} else if ( step > 0 && step < dma.fullsamples ) {
		s->stepMin = MIN( s->stepMin, step );
		s->stepMax = MAX( s->stepMax, step );
	}
	s->prevSoundtime = sp_soundtime;
	s->fills++;
	s->minBefore = MIN( s->minBefore, before );
	s->maxAfter = MAX( s->maxAfter, after );
	s->sumBefore += before;
	s->sumAfter += after;

	if ( sp_soundtime - s->start >= dma.speed ) {
		sp_stats.leadLast = *s;
		s->fills = 0;
		s->start = sp_soundtime;		// the next sample starts the next window here
	}
}


/*
================
SP_Pump

Fills the device buffer up to the mix-ahead past the play position. Runs on
the mixer thread when there is one, otherwise from S_Update. Must not print
or touch collision.
================
*/
static void SP_Pump( void ) {
	static float fbuf[SP_RAW_FRAMES * 2];
	static byte pbuf[SP_RAW_FRAMES * 2 * 4];
	int end, n, before;

	// the commands, even while the device clock stands still and nothing is mixed
	SP_Drain();
	SP_DriveClearRing();
	SP_GetSoundtime();

	// device consumed what we gave it: skip ahead rather than play stale data
	if ( sp_cursor - sp_soundtime < 0 ) {
		sp_stats.underruns++;
		sp_stats.underrunLate = sp_soundtime - sp_cursor;
		sp_cursor = sp_soundtime;
	}
	before = sp_cursor - sp_soundtime;

	end = sp_soundtime + Snd_AtomicGet( &sp_mixAheadFrames );
	if ( end - sp_soundtime > dma.fullsamples - sp_block )
		end = sp_soundtime + dma.fullsamples - sp_block;
	n = end - sp_cursor;
	if ( n > SP_RAW_FRAMES )
		n = SP_RAW_FRAMES;

	if ( n > 0 ) {
		SP_Render( fbuf, n );
		SP_Convert( fbuf, n, pbuf, Snd_AtomicGet( &sp_muteNow ) != 0 );
	}

	SNDDMA_BeginPainting();
	// zero what has already been played, so an underrun plays silence, not old audio
	if ( sp_soundtime - sp_clearedTo > 0 ) {
		int c = sp_soundtime - sp_clearedTo;
		if ( c > dma.fullsamples )
			c = dma.fullsamples;
		SP_RingWrite( sp_soundtime - c, NULL, c );
		sp_clearedTo = sp_soundtime;
	}
	if ( n > 0 ) {
		SP_RingWrite( sp_cursor, pbuf, n );
		sp_cursor += n;
	}
	SNDDMA_Submit();
	SP_LeadSample( before, sp_cursor - sp_soundtime );
	SP_PublishStats();
}


// =======================================================================
// Mixer thread (the drive)
//
// Keeps the device buffer filled on its own, so hitches on the main thread
// don't starve it. It shares no lock with the main thread: it hears from
// the game side through the link only. It is stopped while video capture
// renders on the main thread and while a test command renders its own mix.
// =======================================================================

static void SP_MixerThread( void ) {
	while ( !Snd_AtomicGet( &sp_threadQuit ) ) {
		const int start = Sys_Milliseconds();
		// capture renders on the main thread, in step with the video frames:
		// stop as soon as the recorder starts, as it can start long before
		// the next S_Update (a level loading), so capture always starts from
		// the same point
		if ( CL_VideoRecording() ) {
			Snd_SleepMs( 2 );
			continue;
		}
		if ( Snd_AtomicGet( &sp_idleNow ) )
			SP_Idle();
		else
			SP_Pump();
		sp_stats.fillMax = MAX( sp_stats.fillMax, Sys_Milliseconds() - start );
		// a mix block is about 5 ms; check twice as often
		Snd_SleepMs( 2 );
	}
}

// =======================================================================
// Music and raw samples (game side)
// =======================================================================

/*
Where streamed audio starts again after it stopped (sp_rawEnd behind the
render clock). The mixer thread may be mixing the block at now, reading the
ring from there: start after it.
*/
static int SP_RawRestart( int now ) {
	return sp_threadRunning ? now + sp_block : now;
}

static void SP_RawSamples( int samples, int rate, int width, int n_channels, const byte *data, float volume ) {
	const double step = (double)rate / dma.speed;
	const int now = SP_MixTimeNow();
	int i, end, dropped = 0;

	if ( !sp_started || sp_muted )
		return;

	end = Snd_AtomicGet( &sp_rawEnd );
	if ( end - now < 0 ) {
		end = SP_RawRestart( now );
		sp_rawFrac = 0.0;
		sp_rawPrev[0] = sp_rawPrev[1] = 0.0f;
	}

	// streaming linear interpolation between the previous and the current input frame
	for ( i = 0; i < samples; i++ ) {
		float cur[2];
		if ( width == 2 ) {
			cur[0] = ((const short *)data)[i * n_channels] * ( 1.0f / 32768.0f );
			cur[1] = ( n_channels == 2 ) ? ((const short *)data)[i * 2 + 1] * ( 1.0f / 32768.0f ) : cur[0];
		} else {
			cur[0] = ( (int)data[i * n_channels] - 128 ) * ( 1.0f / 128.0f );
			cur[1] = ( n_channels == 2 ) ? ( (int)data[i * 2 + 1] - 128 ) * ( 1.0f / 128.0f ) : cur[0];
		}
		cur[0] *= volume;
		cur[1] *= volume;

		while ( sp_rawFrac < 1.0 ) {
			const float f = (float)sp_rawFrac;
			// a full ring: the render side may still read the slot
			if ( end - now < SP_RAW_FRAMES ) {
				float *dst = sp_raw[end & ( SP_RAW_FRAMES - 1 )];
				dst[0] = sp_rawPrev[0] + f * ( cur[0] - sp_rawPrev[0] );
				dst[1] = sp_rawPrev[1] + f * ( cur[1] - sp_rawPrev[1] );
				end++;
			} else {
				dropped++;
			}
			sp_rawFrac += step;
		}
		sp_rawFrac -= 1.0;
		sp_rawPrev[0] = cur[0];
		sp_rawPrev[1] = cur[1];
	}
	Snd_AtomicSet( &sp_rawEnd, end );

	if ( dropped ) {
		Com_DPrintf( "S_RawSamples: overflowed, dropped %i frames\n", dropped );
	}
}


static void SP_StopBackgroundTrack( void ) {
	if ( !sp_music )
		return;
	S_CodecCloseStream( sp_music );
	sp_music = NULL;
	Snd_AtomicSet( &sp_rawEnd, 0 );
}


static void SP_OpenBackgroundStream( const char *filename ) {
	if ( sp_music ) {
		S_CodecCloseStream( sp_music );
		sp_music = NULL;
	}
	sp_music = S_CodecOpenStream( filename );
	if ( !sp_music ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: couldn't open music file %s\n", filename );
	}
}


static void SP_StartBackgroundTrack( const char *intro, const char *loop ) {
	if ( !intro )
		intro = "";
	if ( !loop || !loop[0] )
		loop = intro;
	Com_DPrintf( "S_StartBackgroundTrack( %s, %s )\n", intro, loop );

	if ( !*intro ) {
		SP_StopBackgroundTrack();
		return;
	}
	Q_strncpyz( sp_musicLoop, loop, sizeof( sp_musicLoop ) );
	SP_OpenBackgroundStream( intro );
}


static void SP_UpdateBackgroundTrack( void ) {
	byte raw[30000];
	const int now = SP_MixTimeNow();

	if ( !sp_music || s_musicVolume->value == 0.0f )
		return;

	if ( Snd_AtomicGet( &sp_rawEnd ) - now < 0 )
		Snd_AtomicSet( &sp_rawEnd, SP_RawRestart( now ) );

	while ( Snd_AtomicGet( &sp_rawEnd ) - now < SP_RAW_AHEAD ) {
		const int frameBytes = sp_music->info.width * sp_music->info.channels;
		int fileSamples = ( SP_RAW_AHEAD - ( Snd_AtomicGet( &sp_rawEnd ) - now ) ) * sp_music->info.rate / dma.speed;
		int fileBytes, r;

		if ( fileSamples <= 0 )
			return;
		fileBytes = fileSamples * frameBytes;
		if ( fileBytes > (int)sizeof( raw ) ) {
			fileBytes = sizeof( raw ) - sizeof( raw ) % frameBytes;
		}

		r = S_CodecReadStream( sp_music, fileBytes, raw );
		if ( r > 0 ) {
			SP_RawSamples( r / frameBytes, sp_music->info.rate, sp_music->info.width,
				sp_music->info.channels, raw, s_musicVolume->value );
		} else if ( sp_musicLoop[0] ) {
			SP_OpenBackgroundStream( sp_musicLoop );
			if ( !sp_music )
				return;
		} else {
			SP_StopBackgroundTrack();
			return;
		}
	}
}

// =======================================================================
// soundInterface_t implementation (game side)
// =======================================================================

// push mode: the render side takes what was just published, so it sees
// every call in order, as one shared lock gave
static void SP_Flush( void ) {
	if ( !sp_threadRunning )
		SP_Drain();
}


// the render side has finished the slot's last sound, or never had one
static qboolean SP_ChannelBusy( int i ) {
	const int seq = sp_gameChannels[i].seq;
	return seq && seq != Snd_AtomicGet( &sp_chanDone[i] );
}


static void SP_GameStopAll( void ) {
	int i;
	for ( i = 0; i < MAX_CHANNELS; i++ )
		sp_gameChannels[i].seq = 0;
	for ( i = 0; i < MAX_GENTITIES; i++ ) {
		sp_gameEntities[i].active = qfalse;
		sp_gameEntities[i].kill = qfalse;
	}
	Snd_AtomicSet( &sp_rawEnd, 0 );
}


static void SP_StopAll( void ) {
	spCmd_t cmd;
	SP_GameStopAll();
	cmd.type = SPC_STOP_ALL;
	SP_Push( &cmd );
	SP_Flush();
}


// the render side stopped everything itself (its clocks wrapped)
static void SP_CheckRestart( void ) {
	const int resets = Snd_AtomicGet( &sp_resets );
	if ( resets != sp_resetsSeen ) {
		sp_resetsSeen = resets;
		SP_GameStopAll();
	}
}


/*
================
SP_SyncSettings

Sends the cvars the render side uses when they changed, ahead of the
commands that follow, so each is mixed with the values of the time it was
made.
================
*/
static void SP_SyncSettings( void ) {
	spSettings_t s;
	spCmd_t cmd;

	Com_Memset( &s, 0, sizeof( s ) );
	s.volume = s_volume->value;
	s.hrtf = s_spatialHRTF->integer != 0;
	s.testsound = s_testsound->integer != 0;
	s.limiter = s_limiter->integer != 0;
	s.reflSources = s_reflectionSources->integer;
	s.reflBounces = s_reflectionBounces->integer;
	s.reflInterval = s_reflectionInterval->integer;
	s.reflGain = s_reflectionGain->value;
	s.reflMagLS = !Q_stricmp( s_reflectionDecoder->string, "magls" );
	s.enginePathing = SP_EnginePathing();
	s.slotsActive = sp_reflActive || s.enginePathing;
	s.pathing = ( s.enginePathing ? PTH_Ready() : sp_pathReady ) && s_pathing->integer;
	s.pathingGain = s_pathingGain->value;
	// "source" renders each slot's path as a point source through an HRTF
	// voice (with s_spatialHRTF), "ambisonic" at order 1 with the reflections
	s.pathSource = s_spatialHRTF->integer && !Q_stricmp( s_pathingRender->string, "source" );
	s.glide = s_spatialGlide->integer;

	if ( sp_settingsValid && !memcmp( &s, &sp_settingsSent, sizeof( s ) ) )
		return;
	cmd.type = SPC_SETTINGS;
	cmd.u.settings = s;
	if ( SP_Push( &cmd ) ) {
		sp_settingsSent = s;
		sp_settingsValid = qtrue;
	}
}


/*
================
SP_OcclUpdate

The game side's occlusion schedule: a voice is traced when it starts
(fresh), then again once 1/SP_OCCL_RATE s of the render clock has passed,
since tracing is the expensive part.
================
*/
static void SP_OcclUpdate( spOcclState_t *os, qboolean fresh, qboolean headLocked, const vec3_t listener, const vec3_t source ) {
	const int now = SP_MixTimeNow();
	if ( headLocked || !s_occlusion->integer ) {
		os->occl.amount = 0.0f;
		VectorClear( os->occl.loss );
	} else if ( fresh || now - os->time >= dma.speed / SP_OCCL_RATE || now - os->time < 0 ) {
		os->occl.amount = SP_Occlusion( listener, source, os->occl.loss );
		os->time = now;
	}
}


// the loop set as of now, and the snapshot out to the render side
static void SP_PublishSnapshot( void ) {
	spSnapshot_t *b = &sp_snapBuild;
	int i;

	b->numLoops = sp_gameLoopsHigh;
	for ( i = 0; i < sp_gameLoopsHigh; i++ ) {
		const spGameEntity_t *g = &sp_gameEntities[i];
		b->live[i].active = g->active;
		b->live[i].doppler = g->doppler;
		b->live[i].dopplerScale = g->dopplerScale;
	}
	{
		spSnapshot_t *out = SP_TripleBack( &sp_snapLink );
		// what the render side reads of it: the fixed part and the loops in use
		Com_Memcpy( out, b, (size_t)( (byte *)&b->loops[0] - (byte *)b ) );
		Com_Memcpy( out->loops, b->loops, sp_gameLoopsHigh * sizeof( b->loops[0] ) );
		Com_Memcpy( out->live, b->live, sp_gameLoopsHigh * sizeof( b->live[0] ) );
	}
	SP_TriplePublish( &sp_snapLink );
}


static void S_Spatial_ClearSoundBuffer( void ) {
	if ( !sp_started )
		return;
	SP_StopAll();
	// the device ring holds what was mixed ahead: the drive clears it
	Snd_AtomicSet( &sp_clearRingAsks, ++sp_clearRingAsked );
	if ( !sp_threadRunning )
		SP_DriveClearRing();
}


static void S_Spatial_StopAllSounds( void ) {
	if ( !sp_started )
		return;
	SP_StopBackgroundTrack();
	S_Spatial_ClearSoundBuffer();
}


static void S_Spatial_StartSound( const vec3_t origin, int entityNum, int entchannel, sfxHandle_t sfxHandle ) {
	spGameChannel_t *ch;
	spOcclState_t occl;
	spSfx_t *sfx;
	spCmd_t cmd;
	int i, oldest, chosen, startTime, inplay, allowed;

	if ( !sp_started || sp_muted )
		return;

	if ( !origin && ( entityNum < 0 || entityNum >= MAX_GENTITIES ) ) {
		Com_Error( ERR_DROP, "S_StartSound: bad entitynum %i", entityNum );
	}
	if ( sfxHandle < 0 || sfxHandle >= sp_numSfx ) {
		Com_Printf( S_COLOR_YELLOW "S_StartSound: handle %i out of range\n", sfxHandle );
		return;
	}

	sfx = &sp_sfx[sfxHandle];
	if ( !sfx->data )
		return;

	SP_CheckRestart();
	SP_SyncSettings();

	if ( s_show->integer == 1 ) {
		Com_Printf( "%i : %s\n", SP_MixTimeNow(), sfx->name );
	}

	startTime = Snd_AtomicGet( &sp_pubSoundtime );

	// the same entity starting the same sound twice in one frame only makes it louder
	if ( entityNum != ENTITYNUM_WORLD ) {
		for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
			if ( SP_ChannelBusy( i ) && ch->sfx == sfx && ch->entnum == entityNum && ch->allocTime == startTime ) {
				sfx->lastTimeUsed = startTime;
				return;
			}
		}
	}

	// limit duplication of the same sound on one entity
	allowed = ( entityNum == sp_gameListener.entnum ) ? 16 : 8;
	inplay = 0;
	for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
		if ( SP_ChannelBusy( i ) && ch->sfx == sfx && ch->entnum == entityNum ) {
			if ( startTime - ch->allocTime < 20 ) {
				return;
			}
			inplay++;
		}
	}
	if ( inplay > allowed ) {
		return;
	}

	sfx->lastTimeUsed = startTime;

	// find a free channel, otherwise steal the oldest, preferring sounds
	// from the same entity and never the listener's own or announcer sounds
	chosen = -1;
	for ( i = 0; i < MAX_CHANNELS; i++ ) {
		if ( !SP_ChannelBusy( i ) ) {
			chosen = i;
			break;
		}
	}
	if ( chosen == -1 ) {
		oldest = startTime;
		for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
			if ( ch->entnum != sp_gameListener.entnum && ch->entnum == entityNum && ch->allocTime - oldest < 0 && ch->entchannel != CHAN_ANNOUNCER ) {
				oldest = ch->allocTime;
				chosen = i;
			}
		}
		if ( chosen == -1 ) {
			for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
				if ( ch->entnum != sp_gameListener.entnum && ch->allocTime - oldest < 0 && ch->entchannel != CHAN_ANNOUNCER ) {
					oldest = ch->allocTime;
					chosen = i;
				}
			}
		}
		if ( chosen == -1 && sp_gameChannels[0].entnum == sp_gameListener.entnum ) {
			for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
				if ( ch->allocTime - oldest < 0 ) {
					oldest = ch->allocTime;
					chosen = i;
				}
			}
		}
		if ( chosen == -1 ) {
			Com_DPrintf( S_COLOR_YELLOW "S_StartSound: No more channels free for %s\n", sfx->name );
			return;
		}
	}

	Com_Memset( &cmd, 0, sizeof( cmd ) );
	cmd.type = SPC_START;
	cmd.u.start.slot = chosen;
	cmd.u.start.seq = ( sp_startSeq == 0x7fffffff ) ? 1 : sp_startSeq + 1;
	cmd.u.start.sfx = sfx;
	cmd.u.start.entnum = entityNum;
	cmd.u.start.fixedOrigin = origin != NULL;
	VectorCopy( origin ? origin : sp_gameEntities[entityNum].origin, cmd.u.start.origin );
	cmd.u.start.masterVol = SP_MASTER_VOL;
	cmd.u.start.headLocked = entityNum == sp_gameListener.entnum;

	ch = &sp_gameChannels[chosen];
	occl = ch->occl;
	SP_OcclUpdate( &occl, qtrue, cmd.u.start.headLocked, sp_gameListener.origin, cmd.u.start.origin );
	cmd.u.start.occl = occl.occl;
	if ( !SP_Push( &cmd ) )
		return;

	sp_startSeq = cmd.u.start.seq;
	ch->occl = occl;
	ch->sfx = sfx;
	ch->seq = cmd.u.start.seq;
	ch->allocTime = startTime;
	ch->entnum = entityNum;
	ch->entchannel = entchannel;
	ch->fixedOrigin = origin != NULL;
	if ( origin )
		VectorCopy( origin, ch->origin );
	SP_Flush();
}


static void S_Spatial_StartLocalSound( sfxHandle_t sfxHandle, int channelNum ) {
	if ( !sp_started || sp_muted )
		return;
	if ( sfxHandle < 0 || sfxHandle >= sp_numSfx ) {
		Com_Printf( S_COLOR_YELLOW "S_StartLocalSound: handle %i out of range\n", sfxHandle );
		return;
	}
	S_Spatial_StartSound( NULL, sp_gameListener.entnum, channelNum, sfxHandle );
}


static void S_Spatial_StopLoopingSound( int entityNum ) {
	if ( entityNum < 0 || entityNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "S_StopLoopingSound: bad entitynum %i", entityNum );
	}
	sp_gameEntities[entityNum].active = qfalse;
	sp_gameEntities[entityNum].kill = qfalse;
}


static void S_Spatial_ClearLoopingSounds( qboolean killall ) {
	int i;
	for ( i = 0; i < MAX_GENTITIES; i++ ) {
		if ( killall || sp_gameEntities[i].kill ) {
			S_Spatial_StopLoopingSound( i );
		}
	}
}


static void SP_AddLoop( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfxHandle, qboolean kill, const char *caller ) {
	spGameEntity_t *ent;
	spSfx_t *sfx;

	if ( !sp_started || sp_muted )
		return;
	if ( entityNum < 0 || entityNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "%s: bad entitynum %i", caller, entityNum );
	}
	if ( sfxHandle < 0 || sfxHandle >= sp_numSfx ) {
		Com_Printf( S_COLOR_YELLOW "%s: handle %i out of range\n", caller, sfxHandle );
		return;
	}
	sfx = &sp_sfx[sfxHandle];
	if ( !sfx->data || sfx->frames <= 0 ) {
		Com_Error( ERR_DROP, "%s has length 0", sfx->name );
	}

	ent = &sp_gameEntities[entityNum];
	VectorCopy( origin, ent->origin );
	VectorCopy( velocity, ent->velocity );
	ent->sfx = sfx;
	ent->active = qtrue;
	ent->kill = kill;
	ent->doppler = qfalse;
	ent->dopplerScale = 1.0f;
	if ( entityNum >= sp_gameLoopsHigh )
		sp_gameLoopsHigh = entityNum + 1;
	// its renderer voice, made here so the render side never allocates
	if ( !ent->voice )
		ent->voice = SP_NewVoice( sp_bus );

	// classic doppler model for fast-moving loops (projectiles)
	if ( kill && s_doppler->integer && VectorLengthSquared( velocity ) > 0.0f ) {
		vec3_t out;
		float lena, lenb;
		lena = DistanceSquared( sp_gameEntities[sp_gameListener.entnum].origin, ent->origin );
		VectorAdd( ent->origin, ent->velocity, out );
		lenb = DistanceSquared( sp_gameEntities[sp_gameListener.entnum].origin, out );
		if ( lena > 0.0f ) {
			ent->dopplerScale = lenb / ( lena * 100.0f );
			if ( ent->dopplerScale > 1.0f ) {
				ent->doppler = qtrue;
				if ( ent->dopplerScale > MAX_DOPPLER_SCALE )
					ent->dopplerScale = MAX_DOPPLER_SCALE;
			}
		}
	}
}


static void S_Spatial_AddLoopingSound( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfxHandle ) {
	SP_AddLoop( entityNum, origin, velocity, sfxHandle, qtrue, "S_AddLoopingSound" );
}


static void S_Spatial_AddRealLoopingSound( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfxHandle ) {
	SP_AddLoop( entityNum, origin, velocity, sfxHandle, qfalse, "S_AddRealLoopingSound" );
}


static void S_Spatial_UpdateEntityPosition( int entityNum, const vec3_t origin ) {
	if ( entityNum < 0 || entityNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "S_UpdateEntityPosition: bad entitynum %i", entityNum );
	}
	VectorCopy( origin, sp_gameEntities[entityNum].origin );
}


/*
================
S_Spatial_Respatialize

The listener's pose, where every playing sound is and what occludes it, as
one snapshot for the render side, which places the voices from it.
================
*/
static void S_Spatial_Respatialize( int entityNum, const vec3_t head, vec3_t axis[3], int inwater ) {
	spSnapshot_t *b = &sp_snapBuild;
	spCmd_t cmd;
	int i;

	if ( !sp_started || sp_muted )
		return;
	if ( entityNum < 0 || entityNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "S_Respatialize: bad entitynum %i", entityNum );
	}

	SP_CheckRestart();
	SP_SyncSettings();
	SP_UpdateMovers();

	// each update's targets are reached over the time since the previous
	// update (cls.realtime steps by the fixed frame time during capture, so
	// demo renders stay repeatable); after a longer gap, over one block
	{
		const int ms = cls.realtime - sp_respatializeTime;
		sp_respatializeTime = cls.realtime;
		sp_glideSpanNext = ( s_spatialGlide->integer && ms > 0 && ms <= SP_GLIDE_SNAP_MS ) ? ms * dma.speed / 1000 : 0;
	}

	sp_gameListener.entnum = entityNum;
	VectorCopy( head, sp_gameListener.origin );
	VectorCopy( axis[0], sp_gameListener.axis[0] );
	VectorCopy( axis[1], sp_gameListener.axis[1] );
	VectorCopy( axis[2], sp_gameListener.axis[2] );

	b->respatSeq = ++sp_respatSeq;
	b->listener = sp_gameListener;
	b->glideSpan = sp_glideSpanNext;

	for ( i = 0; i < MAX_CHANNELS; i++ ) {
		spGameChannel_t *ch = &sp_gameChannels[i];
		spChanInput_t *in = &b->chans[i];
		if ( !SP_ChannelBusy( i ) ) {
			in->seq = 0;
			continue;
		}
		in->seq = ch->seq;
		VectorCopy( ch->fixedOrigin ? ch->origin : sp_gameEntities[ch->entnum].origin, in->origin );
		in->headLocked = ch->entnum == entityNum;
		SP_OcclUpdate( &ch->occl, qfalse, in->headLocked, sp_gameListener.origin, in->origin );
		in->occl = ch->occl.occl;
	}

	for ( i = 0; i < sp_gameLoopsHigh; i++ ) {
		spGameEntity_t *ent = &sp_gameEntities[i];
		spLoopInput_t *in = &b->loops[i];
		if ( !ent->active ) {
			in->sfx = NULL;
			continue;
		}
		in->sfx = ent->sfx;
		in->kill = ent->kill;
		in->voice = ent->voice;
		VectorCopy( ent->origin, in->origin );
		// the render side starts a loop afresh unless it plays this sound already
		SP_OcclUpdate( &ent->occl, Snd_AtomicGet( &sp_loopPlaying[i] ) != 1 + (int)( ent->sfx - sp_sfx ),
			qfalse, sp_gameListener.origin, ent->origin );
		in->occl = ent->occl.occl;
	}

	SP_PublishSnapshot();
	cmd.type = SPC_RESPATIALIZE;
	cmd.u.seq = sp_respatSeq;
	SP_Push( &cmd );
	SP_Flush();

	// the engine's paths from the listener's new place
	SP_PathSearch();
	SP_Flush();
}


/*
================
SP_MixAhead

Frames mixed ahead of the playback position: s_spatialMixAhead, or with 0
the measured value for the mixer in use.
================
*/
static int SP_MixAhead( void ) {
	// the thread's value while capture or a test command has it stopped
	const float seconds = s_spatialMixAhead->value > 0.0f ? s_spatialMixAhead->value
		: ( sp_threadWanted ? SP_MIX_AHEAD_THREAD : SP_MIX_AHEAD_MAIN );
	return (int)( seconds * dma.speed );
}


static void SP_StartThread( void ) {
	if ( sp_threadRunning || !sp_threadWanted )
		return;
	Snd_AtomicSet( &sp_threadQuit, 0 );
	sp_threadRunning = Snd_ThreadStart( &sp_thread, SP_MixerThread );
	if ( !sp_threadRunning ) {
		Com_Printf( S_COLOR_YELLOW "spatial: couldn't start the mixer thread, mixing on the main thread\n" );
		sp_threadWanted = qfalse;
		Snd_AtomicSet( &sp_mixAheadFrames, SP_MixAhead() );
	}
}


static void SP_StopThread( void ) {
	if ( !sp_threadRunning )
		return;
	Snd_AtomicSet( &sp_threadQuit, 1 );
	Snd_ThreadJoin( &sp_thread );
	sp_threadRunning = qfalse;
}


/*
================
SP_ApplyHRTFInterpolation

Hands s_hrtfInterpolation to the HRTF provider. Game side.
================
*/
static void SP_ApplyHRTFInterpolation( void ) {
	const char *v = s_hrtfInterpolation->string;
	if ( Q_stricmp( v, "nearest" ) && Q_stricmp( v, "bilinear" ) )
		Com_Printf( S_COLOR_YELLOW "s_hrtfInterpolation: \"%s\" is neither nearest nor bilinear, using bilinear\n", v );
	SPH_SetInterpolation( !Q_stricmp( v, "nearest" ) );
	s_hrtfInterpolation->modified = qfalse;
}


// the render side's statistics as last published
static const spStats_t *SP_Stats( void ) {
	static spStats_t latest;
	const spStats_t *s = SP_TripleTake( &sp_statsLink );
	if ( s )
		latest = *s;
	return &latest;
}


static void S_Spatial_Update( int msec ) {
	const spStats_t *stats;
	int i;

	if ( !sp_started || sp_muted )
		return;

	SP_CheckRestart();
	if ( s_hrtfInterpolation->modified )
		SP_ApplyHRTFInterpolation();

	if ( s_show->integer == 2 ) {
		int total = 0;
		for ( i = 0; i < MAX_CHANNELS; i++ ) {
			if ( SP_ChannelBusy( i ) ) {
				const spOccl_t *o = &sp_gameChannels[i].occl.occl;
				Com_Printf( "%.1f/%.1f/%.1f dB %s\n", o->loss[0], o->loss[1], o->loss[2], sp_gameChannels[i].sfx->name );
				total++;
			}
		}
		Com_Printf( "----(%i)---- mixed: %i\n", total, SP_MixTimeNow() );
	}

	// loading a level's geometry and placing its probes, and baking the
	// engine's pathing graph, take a while; the mixer thread keeps playing
	// meanwhile
	SP_ReflUpdateLevel( NULL );
	SP_PathingSaveBakes();
	SP_PathUpdateLevel();
	SPH_PathingSetEnabled( s_pathing->integer != 0 );

	// the loop set and the settings as of now, for the next blocks
	SP_SyncSettings();
	SP_PublishSnapshot();
	SP_Flush();

	if ( CL_VideoRecording() ) {
		// render on this thread, in step with the capture, so it is repeatable
		if ( !sp_capturing ) {
			spCmd_t cmd;
			SP_StopThread();
			SP_Drain();			// what the thread left in the queue, before the boundary
			cmd.type = SPC_CAPTURE_START;
			SP_Push( &cmd );
			SP_Flush();
			sp_capturing = qtrue;
		}
		SPH_ReflectionsSetSync( qtrue );
		SP_UpdateBackgroundTrack();
		SP_WriteVideoFrame();
		return;
	}
	sp_capturing = qfalse;
	SPH_ReflectionsSetSync( qfalse );
	// after a capture, or a test command that stopped it
	SP_StartThread();
	Snd_AtomicSet( &sp_mixAheadFrames, SP_MixAhead() );

	SP_UpdateBackgroundTrack();

	Snd_AtomicSet( &sp_muteNow, ( !gw_active && !gw_minimized && s_muteWhenUnfocused->integer ) || ( gw_minimized && s_muteWhenMinimized->integer ) );

	if ( !sp_threadRunning )
		SP_Pump();

	stats = SP_Stats();
	if ( stats->underruns != sp_underrunsShown ) {
		if ( s_spatialShow->integer )
			Com_Printf( "spatial: underrun %i (%i frames late)\n", stats->underruns, stats->underrunLate );
		sp_underrunsShown = stats->underruns;
	}
}


static void S_Spatial_DisableSounds( void ) {
	S_Spatial_StopAllSounds();
	sp_muted = qtrue;
	Snd_AtomicSet( &sp_idleNow, 1 );
}


static sfxHandle_t S_Spatial_RegisterSound( const char *name, qboolean compressed ) {
	spSfx_t *sfx;

	if ( !sp_started )
		return 0;
	if ( strlen( name ) >= MAX_QPATH ) {
		Com_Printf( "Sound name exceeds MAX_QPATH\n" );
		return 0;
	}

	sfx = SP_FindSfx( name );
	if ( !sfx )
		return 0;
	if ( sfx->defaultSound ) {
		Com_DPrintf( S_COLOR_YELLOW "WARNING: could not find %s - using default\n", sfx->name );
		return 0;
	}
	return sfx - sp_sfx;
}


static void S_Spatial_BeginRegistration( void ) {
	sp_muted = qfalse;
	Snd_AtomicSet( &sp_idleNow, 0 );
	if ( sp_numSfx )
		return;
	// handle 0 is the fallback sound
	S_Spatial_RegisterSound( "sound/feedback/hit.wav", qfalse );
}


static void S_Spatial_SoundInfo( void ) {
	Com_Printf( "----- Sound Info -----\n" );
	if ( !sp_started ) {
		Com_Printf( "sound system not started\n" );
	} else {
		const spStats_t *st;
		if ( !sp_threadRunning )
			SP_PublishStats();		// push mode: this thread mixes, and test commands count too
		st = SP_Stats();
		Com_Printf( "backend: spatial\n" );
		Com_Printf( "HRTF: %s%s%s\n", sp_renderer ? sp_renderer->Describe() : "off",
			( sp_renderer == &sr_steamAudio ) ? va( ", %s interpolation", s_hrtfInterpolation->string ) : "",
			( sp_renderer && !s_spatialHRTF->integer ) ? " (disabled by s_spatialHRTF 0)" : "" );
		if ( SPH_Active() && sp_renderer != &sr_steamAudio )
			Com_Printf( "Steam Audio (reflections): %s\n", SPH_Describe() );
		if ( st->hrtfBlocks )
			Com_Printf( "HRTF cost: %.2f us per voice per block, %.4f%% of a core per voice (%i blocks)\n",
				(double)st->hrtfUs / st->hrtfBlocks, (double)st->hrtfUs / st->hrtfBlocks * dma.speed / sp_block * 1e-4, st->hrtfBlocks );
		if ( st->busBlocks )
			Com_Printf( "HRTF bus cost: %.2f us per block, %.4f%% of a core (%i blocks)\n",
				(double)st->busUs / st->busBlocks, (double)st->busUs / st->busBlocks * dma.speed / sp_block * 1e-4, st->busBlocks );
		Com_Printf( "reflections: %s\n", SPH_ReflectionsDescribe() );
		if ( SP_EnginePathing() ) {
			int i, playing = 0;
			for ( i = 0; i < SP_REFL_SLOTS; i++ )
				playing += SP_SlotView()->slots[i].playing;
			Com_Printf( "pathing: the engine's, %s: %s, %i positions with paths; %i searches (%.0f us each on the main thread), %i paths found\n",
				sp_pathMap[0] ? sp_pathMap : "no level", PTH_Describe(), playing, sp_pathSearches,
				sp_pathSearches ? (double)sp_pathSearchUs / sp_pathSearches : 0.0, sp_pathsFound );
		}
		if ( sp_reflActive )
			Com_Printf( "reflections decoded by: %s\n", ( sp_reflDecode.bus && s_spatialHRTF->integer && !Q_stricmp( s_reflectionDecoder->string, "magls" ) )
				? va( "MagLS, order %i, %i taps", sp_reflDecoder.order, sp_reflDecoder.taps ) : "Steam Audio" );
		Com_Printf( "%5d channels\n", dma.channels );
		Com_Printf( "%5d samples\n", dma.samples );
		Com_Printf( "%5d samplebits (%s)\n", dma.samplebits, dma.isfloat ? "float" : "int" );
		Com_Printf( "%5d speed\n", dma.speed );
		Com_Printf( "%5d mix block (frames)\n", sp_block );
		Com_Printf( "%5d mix ahead (frames)%s\n", SP_MixAhead(), s_spatialMixAhead->value > 0.0f ? "" : ", chosen for the mixer in use" );
		Com_Printf( "%5d underruns\n", st->underruns );
		if ( st->leadLast.fills ) {
			const spLeadStats_t *s = &st->leadLast;
			const float ms = 1000.0f / dma.speed;
			Com_Printf( "mix lead, last second: lowest before a fill %i frames (%.1f ms), mean before %.0f, mean after %.0f, "
				"highest after a fill %i frames (%.1f ms); %i fills\n",
				s->minBefore, s->minBefore * ms, s->sumBefore / s->fills, s->sumAfter / s->fills, s->maxAfter, s->maxAfter * ms, s->fills );
			if ( s->stepMax > 0 )
				Com_Printf( "device position: steps of %i-%i frames\n", s->stepMin, s->stepMax );
		}
		if ( s_limiter->integer ) {
			Com_Printf( "limiter: since the last s_info, most gain reduction %.1f dB\n", -20.0f * log10f( st->limMin ) );
		} else {
			Com_Printf( "limiter: off\n" );
		}
		if ( sp_threadRunning ) {
			Com_Printf( "mixer: own thread; since the last s_info, longest fill %i ms\n", st->fillMax );
		} else {
			Com_Printf( "mixer: main thread\n" );
		}
		// the render side restarts these with its next publish
		Snd_AtomicSet( &sp_statsResets, ++sp_statsResetsSent );
		if ( dma.driver )
			Com_Printf( "Using %s subsystem\n", dma.driver );
		Com_Printf( sp_music ? "Background file: %s\n" : "No background file.\n", sp_musicLoop );
	}
	Com_Printf( "----------------------\n" );
}


static void S_Spatial_SoundList( void ) {
	int i, total = 0;
	for ( i = 0; i < sp_numSfx; i++ ) {
		const int size = sp_sfx[i].frames * sp_sfx[i].channels * (int)sizeof( short );
		total += size;
		Com_Printf( "%8i %s%s\n", size, sp_sfx[i].name, sp_sfx[i].defaultSound ? " [missing]" : "" );
	}
	Com_Printf( "Total resident: %i\n", total );
}


static void S_Spatial_Shutdown( void ) {
	if ( !sp_started )
		return;

	SP_StopThread();

	SNDDMA_Shutdown();
	{
		int i;
		for ( i = 0; i < MAX_CHANNELS; i++ ) {
			SP_FreeVoice( &sp_chanHRTF[i] );
			sp_chanTail[i].hrtf = NULL;
			sp_chanTail[i].tail = qfalse;
		}
		for ( i = 0; i < MAX_GENTITIES; i++ ) {
			// the loop voices are the game side's; the render side holds copies
			SP_FreeVoice( &sp_gameEntities[i].voice );
			sp_entities[i].spatial.hrtf = NULL;
		}
		SP_PathVoicesFree();
		SP_FreeBus( &sp_bus );
	}
	if ( sp_renderer )
		sp_renderer->Shutdown();
	sp_renderer = NULL;
	SP_ReflDecodeShutdown();
	PTH_Clear();
	sp_pathMap[0] = '\0';
	SPH_Shutdown();
	sp_reflActive = qfalse;
	SP_FreeAllSfx();
	free( sp_rsPoly );
	sp_rsPoly = NULL;
	sp_rsIn = sp_rsOut = -1;
	sp_started = qfalse;

	Cmd_RemoveCommand( "s_spatialTest" );
	Cmd_RemoveCommand( "s_pathingCompare" );
	Cmd_RemoveCommand( "s_spatialCostTest" );
	Cmd_RemoveCommand( "s_spatialSweepTest" );
	Cmd_RemoveCommand( "s_occlusionTest" );
	Cmd_RemoveCommand( "s_reflectionTest" );
	Cmd_RemoveCommand( "s_pathingTest" );

	cls.soundRegistered = qfalse;
}

// =======================================================================
// Offline test render
//
// The test commands render voices of their own on the main thread, through
// the render side's code, with the mixer thread stopped meanwhile (it has no
// lock to share); S_Spatial_Update starts it again.
// =======================================================================

// returns the mix-ahead in use before the thread stopped
static int SP_TestBegin( void ) {
	const int lead = SP_MixAhead();
	SP_StopThread();
	SP_SyncSettings();
	SP_Drain();
	return lead;
}


// SP_Spatialize, with occlusion traced on the game side's schedule as for a live voice
static void SP_TestSpatialize( spSpatial_t *sp, spOcclState_t *os, const spListener_t *listener, const vec3_t origin, float masterVol ) {
	SP_OcclUpdate( os, !sp->primed, qfalse, listener->origin, origin );
	SP_Spatialize( sp, listener, origin, masterVol, qfalse, &os->occl );
}

typedef struct {
	const char	*name;
	vec3_t		dir;		// listener frame: forward, left, up
} spPlacement_t;

static void SP_PutLE( byte *p, unsigned int v, int bytes ) {
	int i;
	for ( i = 0; i < bytes; i++ )
		p[i] = ( v >> ( 8 * i ) ) & 0xff;
}

static void SP_WriteWavHeader( fileHandle_t f, int frames, int rate ) {
	byte h[44];
	const int dataBytes = frames * 2 * 2;
	Com_Memcpy( h, "RIFF", 4 );
	SP_PutLE( h + 4, 36 + dataBytes, 4 );
	Com_Memcpy( h + 8, "WAVEfmt ", 8 );
	SP_PutLE( h + 16, 16, 4 );		// fmt chunk size
	SP_PutLE( h + 20, 1, 2 );		// PCM
	SP_PutLE( h + 22, 2, 2 );		// stereo
	SP_PutLE( h + 24, rate, 4 );
	SP_PutLE( h + 28, rate * 4, 4 );
	SP_PutLE( h + 32, 4, 2 );
	SP_PutLE( h + 34, 16, 2 );
	Com_Memcpy( h + 36, "data", 4 );
	SP_PutLE( h + 40, dataBytes, 4 );
	FS_Write( h, sizeof( h ), f );
}


/*
================
S_Spatial_Test_f

s_spatialTest <sound> <output.wav> [distance]

Renders <sound> at fixed positions around a listener at the origin facing
+X, through the same spatialization and voice code as the live mixer, and
writes the result as a 16-bit stereo WAV under the home path. Prints one
line per placement for automated checks. Independent of live sound state,
s_volume and the device clock, so the output is deterministic.
================
*/
static void S_Spatial_Test_f( void ) {
	static const spPlacement_t placements[] = {
		{ "front",		{  1,  0,  0 } },
		{ "right",		{  0, -1,  0 } },
		{ "back",		{ -1,  0,  0 } },
		{ "left",		{  0,  1,  0 } },
		{ "above",		{  0,  0,  1 } },
		{ "below",		{  0,  0, -1 } },
		{ "front_up",	{  0.7071f, 0,  0.7071f } },
		{ "front_down",	{  0.7071f, 0, -0.7071f } },
	};
	const int numPlacements = ARRAY_LEN( placements );
	spListener_t listener;
	spSfx_t *sfx;
	fileHandle_t f;
	void *hrtf, *bus;
	float distance, *buf;
	short *pcm;
	int gap, segment, total, p, i;

	if ( Cmd_Argc() < 3 ) {
		Com_Printf( "usage: s_spatialTest <sound> <output.wav> [distance]\n" );
		return;
	}
	if ( !sp_started ) {
		Com_Printf( "s_spatialTest: sound system not started\n" );
		return;
	}

	sfx = SP_FindSfx( Cmd_Argv( 1 ) );
	if ( !sfx || sfx->defaultSound || !sfx->data ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialTest: couldn't load %s\n", Cmd_Argv( 1 ) );
		return;
	}
	distance = ( Cmd_Argc() > 3 ) ? atof( Cmd_Argv( 3 ) ) : 200.0f;

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	listener.axis[0][0] = listener.axis[1][1] = listener.axis[2][2] = 1.0f;

	gap = dma.speed / 4;
	segment = ( ( sfx->frames + gap + sp_block - 1 ) / sp_block ) * sp_block;
	total = segment * numPlacements;

	SP_TestBegin();
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );

	bus = SP_NewBus();
	hrtf = SP_NewVoice( bus );

	for ( p = 0; p < numPlacements; p++ ) {
		spSpatial_t sp;
		spOcclState_t os;
		vec3_t origin;
		double phase = 0.0;
		double sum[2] = { 0.0, 0.0 };
		float *seg = buf + p * segment * 2;
		int b;

		VectorScale( placements[p].dir, distance, origin );
		Com_Memset( &sp, 0, sizeof( sp ) );
		Com_Memset( &os, 0, sizeof( os ) );
		sp.hrtf = hrtf;
		SP_ClearVoice( hrtf );
		SP_TestSpatialize( &sp, &os, &listener, origin, SP_MASTER_VOL );

		// keep processing after the sound ends so the filter tail is included
		for ( b = 0; b < segment; b += sp_block ) {
			SP_MixVoice( sfx, &phase, 1.0, qfalse, &sp, seg + b * 2 );
			SP_MixBus( bus, seg + b * 2 );
		}
		for ( i = 0; i < segment; i++ ) {
			sum[0] += seg[i * 2] * seg[i * 2];
			sum[1] += seg[i * 2 + 1] * seg[i * 2 + 1];
		}
		Com_Printf( "spatialtest: %s rmsL=%.6f rmsR=%.6f\n", placements[p].name,
			sqrt( sum[0] / sfx->frames ), sqrt( sum[1] / sfx->frames ) );
	}

	SP_FreeVoice( &hrtf );
	SP_FreeBus( &bus );

	for ( i = 0; i < total * 2; i++ ) {
		float s = buf[i];
		if ( s > 1.0f ) s = 1.0f;
		else if ( s < -1.0f ) s = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( s * 32767.0f ) );
	}

	f = FS_FOpenFileWrite( Cmd_Argv( 2 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialTest: couldn't open %s for writing\n", Cmd_Argv( 2 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
		Com_Printf( "spatialtest: wrote %s (%i placements, %i Hz, distance %.0f, %s)\n", Cmd_Argv( 2 ), numPlacements, dma.speed, distance,
			( sp_renderer && s_spatialHRTF->integer ) ? "HRTF" : "stereo pan" );
	}

	free( pcm );
	free( buf );
}


// the pose of s_spatialSweepTest at a time in seconds
static void SP_SweepPose( qboolean yaw, float rate, double seconds, spListener_t *listener, vec3_t origin ) {
	VectorClear( listener->origin );
	if ( yaw ) {
		const float a = (float)DEG2RAD( rate * seconds );
		VectorSet( listener->axis[0], cosf( a ), sinf( a ), 0.0f );
		VectorSet( listener->axis[1], -sinf( a ), cosf( a ), 0.0f );
		VectorSet( listener->axis[2], 0.0f, 0.0f, 1.0f );
		VectorSet( origin, 200.0f, 0.0f, 0.0f );
	} else {
		VectorSet( listener->axis[0], 1.0f, 0.0f, 0.0f );
		VectorSet( listener->axis[1], 0.0f, 1.0f, 0.0f );
		VectorSet( listener->axis[2], 0.0f, 0.0f, 1.0f );
		VectorSet( origin, (float)( -640.0 + rate * seconds ), 32.0f, 0.0f );
	}
}


/*
================
S_Spatial_SweepTest_f

s_spatialSweepTest <output.wav> <yaw|pass> <rate> <updateHz> [chunk] [frame|device]

Renders pink noise through SP_Spatialize and SP_MixVoice with the timing of
live play, so the harness can measure how the interaural cues follow
movement:
  yaw   the listener at the origin turns left at <rate> degrees per second,
        the source 200 units ahead at the start; two turns, at least 2 s
  pass  the listener faces +X; the source passes 32 units (1 m) to its left
        at <rate> units per second, from x = -640 to x = +640
The voice's parameters are set <updateHz> times per second from the pose at
that time. The device position advances <chunk> frames at a time (default
SP_DEVICE_FRAMES), and blocks are mixed up to SP_MixAhead() past it:
after each update with "frame" (mixing on the game thread, the default), or
at each device step with "device" (the mixer thread). The WAV starts at mix
position 0. Independent of live sound state: the same arguments write the
same file.
================
*/
static void S_Spatial_SweepTest_f( void ) {
	spListener_t listener;
	spSpatial_t sp;
	spOcclState_t os;
	spSfx_t noise;
	void *bus;
	sndPinkNoise_t pink;
	fileHandle_t f;
	vec3_t origin;
	qboolean yaw, deviceMix;
	float rate, updateHz, seconds, tmp[SP_MAX_BLOCK], *buf;
	double updateStep, phase = 0.0;
	int chunk, lead, total, cursor, soundtime, update, savedGlideSpan, i, j;
	short *pcm;

	if ( Cmd_Argc() < 5 ) {
		Com_Printf( "usage: s_spatialSweepTest <output.wav> <yaw|pass> <rate> <updateHz> [chunk] [frame|device]\n" );
		return;
	}
	if ( !sp_started ) {
		Com_Printf( "s_spatialSweepTest: sound system not started\n" );
		return;
	}
	yaw = !Q_stricmp( Cmd_Argv( 2 ), "yaw" );
	if ( !yaw && Q_stricmp( Cmd_Argv( 2 ), "pass" ) ) {
		Com_Printf( "s_spatialSweepTest: mode must be yaw or pass\n" );
		return;
	}
	rate = atof( Cmd_Argv( 3 ) );
	updateHz = atof( Cmd_Argv( 4 ) );
	chunk = ( Cmd_Argc() > 5 ) ? atoi( Cmd_Argv( 5 ) ) : SP_DEVICE_FRAMES;
	deviceMix = ( Cmd_Argc() > 6 && !Q_stricmp( Cmd_Argv( 6 ), "device" ) );
	// a "set s_hrtfInterpolation" in the same frame has not reached S_Spatial_Update yet
	if ( s_hrtfInterpolation->modified )
		SP_ApplyHRTFInterpolation();
	if ( rate <= 0.0f || updateHz <= 0.0f || chunk <= 0 ) {
		Com_Printf( "s_spatialSweepTest: rate, updateHz and chunk must be positive\n" );
		return;
	}

	seconds = yaw ? MAX( 2.0f, 720.0f / rate ) : 1280.0f / rate;
	total = ( (int)( seconds * dma.speed ) + sp_block - 1 ) / sp_block * sp_block;
	lead = SP_TestBegin();
	updateStep = dma.speed / (double)updateHz;

	// mono pink noise as a sound, one block longer than the render
	Com_Memset( &noise, 0, sizeof( noise ) );
	Q_strncpyz( noise.name, "*pinknoise", sizeof( noise.name ) );
	noise.channels = 1;
	noise.frames = total + sp_block;
	noise.data = malloc( noise.frames * sizeof( short ) );
	SND_PinkNoiseInit( &pink, 1 );
	for ( i = 0; i < noise.frames; i += sp_block ) {
		const int n = MIN( sp_block, noise.frames - i );
		SND_PinkNoiseFill( &pink, tmp, n );
		for ( j = 0; j < n; j++ )
			noise.data[i + j] = (short)lrintf( Com_Clamp( -1.0f, 1.0f, tmp[j] ) * 32767.0f );
	}

	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	Com_Memset( &sp, 0, sizeof( sp ) );
	Com_Memset( &os, 0, sizeof( os ) );
	bus = SP_NewBus();
	sp.hrtf = SP_NewVoice( bus );

	cursor = 0;
	soundtime = 0;
	update = 0;
	// the updates are updateStep frames apart, as S_Spatial_Respatialize would measure
	savedGlideSpan = sp_glideSpan;
	sp_glideSpan = ( sp_rs.glide && updateStep <= SP_GLIDE_SNAP_MS * dma.speed / 1000 ) ? (int)updateStep : 0;
	while ( cursor < total ) {
		if ( deviceMix ) {
			// the mixer thread mixes when the device position moves; every
			// update made before then has set the voice's targets
			while ( update * updateStep <= soundtime ) {
				SP_SweepPose( yaw, rate, update * updateStep / dma.speed, &listener, origin );
				SP_TestSpatialize( &sp, &os, &listener, origin, SP_MASTER_VOL );
				update++;
			}
		} else {
			// the game thread mixes right after each update, up to the lead
			// past the last device position
			const double t = update * updateStep;
			SP_SweepPose( yaw, rate, t / dma.speed, &listener, origin );
			SP_TestSpatialize( &sp, &os, &listener, origin, SP_MASTER_VOL );
			soundtime = (int)( t / chunk ) * chunk;
			update++;
		}
		while ( cursor < total && cursor < soundtime + lead ) {
			SP_MixVoice( &noise, &phase, 1.0, qfalse, &sp, buf + cursor * 2 );
			SP_MixBus( bus, buf + cursor * 2 );
			cursor += sp_block;
		}
		if ( deviceMix )
			soundtime += chunk;
	}

	sp_glideSpan = savedGlideSpan;
	SP_FreeVoice( &sp.hrtf );
	SP_FreeBus( &bus );

	for ( i = 0; i < total * 2; i++ ) {
		float s = buf[i];
		if ( s > 1.0f ) s = 1.0f;
		else if ( s < -1.0f ) s = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( s * 32767.0f ) );
	}

	f = FS_FOpenFileWrite( Cmd_Argv( 1 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialSweepTest: couldn't open %s for writing\n", Cmd_Argv( 1 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
		Com_Printf( "sweeptest: wrote %s (%s, rate %g, %g updates/s, chunk %i, %s, lead %i, glide %i, %i frames at %i Hz, %s)\n",
			Cmd_Argv( 1 ), yaw ? "yaw" : "pass", rate, updateHz, chunk, deviceMix ? "device" : "frame", lead, s_spatialGlide->integer, total, dma.speed,
			SP_HRTFMode() );
	}

	free( pcm );
	free( buf );
	free( noise.data );
}

/*
================
S_Spatial_OcclusionTest_f

s_occlusionTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz>

Needs a loaded map. Renders <sound> at source position s heard from l
twice: first with occlusion off, then with it on. Prints the occlusion
amount. Uses the current HRTF/pan mode and occlusion cvars.
================
*/
static void S_Spatial_OcclusionTest_f( void ) {
	spListener_t listener;
	vec3_t source;
	spSfx_t *sfx;
	fileHandle_t f;
	float *buf, occl = 0.0f, loss[SP_OCCL_BANDS] = { 0.0f, 0.0f, 0.0f }, usec, worldLoss[SP_OCCL_BANDS];
	short *pcm;
	void *hrtf, *bus;
	int segment, total, p, i;
	const int saved = s_occlusion->integer;

	if ( Cmd_Argc() < 9 ) {
		Com_Printf( "usage: s_occlusionTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz>\n" );
		return;
	}
	if ( !sp_started ) {
		Com_Printf( "s_occlusionTest: sound system not started\n" );
		return;
	}
	if ( CM_NumInlineModels() <= 0 ) {
		Com_Printf( "s_occlusionTest: no map loaded\n" );
		return;
	}
	sfx = SP_FindSfx( Cmd_Argv( 1 ) );
	if ( !sfx || sfx->defaultSound || !sfx->data ) {
		Com_Printf( S_COLOR_YELLOW "s_occlusionTest: couldn't load %s\n", Cmd_Argv( 1 ) );
		return;
	}

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	listener.axis[0][0] = listener.axis[1][1] = listener.axis[2][2] = 1.0f;
	for ( i = 0; i < 3; i++ ) {
		listener.origin[i] = atof( Cmd_Argv( 3 + i ) );
		source[i] = atof( Cmd_Argv( 6 + i ) );
	}

	SP_TestBegin();
	// movers as of now, and what the world alone does
	SP_UpdateMovers();
	for ( i = 0; i < sp_numMovers; i++ ) {
		Com_DPrintf( "occlusiontest: mover %i at %.0f %.0f %.0f, bounds %.0f %.0f %.0f to %.0f %.0f %.0f\n", i,
			sp_movers[i].origin[0], sp_movers[i].origin[1], sp_movers[i].origin[2],
			sp_movers[i].absmin[0], sp_movers[i].absmin[1], sp_movers[i].absmin[2],
			sp_movers[i].absmax[0], sp_movers[i].absmax[1], sp_movers[i].absmax[2] );
	}
	{
		const int savedMovers = s_occlusionMovers->integer;
		Cvar_Set( "s_occlusionMovers", "0" );
		SP_Occlusion( listener.origin, source, worldLoss );
		Cvar_Set( "s_occlusionMovers", va( "%i", savedMovers ) );
	}

	segment = ( ( sfx->frames + dma.speed / 4 + sp_block - 1 ) / sp_block ) * sp_block;
	total = segment * 2;
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );
	bus = SP_NewBus();
	hrtf = SP_NewVoice( bus );

	for ( p = 0; p < 2; p++ ) {
		spSpatial_t sp;
		spOcclState_t os;
		double phase = 0.0;
		int b;

		Cvar_Set( "s_occlusion", p ? "1" : "0" );
		Com_Memset( &sp, 0, sizeof( sp ) );
		Com_Memset( &os, 0, sizeof( os ) );
		sp.hrtf = hrtf;
		SP_ClearVoice( hrtf );
		SP_TestSpatialize( &sp, &os, &listener, source, SP_MASTER_VOL );
		if ( p ) {
			occl = sp.occlAmount;
			VectorCopy( sp.occlTarget, loss );
		}
		for ( b = 0; b < segment; b += sp_block ) {
			SP_MixVoice( sfx, &phase, 1.0, qfalse, &sp, buf + ( p * segment + b ) * 2 );
			SP_MixBus( bus, buf + ( p * segment + b ) * 2 );
		}
	}
	Cvar_Set( "s_occlusion", va( "%i", saved ) );
	SP_FreeVoice( &hrtf );
	SP_FreeBus( &bus );

	{	// cost of one occlusion update for this pair
		float scratch[SP_OCCL_BANDS];
		const int start = Sys_Milliseconds();
		for ( i = 0; i < 2000; i++ )
			SP_Occlusion( listener.origin, source, scratch );
		usec = ( Sys_Milliseconds() - start ) * 1000.0f / 2000;
	}

	for ( i = 0; i < total * 2; i++ ) {
		float s = buf[i];
		if ( s > 1.0f ) s = 1.0f;
		else if ( s < -1.0f ) s = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( s * 32767.0f ) );
	}

	f = FS_FOpenFileWrite( Cmd_Argv( 2 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_occlusionTest: couldn't open %s for writing\n", Cmd_Argv( 2 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
	}
	Com_Printf( "occlusiontest: occlusion=%.3f loss=%.1f/%.1f/%.1f trace=%.1fus movers=%i worldloss=%.1f/%.1f/%.1f wrote %s (%s)\n",
		occl, loss[0], loss[1], loss[2], usec, sp_numMovers, worldLoss[0], worldLoss[1], worldLoss[2], Cmd_Argv( 2 ),
		( sp_renderer && s_spatialHRTF->integer ) ? "HRTF" : "stereo pan" );

	free( pcm );
	free( buf );
}

/*
================
S_Spatial_ReflectionTest_f

s_reflectionTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz>

Needs a loaded map and reflections. Renders <sound> at source position s
heard from l (facing +x) three times, each followed by time for the reverb
to ring out: direct only, direct plus reflections, reflections only.
Simulates synchronously, so the output is repeatable.
================
*/
static void S_Spatial_ReflectionTest_f( void ) {
	const int slot = SP_REFL_SLOTS - 1;
	spListener_t listener;
	vec3_t source, origins[SP_REFL_SLOTS];
	qboolean active[SP_REFL_SLOTS];
	spSfx_t *sfx;
	fileHandle_t f;
	float *buf;
	short *pcm;
	void *hrtf, *bus;
	spReflDecode_t refl;
	int segment, total, p, i;

	if ( Cmd_Argc() < 9 ) {
		Com_Printf( "usage: s_reflectionTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz>\n" );
		return;
	}
	if ( !sp_started || !sp_reflActive ) {
		Com_Printf( "s_reflectionTest: reflections not active (needs s_backend spatial, Steam Audio, s_reflections 1)\n" );
		return;
	}
	// the client may not have the map yet when run straight after +map
	SP_ReflUpdateLevel( cl.mapname[0] ? cl.mapname
		: Cvar_VariableString( "mapname" )[0] ? va( "maps/%s.bsp", Cvar_VariableString( "mapname" ) ) : NULL );
	if ( !sp_reflMap[0] ) {
		Com_Printf( "s_reflectionTest: no map loaded\n" );
		return;
	}
	sfx = SP_FindSfx( Cmd_Argv( 1 ) );
	if ( !sfx || sfx->defaultSound || !sfx->data ) {
		Com_Printf( S_COLOR_YELLOW "s_reflectionTest: couldn't load %s\n", Cmd_Argv( 1 ) );
		return;
	}

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	listener.axis[0][0] = listener.axis[1][1] = listener.axis[2][2] = 1.0f;
	for ( i = 0; i < 3; i++ ) {
		listener.origin[i] = atof( Cmd_Argv( 3 + i ) );
		source[i] = atof( Cmd_Argv( 6 + i ) );
	}

	SP_TestBegin();
	// simulate just this position, in step with the test
	Com_Memset( active, 0, sizeof( active ) );
	Com_Memset( origins, 0, sizeof( origins ) );
	active[slot] = qtrue;
	VectorCopy( source, origins[slot] );
	SPH_ReflectionsSetSync( qtrue );
	SPH_ReflectionsUpdate( listener.origin, listener.axis, (const vec3_t *)origins, active );

	segment = ( ( sfx->frames + (int)( 2.0f * dma.speed ) + sp_block - 1 ) / sp_block ) * sp_block;
	total = segment * 3;
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );
	bus = SP_NewBus();
	hrtf = SP_NewVoice( bus );
	SP_NewReflDecode( &refl );

	for ( p = 0; p < 3; p++ ) {
		spSpatial_t sp;
		spOcclState_t os;
		double phase = 0.0, sendPhase = 0.0;
		float *out;
		int b;

		Com_Memset( &sp, 0, sizeof( sp ) );
		Com_Memset( &os, 0, sizeof( os ) );
		sp.hrtf = hrtf;
		SP_ClearVoice( hrtf );
		SPH_ReflectionsReset( slot );
		SPH_ReflectionsSimulate();		// also picks up the level if it is new
		SP_TestSpatialize( &sp, &os, &listener, source, SP_MASTER_VOL );
		if ( p == 2 )
			sp.monoTarget = sp.monoCurrent = sp.target[0] = sp.target[1] = sp.current[0] = sp.current[1] = 0.0f;

		for ( b = 0; b < segment; b += sp_block ) {
			out = buf + ( p * segment + b ) * 2;
			SP_MixVoice( sfx, &phase, 1.0, qfalse, &sp, out );
			SP_MixBus( bus, out );
			if ( p > 0 ) {
				float mono[SP_MAX_BLOCK], l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
				const int n = SP_Read( sfx, &sendPhase, 1.0, qfalse, mono, NULL );
				for ( i = 0; i < sp_block; i++ )
					mono[i] *= sp.reflTarget;
				SPH_ReflectionsProcess( slot, n > 0 ? mono : NULL, NULL );
				SP_ReflectionsOut( &refl, listener.axis, l, r );
				for ( i = 0; i < sp_block; i++ ) {
					out[i * 2] += l[i];
					out[i * 2 + 1] += r[i];
				}
			}
		}
	}
	SP_FreeVoice( &hrtf );
	SP_FreeBus( &bus );
	SP_FreeReflDecode( &refl );
	SPH_ReflectionsReset( slot );
	sp_refl[slot].used = qfalse;

	for ( i = 0; i < total * 2; i++ ) {
		float v = buf[i];
		if ( v > 1.0f ) v = 1.0f;
		else if ( v < -1.0f ) v = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( v * 32767.0f ) );
	}
	f = FS_FOpenFileWrite( Cmd_Argv( 2 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_reflectionTest: couldn't open %s for writing\n", Cmd_Argv( 2 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
	}
	Com_Printf( "reflectiontest: wrote %s (%s, %s)\n", Cmd_Argv( 2 ),
		( sp_renderer && s_spatialHRTF->integer ) ? "HRTF" : "stereo pan", SPH_ReflectionsDescribe() );

	free( pcm );
	free( buf );
}

/*
================
S_Spatial_PathingTest_f

s_pathingTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz>

Needs a loaded map, reflections and pathing. Renders <sound> at s heard
from l (facing +x) three times: the direct sound (with occlusion), direct
plus what comes round obstacles, and only what comes round. Bakes the
level first if needed. Simulates synchronously, so it is repeatable.
================
*/
static void S_Spatial_PathingTest_f( void ) {
	const int slot = SP_REFL_SLOTS - 1;
	spListener_t listener;
	vec3_t source, origins[SP_REFL_SLOTS];
	qboolean active[SP_REFL_SLOTS];
	spSfx_t *sfx;
	fileHandle_t f;
	float *buf, sendLevel = 0.0f, occl = 0.0f, loss[SP_OCCL_BANDS];
	vec3_t arrival = { 0, 0, 0 }, angles = { 0, 0, 0 };
	float spread = 0.0f, pathGain = 0.0f, pathEq[3] = { 0, 0, 0 };
	qboolean haveArrival = qfalse;
	short *pcm;
	void *hrtf, *bus;
	spReflDecode_t refl;
	pthPath_t paths[PTH_MAX_PATHS];
	pthVoices_t pathVoices;
	const qboolean engine = SP_EnginePathing();
	char map[MAX_QPATH];
	int numPaths = 0;
	int segment, total, p, i;

	if ( Cmd_Argc() < 9 ) {
		Com_Printf( "usage: s_pathingTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz> [listener yaw]\n" );
		return;
	}
	if ( !sp_started || !SP_SlotsActive() ) {
		Com_Printf( "s_pathingTest: no pathing (needs s_backend spatial, and Steam Audio's reflections or s_pathingEngine engine)\n" );
		return;
	}
	SP_LoadedMap( map, sizeof( map ) );
	if ( !map[0] ) {
		Com_Printf( "s_pathingTest: no map loaded\n" );
		return;
	}
	SP_ReflUpdateLevel( map );
	sfx = SP_FindSfx( Cmd_Argv( 1 ) );
	if ( !sfx || sfx->defaultSound || !sfx->data ) {
		Com_Printf( S_COLOR_YELLOW "s_pathingTest: couldn't load %s\n", Cmd_Argv( 1 ) );
		return;
	}

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	angles[YAW] = Cmd_Argc() > 9 ? atof( Cmd_Argv( 9 ) ) : 0.0f;
	AnglesToAxis( angles, listener.axis );
	for ( i = 0; i < 3; i++ ) {
		listener.origin[i] = atof( Cmd_Argv( 3 + i ) );
		source[i] = atof( Cmd_Argv( 6 + i ) );
	}

	SP_TestBegin();
	Com_Memset( active, 0, sizeof( active ) );
	Com_Memset( origins, 0, sizeof( origins ) );
	active[slot] = qtrue;
	VectorCopy( source, origins[slot] );
	if ( sp_reflActive ) {
		SPH_ReflectionsSetSync( qtrue );
		SPH_PathingSetEnabled( s_pathing->integer != 0 );
		SPH_PathingSetRender( sp_rs.pathSource ? 1 : 0 );
		SPH_ReflectionsUpdate( listener.origin, listener.axis, (const vec3_t *)origins, active );
		SPH_ReflectionsReset( slot );
		SPH_ReflectionsSimulate();		// picks up the level, baking its paths if needed
		SP_PathingSaveBakes();
	}
	if ( engine ) {
		SP_PathGraphForLevel( map );
		numPaths = PTH_FindPaths( listener.origin, source, paths, PTH_MAX_PATHS );
	}
	SP_SyncSettings();				// with the level's pathing ready
	SP_Drain();
	if ( engine ? !PTH_Ready() : !sp_pathReady ) {
		Com_Printf( "s_pathingTest: pathing not ready (%s)\n", engine ? PTH_Describe() : SPH_ReflectionsDescribe() );
		return;
	}

	segment = ( ( sfx->frames + (int)( 0.5f * dma.speed ) + sp_block - 1 ) / sp_block ) * sp_block;
	total = segment * 3;
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );
	bus = SP_NewBus();
	hrtf = SP_NewVoice( bus );
	SP_NewReflDecode( &refl );

	for ( p = 0; p < 3; p++ ) {
		spSpatial_t sp;
		spOcclState_t os;
		double phase = 0.0, sendPhase = 0.0;
		float *out;
		int b;

		Com_Memset( &sp, 0, sizeof( sp ) );
		Com_Memset( &os, 0, sizeof( os ) );
		sp.hrtf = hrtf;
		SP_ClearVoice( hrtf );
		if ( sp_reflActive ) {
			SPH_ReflectionsReset( slot );
			SPH_ReflectionsSimulate();
		}
		SP_TestSpatialize( &sp, &os, &listener, source, SP_MASTER_VOL );
		if ( engine ) {
			// each run from silence, as Steam Audio's slot is reset above
			PTHV_Init( &pathVoices, sp_renderer, bus, (float)dma.speed );
			PTHV_SetPaths( &pathVoices, paths, numPaths );
		}
		if ( p == 0 && engine && numPaths ) {
			// the paths' mean arrival in the listener's frame, weighted by the middle band, as Steam Audio reports it
			vec3_t mean = { 0, 0, 0 };
			int k;
			pathGain = 0.0f;
			for ( k = 0; k < numPaths; k++ ) {
				VectorMA( mean, paths[k].gain[1], paths[k].arrival, mean );
				pathGain += paths[k].gain[1];
				for ( i = 0; i < 3; i++ )
					pathEq[i] += paths[k].gain[i];
			}
			for ( i = 0; i < 3; i++ )
				pathEq[i] /= pathGain;
			spread = VectorLength( mean ) / pathGain;
			VectorNormalize( mean );
			for ( i = 0; i < 3; i++ )
				arrival[i] = DotProduct( mean, listener.axis[i] );
			haveArrival = qtrue;
		} else if ( p == 0 && !engine ) {
			haveArrival = SPH_PathingArrival( slot, arrival, &spread, &pathGain, pathEq );
		}
		occl = sp.occlAmount;
		VectorCopy( sp.occlTarget, loss );
		sendLevel = sp.pathTarget;
		if ( p == 2 )
			sp.monoTarget = sp.monoCurrent = sp.target[0] = sp.target[1] = sp.current[0] = sp.current[1] = 0.0f;

		for ( b = 0; b < segment; b += sp_block ) {
			float mono[SP_MAX_BLOCK], l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
			int n = 0;
			out = buf + ( p * segment + b ) * 2;
			SP_MixVoice( sfx, &phase, 1.0, qfalse, &sp, out );
			if ( p > 0 ) {
				n = SP_Read( sfx, &sendPhase, 1.0, qfalse, mono, NULL );
				for ( i = 0; i < sp_block; i++ )
					mono[i] *= sendLevel;
			}
			if ( p > 0 && engine ) {
				// the engine's paths go into the bus before it is mixed
				Com_Memset( l, 0, sizeof( l ) );
				Com_Memset( r, 0, sizeof( r ) );
				PTHV_Render( &pathVoices, n > 0 ? mono : NULL, listener.axis, sp_block, l, r );
				for ( i = 0; i < sp_block; i++ ) {
					out[i * 2] += l[i];
					out[i * 2 + 1] += r[i];
				}
			}
			SP_MixBus( bus, out );
			if ( p > 0 && !engine ) {
				SPH_ReflectionsProcess( slot, NULL, n > 0 ? mono : NULL );
				SP_ReflectionsOut( &refl, listener.axis, l, r );
				for ( i = 0; i < sp_block; i++ ) {
					out[i * 2] += l[i];
					out[i * 2 + 1] += r[i];
				}
			}
		}
		if ( engine )
			PTHV_Free( &pathVoices );
	}
	SP_FreeVoice( &hrtf );
	SP_FreeBus( &bus );
	SP_FreeReflDecode( &refl );
	SPH_ReflectionsReset( slot );
	sp_refl[slot].used = qfalse;

	for ( i = 0; i < total * 2; i++ ) {
		float v = buf[i];
		if ( v > 1.0f ) v = 1.0f;
		else if ( v < -1.0f ) v = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( v * 32767.0f ) );
	}
	f = FS_FOpenFileWrite( Cmd_Argv( 2 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_pathingTest: couldn't open %s for writing\n", Cmd_Argv( 2 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
	}
	if ( haveArrival ) {
		// arrival as azimuth (degrees, + to the left) and elevation, in the listener's frame;
		// clear: how far the listener can see along it (a path comes in through open space)
		vec3_t world, end;
		trace_t tr;
		for ( i = 0; i < 3; i++ )
			world[i] = arrival[0] * listener.axis[0][i] + arrival[1] * listener.axis[1][i] + arrival[2] * listener.axis[2][i];
		VectorMA( listener.origin, 4096.0f, world, end );
		CM_BoxTrace( &tr, listener.origin, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
		Com_Printf( "pathingtest: arrival=%.3f/%.3f/%.3f azimuth=%.1f elevation=%.1f spread=%.3f pathgain=%.4f eq=%.3f/%.3f/%.3f clear=%.0f\n",
			arrival[0], arrival[1], arrival[2], RAD2DEG( atan2f( arrival[1], arrival[0] ) ),
			RAD2DEG( asinf( Com_Clamp( -1.0f, 1.0f, arrival[2] ) ) ), spread, pathGain, pathEq[0], pathEq[1], pathEq[2], tr.fraction * 4096.0f );
	}
	Com_Printf( "pathingtest: occlusion=%.3f loss=%.1f/%.1f/%.1f send=%.4f wrote %s (%s)\n", occl, loss[0], loss[1], loss[2],
		sendLevel, Cmd_Argv( 2 ), engine ? va( "engine pathing: %s, %i paths", PTH_Describe(), numPaths ) : SPH_ReflectionsDescribe() );

	free( pcm );
	free( buf );
}

// =======================================================================
// Init
// =======================================================================

/*
================
S_Spatial_CostTest_f

s_spatialCostTest <voices> [seconds]: the HRTF renderer's time for that many
voices at once (#10 compares the renderers at 8, 32 and 96). Each voice plays
its own pink noise and circles the listener at its own speed (60 to 360
degrees per second) and elevation, so every voice moves in every block. Only
the renderer is timed: every voice's Process, then its bus if it has one.
================
*/
#define SP_COST_MAX_VOICES	256

static void S_Spatial_CostTest_f( void ) {
	static float in[SP_COST_MAX_VOICES][SP_MAX_BLOCK];
	static sndPinkNoise_t pink[SP_COST_MAX_VOICES];
	void *voices[SP_COST_MAX_VOICES];
	vec3_t dirs[SP_COST_MAX_VOICES];
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	void *bus;
	int numVoices, blocks, timed = 0, b, v;
	int64_t us = 0;

	if ( Cmd_Argc() < 2 ) {
		Com_Printf( "usage: s_spatialCostTest <voices> [seconds]\n" );
		return;
	}
	if ( !sp_started || !sp_renderer ) {
		Com_Printf( "s_spatialCostTest: no HRTF renderer\n" );
		return;
	}
	numVoices = atoi( Cmd_Argv( 1 ) );
	if ( numVoices < 1 || numVoices > SP_COST_MAX_VOICES ) {
		Com_Printf( "s_spatialCostTest: 1 to %i voices\n", SP_COST_MAX_VOICES );
		return;
	}
	blocks = (int)( ( Cmd_Argc() > 2 ? atof( Cmd_Argv( 2 ) ) : 10.0 ) * dma.speed / sp_block );
	if ( blocks < 8 )
		blocks = 8;

	SP_TestBegin();
	bus = SP_NewBus();
	for ( v = 0; v < numVoices; v++ ) {
		voices[v] = SP_NewVoice( bus );
		if ( !voices[v] ) {
			Com_Printf( "s_spatialCostTest: the renderer made %i voices\n", v );
			numVoices = v;
			break;
		}
		SND_PinkNoiseInit( &pink[v], 1000 + v );
		VectorSet( dirs[v], 1.0f, 0.0f, 0.0f );
	}

	for ( b = 0; b < blocks && numVoices; b++ ) {
		const double t = (double)( b + 1 ) * sp_block / dma.speed;
		vec3_t ends[SP_COST_MAX_VOICES];
		int64_t t0;
		for ( v = 0; v < numVoices; v++ ) {
			const double speed = 60.0 + 300.0 * v / MAX( numVoices - 1, 1 );
			const double az = DEG2RAD( 360.0 * v / numVoices + speed * t );
			const double el = DEG2RAD( -60.0 + 120.0 * ( ( v * 7 ) % numVoices ) / numVoices );
			SND_PinkNoiseFill( &pink[v], in[v], sp_block );
			VectorSet( ends[v], (float)( cos( el ) * cos( az ) ), (float)( cos( el ) * sin( az ) ), (float)sin( el ) );
		}
		t0 = Sys_Microseconds();
		for ( v = 0; v < numVoices; v++ )
			sp_renderer->Process( voices[v], in[v], dirs[v], ends[v], l, r );
		if ( bus )
			sp_renderer->MixBus( bus, l, r );
		if ( b >= 4 ) {		// after the caches warm up
			us += Sys_Microseconds() - t0;
			timed++;
		}
		for ( v = 0; v < numVoices; v++ )
			VectorCopy( ends[v], dirs[v] );
	}

	if ( timed )
		Com_Printf( "costtest: %s renderer, %i voices, %i blocks of %i frames: %.1f us per block (%.2f us per voice), %.2f%% of a core\n",
			sp_renderer->name, numVoices, timed, sp_block, (double)us / timed, (double)us / timed / numVoices,
			(double)us / timed * dma.speed / sp_block * 1e-4 );
	for ( v = 0; v < numVoices; v++ )
		SP_FreeVoice( &voices[v] );
	SP_FreeBus( &bus );
}

/*
================
S_Spatial_PathingCompare_f

s_pathingCompare <lx> <ly> <lz> <sx> <sy> <sz>: the paths the engine's
pathing (#87) finds from the source to the listener, beside where Steam
Audio's pathing says they arrive from, on the level loaded, in one line.
Directions are in the world frame: azimuth from +x towards +y, elevation
up. The engine's graph is baked now if it isn't saved.
================
*/
static void S_Spatial_PathingCompare_f( void ) {
	const int slot = SP_REFL_SLOTS - 1;
	pthPath_t paths[PTH_MAX_PATHS];
	vec3_t listener, source, axis[3], origins[SP_REFL_SLOTS], arrival;
	qboolean active[SP_REFL_SLOTS];
	char line[1024], map[MAX_QPATH];
	float spread = 0.0f, gain = 0.0f, eq[3] = { 0.0f, 0.0f, 0.0f };
	trace_t tr;
	int n, i;

	if ( Cmd_Argc() < 7 ) {
		Com_Printf( "usage: s_pathingCompare <lx> <ly> <lz> <sx> <sy> <sz>\n" );
		return;
	}
	SP_LoadedMap( map, sizeof( map ) );
	if ( !sp_started || !map[0] ) {
		Com_Printf( "s_pathingCompare: no level loaded\n" );
		return;
	}
	for ( i = 0; i < 3; i++ ) {
		listener[i] = atof( Cmd_Argv( 1 + i ) );
		source[i] = atof( Cmd_Argv( 4 + i ) );
	}

	SP_TestBegin();
	SP_PathGraphForLevel( map );
	n = PTH_FindPaths( listener, source, paths, PTH_MAX_PATHS );
	CM_BoxTrace( &tr, listener, source, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
	Com_sprintf( line, sizeof( line ), "pathcompare: straight %.0f blocked %i; engine %i:", Distance( listener, source ),
		tr.fraction < 1.0f || tr.startsolid, n );
	for ( i = 0; i < n; i++ ) {
		const float *d = paths[i].arrival;
		Q_strcat( line, sizeof( line ), va( " %.0f %.1f %.1f %i %.1f %.5f %.5f %.5f", paths[i].length, RAD2DEG( atan2( d[1], d[0] ) ),
			RAD2DEG( asin( Com_Clamp( -1.0f, 1.0f, d[2] ) ) ), paths[i].numPoints - 2, RAD2DEG( paths[i].turn ),
			paths[i].gain[0], paths[i].gain[1], paths[i].gain[2] ) );
	}

	// Steam Audio's pathing for the same two points, as s_pathingTest asks it
	if ( !sp_reflActive ) {
		Q_strcat( line, sizeof( line ), "; steamaudio: off" );
	} else {
		SP_ReflUpdateLevel( map );
		Com_Memset( active, 0, sizeof( active ) );
		Com_Memset( origins, 0, sizeof( origins ) );
		active[slot] = qtrue;
		VectorCopy( source, origins[slot] );
		AxisClear( axis );
		SPH_ReflectionsSetSync( qtrue );
		SPH_PathingSetEnabled( qtrue );
		SPH_PathingSetRender( sp_rs.pathSource ? 1 : 0 );
		SPH_ReflectionsUpdate( listener, axis, (const vec3_t *)origins, active );
		SPH_ReflectionsReset( slot );
		SPH_ReflectionsSimulate();
		SP_PathingSaveBakes();
		if ( sp_pathReady && SPH_PathingArrival( slot, arrival, &spread, &gain, eq ) && gain > 0.0f )
			Q_strcat( line, sizeof( line ), va( "; steamaudio: %.1f %.1f %.2f %.5f %.5f %.5f", RAD2DEG( atan2( arrival[1], arrival[0] ) ),
				RAD2DEG( asin( Com_Clamp( -1.0f, 1.0f, arrival[2] ) ) ), spread, gain * eq[0], gain * eq[1], gain * eq[2] ) );
		else
			Q_strcat( line, sizeof( line ), sp_pathReady ? "; steamaudio: none" : "; steamaudio: not ready" );
		SPH_ReflectionsReset( slot );
		sp_refl[slot].used = qfalse;
	}
	Com_Printf( "%s\n", line );
}


qboolean S_Spatial_Init( soundInterface_t *si ) {
	if ( !si )
		return qfalse;

	s_khz = Cvar_Get( "s_khz", "22", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_khz, "0", "48", CV_INTEGER );
	Cvar_SetDescription( s_khz, "Specifies the sound sampling rate, (8, 11, 22, 44, 48) in kHz. Default value is 22. The spatial backend always uses at least 44 kHz." );

	s_show = Cvar_Get( "s_show", "0", CVAR_CHEAT );
	Cvar_SetDescription( s_show, "Debugging output (used sound files)." );
	s_testsound = Cvar_Get( "s_testsound", "0", CVAR_CHEAT );
	Cvar_SetDescription( s_testsound, "Debugging tool that plays a simple sine wave tone to test the sound system." );

	sp_capturing = qfalse;
	sp_underrunsShown = 0;
	s_spatialThread = Cvar_Get( "s_spatialThread", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_spatialThread, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_spatialThread, "Spatial backend: mix on a thread of its own (SDL sound driver only), so frame hitches don't cause crackles. Needs snd_restart." );
	s_spatialMixAhead = Cvar_Get( "s_spatialMixAhead", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_spatialMixAhead, "0", "0.25", CV_FLOAT );
	Cvar_SetDescription( s_spatialMixAhead, "Spatial backend: seconds of audio mixed ahead of the playback position. 0 picks 0.02 with the mixer thread (s_spatialThread) and 0.04 without it. Lower values cut latency; if crackling is heard, raise it and check s_info for underruns." );
	s_spatialBlock = Cvar_Get( "s_spatialBlock", "256", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_spatialBlock, "Spatial backend: frames per mix block, 64, 128 or 256. Smaller blocks follow movement and reach the device sooner, at more cost per frame. Requires snd_restart." );
	sp_block = s_spatialBlock->integer;
	if ( sp_block != 64 && sp_block != 128 && sp_block != 256 ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialBlock: %i is not 64, 128 or 256, using 256\n", sp_block );
		sp_block = 256;
	}
	s_spatialShow = Cvar_Get( "s_spatialShow", "0", 0 );
	Cvar_SetDescription( s_spatialShow, "Spatial backend: print underruns as they happen." );
	s_spatialHRTF = Cvar_Get( "s_spatialHRTF", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_spatialHRTF, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_spatialHRTF, "Spatial backend: 1 = 3D sound with HRTF (headphones, needs Steam Audio), 0 = classic left/right panning." );
	s_steamAudioLib = Cvar_Get( "s_steamAudioLib", SP_STEAMAUDIO_LIB, CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_steamAudioLib, "Spatial backend: Steam Audio library to load for HRTF, a file name (searched by the system and next to the executable) or a full path. Requires snd_restart." );
	s_occlusion = Cvar_Get( "s_occlusion", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_occlusion, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_occlusion, "Spatial backend: muffle sounds hidden behind world geometry." );
	s_occlusionStrength = Cvar_Get( "s_occlusionStrength", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_occlusionStrength, "0", "3", CV_FLOAT );
	Cvar_SetDescription( s_occlusionStrength, "Spatial backend: scales how much sound walls block (1 = mass law: thicker walls block more, highs more than lows)." );
	s_occlusionMovers = Cvar_Get( "s_occlusionMovers", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_occlusionMovers, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_occlusionMovers, "Spatial backend: doors, platforms and other moving brushes block sound too." );
	s_occlusionMaxLoss = Cvar_Get( "s_occlusionMaxLoss", "30", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_occlusionMaxLoss, "0", "100", CV_FLOAT );
	Cvar_SetDescription( s_occlusionMaxLoss, "Spatial backend: most a sound can lose through walls, in dB (highest band; lower bands are scaled down with it), so sounds behind thick walls stay audible." );
	s_reflections = Cvar_Get( "s_reflections", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflections, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_reflections, "Spatial backend: sound reflections and reverb from the level's geometry (needs Steam Audio). Requires snd_restart." );
	s_pathing = Cvar_Get( "s_pathing", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_pathing, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_pathing, "Spatial backend, with reflections: sound blocked by walls finds its way round them and is heard from the doorway or corner it comes through. Each level is baked once (saved in spatial/)." );
	s_pathingGain = Cvar_Get( "s_pathingGain", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_pathingGain, "0", "4", CV_FLOAT );
	Cvar_SetDescription( s_pathingGain, "Spatial backend: level of sound that comes round obstacles (pathing)." );
	s_limiter = Cvar_Get( "s_limiter", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_limiter, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_limiter, "Spatial backend: turn the output down smoothly when it would go over full scale, instead of clipping (which is heard as pops)." );
	s_pathingRender = Cvar_Get( "s_pathingRender", "ambisonic", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_pathingRender, "Spatial backend, with pathing: \"ambisonic\" renders sound that comes round obstacles at order 1 with the reflections; \"source\" renders it through the HRTF from the direction it arrives from (needs s_spatialHRTF 1)." );
	// engine by default, chosen by ear over Steam Audio's pathing (#87); it needs no Steam Audio
	s_pathingEngine = Cvar_Get( "s_pathingEngine", "engine", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_pathingEngine, "Spatial backend, with pathing: what finds the way round obstacles and plays it.\n"
		" steamaudio - Steam Audio's pathing, played with the reflections (s_pathingRender)\n"
		" engine     - the engine's own graph of the probes (baked a slice per frame, saved in spatial/), its paths played through the HRTF renderer, each from its own direction; needs no Steam Audio (default)\n"
		"Takes effect at once." );
	s_pathingSpacing = Cvar_Get( "s_pathingSpacing", "96", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_pathingSpacing, "48", "256", CV_FLOAT );
	Cvar_SetDescription( s_pathingSpacing, "Spatial backend: distance between pathing probes in game units. Smaller is more precise but bakes for longer. Applies from the next level." );
	s_reflectionGain = Cvar_Get( "s_reflectionGain", "0.5", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionGain, "0", "4", CV_FLOAT );
	Cvar_SetDescription( s_reflectionGain, "Spatial backend: level of reflections and reverb. 1 is physically based relative to a sound 1 m away; the default is quieter so nearby sounds stay clear." );
	// magls by default, chosen by ear over Steam Audio's decoder (#11)
	s_reflectionDecoder = Cvar_Get( "s_reflectionDecoder", "magls", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_reflectionDecoder, "Spatial backend: what turns the reflections (Ambisonics) into the two ears.\n"
		" steamaudio - Steam Audio's decoder, with the HRTF of s_hrtfFile\n"
		" magls      - the engine's MagLS decoder from s_hrtfData (tools/audio/hrtf_cook.py), rotated to the listener every block; Steam Audio's if the tables have none (default)\n"
		"Takes effect at once." );
	s_reflectionType = Cvar_Get( "s_reflectionType", "convolution", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_reflectionType, "Spatial backend: \"convolution\" convolves each whole reflection response; \"hybrid\" convolves the first 0.2 s and models the rest (usually slower with few positions). Requires snd_restart." );
	s_reflectionRays = Cvar_Get( "s_reflectionRays", "2048", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflectionRays, "256", "16384", CV_INTEGER );
	Cvar_SetDescription( s_reflectionRays, "Spatial backend: rays traced per reflection simulation (more = smoother, slower). Requires snd_restart." );
	s_reflectionDuration = Cvar_Get( "s_reflectionDuration", "1.0", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflectionDuration, "0.2", "3", CV_FLOAT );
	Cvar_SetDescription( s_reflectionDuration, "Spatial backend: seconds of each reflection response simulated. Requires snd_restart." );
	s_reflectionBounces = Cvar_Get( "s_reflectionBounces", "8", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionBounces, "1", "64", CV_INTEGER );
	Cvar_SetDescription( s_reflectionBounces, "Spatial backend: bounces per ray (more = longer, more accurate reverb tails, slower)." );
	s_reflectionInterval = Cvar_Get( "s_reflectionInterval", "100", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionInterval, "10", "1000", CV_INTEGER );
	Cvar_SetDescription( s_reflectionInterval, "Spatial backend: milliseconds between reflection simulations (lower = follows movement faster, more CPU)." );
	s_reflectionEmbree = Cvar_Get( "s_reflectionEmbree", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflectionEmbree, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_reflectionEmbree, "Spatial backend: trace reflections with Intel Embree (faster) instead of Steam Audio's own ray tracer. Requires snd_restart." );
	s_reflectionSources = Cvar_Get( "s_reflectionSources", "12", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionSources, "1", va( "%i", SP_REFL_SLOTS ), CV_INTEGER );
	Cvar_SetDescription( s_reflectionSources, "Spatial backend: most sound positions with their own reflections (each costs CPU); further sounds share the nearest one." );
	s_hrtfFile = Cvar_Get( "s_hrtfFile", "", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_hrtfFile, "Spatial backend: path to an HRTF in SOFA format (SimpleFreeFieldHRIR), e.g. a full-sphere dataset such as SADIE II. Empty uses Steam Audio's built-in HRTF, which has no data below about 45 degrees down. Requires snd_restart." );
	// hoa5 by default, chosen by ear over steamaudio and voice (#10); it costs least from about 14 voices
	s_hrtfRenderer = Cvar_Get( "s_hrtfRenderer", "hoa5", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_hrtfRenderer, va( "Spatial backend: what renders the direct sound's HRTF (%s).\n"
		" steamaudio - Steam Audio's binaural effect with the SOFA file of s_hrtfFile (s_steamAudioLib)\n"
		" voice      - the engine's own, with the tables of s_hrtfData (tools/audio/hrtf_cook.py): blends the three measured directions around each sound and moves each ear's delay per sample\n"
		" hoa5       - the engine's order-5 Ambisonics: every sound into one 36-channel bus, decoded once per block by the order-5 decoder of s_hrtfData; costs less per sound than voice\n"
		"If the one chosen can't run (voice and hoa5 need s_hrtfData), another that can is used. Requires snd_restart.", SR_Names() ) );
	s_hrtfInterpolation = Cvar_Get( "s_hrtfInterpolation", "nearest", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_hrtfInterpolation, "Spatial backend: how the HRTF is taken between measured directions.\n"
		" nearest  - the nearest measured direction; keeps the time difference between the ears and steps between directions (small steps with dense sets such as SADIE II; tools/audio/hrtf_cook.py smooths their spectra)\n"
		" bilinear - blend of the four nearest; Steam Audio 4.8.1 then keeps little of the time difference between the ears\n"
		"Takes effect at once." );
	// 2 by default: as smooth as 1 in #4's motion test and ahead of 0 instead of behind (quake3e-engine-plan.md)
	s_spatialGlide = Cvar_Get( "s_spatialGlide", "2", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_spatialGlide, "0", "2", CV_INTEGER );
	Cvar_SetDescription( s_spatialGlide, "Spatial backend: how a sound's direction and gains move between the game's updates.\n"
		" 0 - each update's values over the next mix block\n"
		" 1 - over the time to the next update, reaching each update's values one update later\n"
		" 2 - as 1, with the direction aimed where it will be at the next update if it keeps turning\n"
		"Gaps over 100 ms are not glided across." );

	// ask the device for a high rate and a small buffer; ignored by drivers that can't
	dmaHints.minSpeed = 48000;
	dmaHints.deviceSamples = SP_DEVICE_FRAMES;

	if ( !SNDDMA_Init() ) {
		Com_Memset( &dmaHints, 0, sizeof( dmaHints ) );
		return qfalse;
	}
	Com_Memset( &dmaHints, 0, sizeof( dmaHints ) );

	if ( dma.speed < SP_MIN_SPEED ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: spatial sound backend needs at least %i Hz, device gave %i Hz\n", SP_MIN_SPEED, dma.speed );
	}

	sp_started = qtrue;
	sp_muted = qtrue;
	sp_numSfx = 0;
	Com_Memset( sp_sfxHash, 0, sizeof( sp_sfxHash ) );

	// the link: empty queue, no snapshot, render clock at 0
	Snd_AtomicSet( &sp_cmdHead, 0 );
	Snd_AtomicSet( &sp_cmdTail, 0 );
	SP_TripleInit( &sp_snapLink, &sp_snapBufs[0], &sp_snapBufs[1], &sp_snapBufs[2] );
	SP_TripleInit( &sp_statsLink, &sp_statsBufs[0], &sp_statsBufs[1], &sp_statsBufs[2] );
	SP_TripleInit( &sp_slotLink, &sp_slotBufs[0], &sp_slotBufs[1], &sp_slotBufs[2] );
	Snd_AtomicSet( &sp_pubMixtime, 0 );
	Snd_AtomicSet( &sp_pubSoundtime, 0 );
	Snd_AtomicSet( &sp_rawEnd, 0 );
	Snd_AtomicSet( &sp_resets, 0 );
	Snd_AtomicSet( &sp_statsResets, 0 );
	Snd_AtomicSet( &sp_clearRingAsks, 0 );
	Snd_AtomicSet( &sp_muteNow, 0 );
	Snd_AtomicSet( &sp_idleNow, 1 );
	{
		int i;
		for ( i = 0; i < MAX_CHANNELS; i++ )
			Snd_AtomicSet( &sp_chanDone[i], 0 );
		for ( i = 0; i < MAX_GENTITIES; i++ )
			Snd_AtomicSet( &sp_loopPlaying[i], 0 );
	}

	// game side
	Com_Memset( sp_gameChannels, 0, sizeof( sp_gameChannels ) );
	Com_Memset( sp_gameEntities, 0, sizeof( sp_gameEntities ) );
	Com_Memset( &sp_snapBuild, 0, sizeof( sp_snapBuild ) );
	Com_Memset( &sp_gameListener, 0, sizeof( sp_gameListener ) );
	sp_gameListener.axis[0][0] = sp_gameListener.axis[1][1] = sp_gameListener.axis[2][2] = 1.0f;
	sp_gameLoopsHigh = 0;
	sp_startSeq = sp_respatSeq = 0;
	sp_settingsValid = qfalse;
	sp_resetsSeen = sp_statsResetsSent = sp_clearRingAsked = 0;
	sp_pathReady = qfalse;

	// render side
	Com_Memset( sp_channels, 0, sizeof( sp_channels ) );
	Com_Memset( sp_entities, 0, sizeof( sp_entities ) );
	Com_Memset( sp_chanTail, 0, sizeof( sp_chanTail ) );
	Com_Memset( &sp_listener, 0, sizeof( sp_listener ) );
	sp_listener.axis[0][0] = sp_listener.axis[1][1] = sp_listener.axis[2][2] = 1.0f;
	Com_Memset( &sp_rs, 0, sizeof( sp_rs ) );
	sp_snapFront = NULL;
	sp_respatApplied = 0;
	sp_glideSpan = 0;
	sp_mixtime = sp_loopEpoch = 0;
	sp_stageStart = sp_stageEnd = 0;
	Com_Memset( &sp_stats, 0, sizeof( sp_stats ) );
	sp_stats.limMin = 1.0f;
	sp_statsResetsSeen = 0;
	SP_LimiterReset();

	// the drive
	sp_dmaBuffers = 0;
	sp_oldSamplePos = 0;
	sp_soundtime = sp_cursor = sp_clearedTo = 0;
	sp_clockValid = qfalse;
	sp_clearRingDone = 0;
	Com_Memset( &sp_lead, 0, sizeof( sp_lead ) );

	// before SR_FrontResponse, so the loudness calibration uses the chosen interpolation
	SP_ApplyHRTFInterpolation();
	sp_renderer = NULL;
	if ( dma.channels == 2 ) {
		int i;
		// Steam Audio, when it loads, gives the reflections and paths their
		// HRTF whichever renderer plays the direct sound
		if ( SPH_Init( s_steamAudioLib->string, s_hrtfFile->string, dma.speed, sp_block ) ) {
			const float response = SR_FrontResponse( &sr_steamAudio, sp_block );
			sp_saGain = ( response > 1e-6f ) ? SP_HRTF_FRONT_LEVEL / response : SP_HRTF_FRONT_LEVEL;
		}
		sp_renderer = SR_Start( s_hrtfRenderer->string, dma.speed, sp_block );
		if ( sp_renderer == &sr_steamAudio ) {
			sp_hrtfGain = sp_saGain;
			Com_Printf( "HRTF front response %.3f, gain %.3f\n", SP_HRTF_FRONT_LEVEL / sp_hrtfGain, sp_hrtfGain );
		} else if ( sp_renderer ) {
			const float response = SR_FrontResponse( sp_renderer, sp_block );
			sp_hrtfGain = ( response > 1e-6f ) ? SP_HRTF_FRONT_LEVEL / response : SP_HRTF_FRONT_LEVEL;
			Com_Printf( "HRTF %s: front response %.3f, gain %.3f\n", sp_renderer->name, response, sp_hrtfGain );
		}
		sp_bus = SP_NewBus();
		for ( i = 0; i < MAX_CHANNELS; i++ )
			sp_chanHRTF[i] = SP_NewVoice( sp_bus );
	}
	if ( SPH_Active() ) {
		if ( s_reflections->integer ) {
			sphReflSettings_t rs;
			rs.numSlots = SP_REFL_SLOTS;
			rs.duration = s_reflectionDuration->value;
			rs.convolution = !Q_stricmp( s_reflectionType->string, "convolution" );
			rs.rays = s_reflectionRays->integer;
			rs.embree = s_reflectionEmbree->integer != 0;
			sp_reflActive = SPH_ReflectionsInit( &rs );
			if ( sp_reflActive )
				SP_ReflDecodeInit();
		}
	}
	Com_Memset( sp_refl, 0, sizeof( sp_refl ) );
	Com_Memset( sp_gamePathSearched, 0, sizeof( sp_gamePathSearched ) );
	SP_PathVoicesInit();
	sp_reflMap[0] = '\0';

	// other drivers may restart the device or shut sound down from inside
	// their buffer calls, which must stay on the main thread
	sp_threadWanted = s_spatialThread->integer != 0;
	if ( sp_threadWanted && ( !dma.driver || strcmp( dma.driver, "SDL" ) ) ) {
		Com_Printf( "spatial: mixer thread needs the SDL sound driver, mixing on the main thread\n" );
		sp_threadWanted = qfalse;
	}
	Snd_AtomicSet( &sp_mixAheadFrames, SP_MixAhead() );

	S_Spatial_StopAllSounds();

	Cmd_AddCommand( "s_spatialTest", S_Spatial_Test_f );
	Cmd_AddCommand( "s_pathingCompare", S_Spatial_PathingCompare_f );
	Cmd_AddCommand( "s_spatialCostTest", S_Spatial_CostTest_f );
	Cmd_AddCommand( "s_spatialSweepTest", S_Spatial_SweepTest_f );
	Cmd_AddCommand( "s_occlusionTest", S_Spatial_OcclusionTest_f );
	Cmd_AddCommand( "s_reflectionTest", S_Spatial_ReflectionTest_f );
	Cmd_AddCommand( "s_pathingTest", S_Spatial_PathingTest_f );

	si->Shutdown = S_Spatial_Shutdown;
	si->StartSound = S_Spatial_StartSound;
	si->StartLocalSound = S_Spatial_StartLocalSound;
	si->StartBackgroundTrack = SP_StartBackgroundTrack;
	si->StopBackgroundTrack = SP_StopBackgroundTrack;
	si->RawSamples = SP_RawSamples;
	si->StopAllSounds = S_Spatial_StopAllSounds;
	si->ClearLoopingSounds = S_Spatial_ClearLoopingSounds;
	si->AddLoopingSound = S_Spatial_AddLoopingSound;
	si->AddRealLoopingSound = S_Spatial_AddRealLoopingSound;
	si->StopLoopingSound = S_Spatial_StopLoopingSound;
	si->Respatialize = S_Spatial_Respatialize;
	si->UpdateEntityPosition = S_Spatial_UpdateEntityPosition;
	si->Update = S_Spatial_Update;
	si->DisableSounds = S_Spatial_DisableSounds;
	si->BeginRegistration = S_Spatial_BeginRegistration;
	si->RegisterSound = S_Spatial_RegisterSound;
	si->ClearSoundBuffer = S_Spatial_ClearSoundBuffer;
	si->SoundInfo = S_Spatial_SoundInfo;
	si->SoundList = S_Spatial_SoundList;

	// the render side starts with the cvars' settings, as the mixer thread
	// may mix before the first S_Update (a level loaded from the command line)
	SP_SyncSettings();
	SP_Drain();
	SP_StartThread();

	return qtrue;
}
