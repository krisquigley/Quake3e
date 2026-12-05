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
 * snd_sp_local.h -- shared by the spatial backend's files (s_backend spatial)
 *
 * snd_spatial.c     the interface (soundInterface_t), sounds, music, s_info, test commands
 * snd_sp_link.c     the link between the game side and the render side
 * snd_sp_mixer.c    the render side: voices, spatialization, reflections, limiter
 * snd_sp_occlusion.c  occlusion traces (game side)
 * snd_sp_room.c     the reflection slots' rooms, for the engine's late tail (game side)
 * snd_sp_field.c    s_reflectionTest's energy fields: the engine's tracer (game side)
 * snd_sp_drive.c    render output to the device; the mixer thread
 * snd_sp_speakers.c  the map's looping speakers, from its entities (game side)
 * snd_sp_surfaces.c  a cooked level's own sound class for its surfaces (game side)
 */
#ifndef SND_SP_LOCAL_H
#define SND_SP_LOCAL_H

#include "snd_local.h"
#include "snd_acoustics.h"
#include "snd_codec.h"
#include "snd_renderer.h"
#include "snd_ambisonics.h"
#include "snd_reverb.h"
#include "snd_room.h"
#include "snd_air.h"
#include "snd_hrtfdata.h"
#include "snd_pathing.h"
#include "snd_pathvoice.h"
#include "snd_spread.h"
#include "client.h"
#include "snd_thread.h"

// =======================================================================
// Constants
// =======================================================================

#define SP_MAX_BLOCK		256			// largest mix block (s_spatialBlock); arrays are sized by it
#define SP_DEVICE_FRAMES	512			// device period asked of the driver (dmaHints.deviceSamples) for push rendering
#define SP_PULL_PERIOD		128			// device period for pull rendering when s_spatialPeriod is 0 (#6)
#define SP_STALE_MS			250			// with pull rendering, loops fade out after this long without a snapshot

// mix-ahead when s_spatialMixAhead is 0, from #3's lead test (q3dm6, 8 bots,
// 125 fps, 5 minutes, quake3e-engine-plan.md): with the mixer thread 0.02 s
// ran with no underrun and a margin of 9.3 ms over a 3 ms longest lock wait,
// with Steam Audio's HRTF, reflections and pathing as without them (removed
// since, #340); mixing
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
#define SP_MAX_MOVERS		128			// doors, platforms and other brush entities traced for occlusion
#define SP_UNITS_PER_METRE	SND_UNITS_PER_METRE

// one-shot Doppler (#15)
#define SP_SOUND_SPEED		( SND_SPEED_OF_SOUND * SND_UNITS_PER_METRE )	// game units per second
#define SP_DOPPLER_MAX		0.5f		// of the speed of sound: a distance changing faster is a jump (a teleport), not motion
#define SP_DOPPLER_GLIDE	0.025f		// s for the read rate to move most of the way to a new speed

// reflections
#define SP_REFL_SLOTS		32			// sound positions simulated at once
#define SP_REFL_HOLD		4.0f		// longest a slot may ring out after its last input
#define SP_REFL_GROUP		160.0f		// sounds this close (about 5 m) share reflections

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
	int			reflInterval;		// s_reflectionInterval
	float		reflGain;			// s_reflectionGain
	qboolean	pathing;			// s_pathing, and the level's graph is in place
	qboolean	enginePathing;		// s_pathing
	qboolean	slotsActive;		// reflection slots run: the engine's tail or its pathing
	float		pathingGain;		// s_pathingGain
	float		ambientRadius;		// s_ambientRadius: the size of the loops that maps place (#88)
	int			glide;				// s_spatialGlide
	int			imageDest;			// s_reflectionEarly imagesource: where the taps go (SP_IMAGE_*), 0 = off
	float		imageFade;			// s_imageSourceFade, ms
	int			imageMaxTaps;		// s_imageSourceMaxTaps: the most taps rendered in a block, 0 = no limit
	qboolean	fill;				// s_reflectionFill: the early fill over the engine's tail (#212), and the tail starts after it
	int			fillMaxTaps;		// s_reflectionFillMaxTaps: the most fill taps in a block, 0 = no limit
	qboolean	fillOrder3;			// s_reflectionFillDirection 2: the fill at order 3, on hoa5's bus or the order-3 early bus (#344)
	float		earlyGain[SND_BANDS];	// s_reflectionEarlyTone and s_reflectionEarlyLevel: the image sources' and the fill's gain per band (SP_EarlyGains, #275)
	qboolean	reflTail;			// the engine's late tail plays the slots' reflections (s_reflections, #17)
	float		tailDecay;			// s_reflectionDecayScale: the tail's decay times over the room's
	float		tailHighDecay;		// s_reflectionTailHighDecay: its tone, the highest band's decay over the room's (#261)
	float		tailLevel;			// s_reflectionTailLevel: its strength, dB (#261)
	qboolean	profile;			// s_spatialProfile: time each stage (#148)
	qboolean	airAbsorption;		// s_airAbsorption (#15)
	qboolean	dopplerOneShot;		// s_dopplerOneShot (#15), for one-shot sounds that start after it is set
	qboolean	nearField;			// s_nearField (#13)
	float		nearFieldMaxBoost;	// s_nearFieldMaxBoost, dB
} spSettings_t;

// per-voice spatial state (render side)
typedef struct {
	float		target[2];			// per-ear gains wanted after the next block (pan mode, head-locked sounds)
	float		current[2];			// per-ear gains applied at the end of the last block
	float		monoTarget;			// distance gain for HRTF mode
	float		monoCurrent;
	vec3_t		dir;				// direction to the source in the listener frame (forward, left, up)
	float		width;				// half-angle of the cone the source fills (srPose_t), from its radius (#88)
	float		distance;			// metres from the head's centre (srPose_t), with s_nearField; 0: none (#13)
	qboolean	headLocked;			// the listener's own sounds: not positioned
	qboolean	primed;				// current values are valid
	void		*hrtf;				// binaural state, NULL without an HRTF renderer
	qboolean	tail;				// binaural state may still have output after the input stopped
	// occlusion, from the game side's traces
	float		occlAmount;			// fraction of rays blocked (for reporting)
	float		occlTarget[3];		// loss per band in dB: below 500 Hz, to 2 kHz, above
	float		occlCurrent[3];		// smoothed values applied at the end of the last block
	qboolean	occlEngaged;		// filter running (state valid)
	float		occlState[2][4];	// band-split filter state per channel
	// air absorption (#15): two one-pole low-passes for the source's distance (snd_air.c)
	float		airTarget;			// their pole for the last update's distance; 0: none
	float		airCurrent;			// as applied at the end of the last block
	qboolean	airEngaged;			// filters running (state valid)
	float		airState[2][2];		// per channel
	// one-shot Doppler (#15): the sound is read faster as its distance falls
	// and slower as it grows, by the rate at which the distance changes
	qboolean	doppler;			// on for this voice (a one-shot that started with s_dopplerOneShot 1)
	float		dopplerDist;		// the last update's distance, game units; < 0: none yet
	float		dopplerSpeed;		// the distance's change per second, game units, from the last two updates
	float		dopplerNow;			// following it (SP_DOPPLER_GLIDE), as the last block applied it
	// reflections
	vec3_t		origin;				// world position (the listener's for head-locked sounds)
	int			reflKey;			// voices with the same key share reflections; 0 = none
	float		reflTarget;			// send level into the reflection simulation
	float		reflCurrent;
	// pathing: what occlusion takes off the direct sound goes round the obstacles
	float		pathTarget;			// send level into the path simulation
	float		pathCurrent;
	// image sources (#16): the image voice it sends to (snd_sp_image.c), 1-based, and that voice's id then;
	// -1 when it found none free
	int			image;
	int			imageId;
	float		imageTarget;		// the send's level, before the paths' distance law
	// glide (s_spatialGlide): each update's targets are reached over glideLen
	// frames of output, from the values the voice had when the update came
	float		from[SP_GAINS];		// gains when the update came (SP_GainCurrents order)
	float		end[SP_GAINS];		// gains at the end of the block being mixed
	srPose_t	fromPose;			// pose when the update came
	srPose_t	toPose;				// pose the glide ends at: dir and width, the direction perhaps extrapolated from prevDir
	vec3_t		prevDir;			// the previous update's dir
	srPose_t	endPose;			// pose at the end of the block being mixed
	int			glideLen;			// frames from the update to its targets
	int			glidePos;			// frames mixed since the update
	sprVoice_t	split;				// crossover of the spread bus's split (#88)
} spSpatial_t;

// a one-shot sound playing in a channel slot (render side)
typedef struct {
	spSfx_t		*sfx;				// NULL: the slot is free
	int			seq;				// the START that put it there
	float		masterVol;			// 0..255 before spatialization
	qboolean	ambient;			// one of the map's one-shot speakers (#159): s_ambientRadius's width
	float		ambientSize;		// its own size with s_ambientSizes (#159 item 3); 0: s_ambientRadius
	double		pos;				// next frame to play; between frames with one-shot Doppler (#15)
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
	qboolean	fadeIn;				// faded out for want of snapshots (pull): comes back from silence
} spEntity_t;

// the game side's occlusion schedule for one voice: traced when the voice
// starts, then at most SP_OCCL_RATE times a second
typedef struct {
	spOccl_t	occl;
	int			time;				// when it was last traced: cls.realtime for a live voice, sp_mixtime in the tests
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
	qboolean	local;				// a local sound (#155): head-locked, and nothing to the reflections
	spOcclState_t	occl;
} spGameChannel_t;

// an entity as the game side sees it: set by the game every frame
typedef struct {
	vec3_t		origin;				// also the entity's position for entity-following sounds
	vec3_t		velocity;
	spSfx_t		*sfx;
	qboolean	active;
	qboolean	kill;				// AddLoopingSound (cleared each frame) vs AddRealLoopingSound
	// whether the loop is one of the map's speakers (snd_sp_speakers.c), for
	// the sound, origin and speaker list it was last checked with
	qboolean	matched;
	const spSfx_t	*matchSfx;
	vec3_t		matchOrigin;
	int			matchGeneration;
	float		matchSize;			// the matched speaker's own size (spkSpeaker_t), 0 for none
	qboolean	doppler;
	float		dopplerScale;
	void		*voice;				// its loop's renderer voice, made at its first loop
	spOcclState_t	occl;
} spGameEntity_t;


// s_spatialProfile (#148): adds the time since t to *acc, and returns now
static ID_INLINE int64_t SP_Lap( int64_t *acc, int64_t t ) {
	const int64_t now = Sys_Microseconds();
	*acc += now - t;
	return now;
}

// =======================================================================
// snd_spatial.c
// =======================================================================

extern int			sp_block;
extern float		sp_hrtfGain;
extern const sndRenderer_t	*sp_renderer;
extern srBus_t		*sp_bus;
extern sprBus_t		*sp_spread;
extern spSfx_t		sp_sfx[SP_MAX_SFX];
extern cvar_t		*s_occlusion;
extern cvar_t		*s_occlusionStrength;
extern cvar_t		*s_occlusionMaxLoss;
extern cvar_t		*s_occlusionMovers;

// =======================================================================
// snd_sp_occlusion.c (game side)
// =======================================================================

// doors, platforms and other brush entities, traced for occlusion
typedef struct {
	int				index;				// the inline model's number
	clipHandle_t	model;
	vec3_t			origin;
	vec3_t			angles;
	vec3_t			absmin, absmax;		// world-space bounds (a sphere's box if rotated)
} spMover_t;

extern spMover_t	sp_movers[SP_MAX_MOVERS];
extern int			sp_numMovers;
int SP_UpdateMovers( void );		// returns the brush entities in the snapshot, those left out included
void SP_MoverPoses( spPoseSet_t *out );
float SP_Occlusion( const vec3_t listener, const vec3_t source, float loss[SP_OCCL_BANDS] );
qboolean SP_OcclOff( spOcclState_t *os, qboolean headLocked );
int SP_OcclDue( const spOcclState_t *os, int now, int perSecond );
void SP_OcclTrace( spOcclState_t *os, const vec3_t listener, const vec3_t source, int now );
void SP_OcclUpdate( spOcclState_t *os, qboolean fresh, qboolean headLocked, const vec3_t listener, const vec3_t source,
	int now, int perSecond );

// =======================================================================
// snd_sp_room.c (game side)
// =======================================================================

// The engine tail's input (#17): each slot's room, as a decay time and a
// level per band, and the share of it the listener hears; the tail takes them
// as SPC_ROOM. A room model makes them from the level's scene, on the sound
// worker (#189): the room estimate (snd_sp_room.c), or the tracer's fields
// (snd_sp_roomfield.c, #216), as s_reflectionTail says.
typedef struct spRoomScene_s spRoomScene_t;		// the level's triangles (snd_sp_room.c)
// what making a room took, for s_spatialProfile (#348): its model fills the
// parts it has, by SP_WorkerJobClock, so the early fill's traces it served
// aren't counted
typedef struct {
	int64_t		pointsUs;			// the points that show the room (RM_Estimate)
	int64_t		traceUs;			// the tracer's rays, for a model that traces
	int64_t		fitUs;				// the decay's fit to the traced field
	int64_t		casts;				// the trace's rays and shadow rays tested
	int64_t		rays, hits;			// the rays traced, and the surfaces they reached; 64 bits, as s_spatialProfile adds them up from one s_info to the next
} spRoomCost_t;
typedef struct {
	rvbParams_t	params;				// decay (s) and level per band
	int			walls;				// points that show the room, for Heard
	vec3_t		wall[RM_RAYS];
	int			behind;				// the estimate's rays that started behind a surface, for s_info
	spRoomCost_t	cost;
} spRoom_t;
// the rays a room traces (snd_sp_roomfield.c), and the bounces each may make,
// the same at every profile: the room's own, whatever s_reflectionRays and
// s_reflectionBounces, which the early fill traces with (#358). At 64 a ray
// ends by s_reflectionDuration rather than by the count, at each profile's
// duration, so a room's decay doesn't follow a bounce setting. At 194 places
// on q3dm6, against 16384 rays with no limit at 1.0 s, the low band's decay
// was 0.93 of it at the median (0.76 to 1.19, 10th to 90th percentile),
// where 2048 rays gave 0.43 at 8 bounces and 0.69 at 16. 2048 rays of 64
// spread less (0.80 to 1.16) for twice the casts; 1024's more scatter is in
// rooms with two slopes, which one decay can't describe anyway. On the four
// demo (darwin-aarch64) a room took 9.7 to 9.8 ms on the sound worker at the
// reflections profile and 9.1 ms at reflections-high, against 7.1 to 7.2 and
// 9.8 to 9.9 ms at 2048 rays and the profiles' 8 and 16 bounces.
// s_reflectionTail's description quotes both
#define SP_ROOM_RAYS		1024
#define SP_ROOM_BOUNCES		64
// what a model may trace with beyond the scene: the live reflections'
// duration, copied into each job (#216), and the job's own threads and serve
typedef struct {
	float		duration;			// s: s_reflectionDuration
	int			threads;			// the tracer's, the calling thread included
	qboolean	serve;				// on the sound worker: SP_WorkerServe between its parts, so a kept job asked for waits for one (#293)
} spRoomSettings_t;
typedef struct {
	const char	*key;				// s_reflectionTail's value
	const char	*name;
	// its calibration, which goes with each of its rooms to the tail (spRoomParams_t)
	qboolean	decayScaled;
	float		levelScale;
	void		( *Estimate )( const spRoomScene_t *scene, const spRoomSettings_t *settings, const vec3_t origin, spRoom_t *room );
	float		( *Heard )( const spRoomScene_t *scene, const vec3_t listener, const spRoom_t *room );	// 0 to 1
} spRoomModel_t;

extern const spRoomModel_t	sp_roomEstimate;	// snd_sp_room.c
extern const spRoomModel_t	sp_roomField;		// snd_sp_roomfield.c

struct trScene_s;		// snd_tracer.h
// the scene's tracer's scene, for a model that traces it
const struct trScene_s *SP_RoomSceneTracer( const spRoomScene_t *scene );
// the movers' scene where the job's poses put them, NULL for none (#273):
// TR_TraceOver's second scene
const struct trScene_s *SP_RoomSceneMovers( const spRoomScene_t *scene );

// a room as the tail takes it (SPC_ROOM; SP_TailRoom makes the tail's
// parameters): the model's decay and level, with the model's own
// calibration of them (#216)
typedef struct {
	rvbParams_t	room;				// decay (s) and level per band, as the model made them
	qboolean	decayScaled;		// s_reflectionDecayScale applies to the decay, the level by its inverse
	float		levelScale;			// then the level by this
} spRoomParams_t;

void SP_RoomInit( void );
void SP_RoomShutdown( void );
qboolean SP_RoomSetModel( const char *key, const spRoomSettings_t *settings );
void SP_RoomSetLevel( const spGeometry_t *geom, const char *key );	// key: SP_LevelKey's, by which the rooms tell levels apart
const char *SP_RoomLevel( void );		// the key of the scene's level
float SP_RoomEstimateHeard( const char *map, const char *level, const vec3_t origin, const vec3_t listener, spRoomParams_t *p,
	spRoomParams_t *alone, float *aloneHeard );
void SP_RoomUpdate( const char *level, const vec3_t listener );
void SP_RoomClear( void );
void SP_RoomInfo( void );

// =======================================================================
// snd_sp_field.c (game side)
// =======================================================================

// the tracer's scene of a level's geometry, with the materials' acoustics
struct trScene_s *SP_TracerScene( const spGeometry_t *geom );
// the inline models (#229) as the tracer's second scene (TR_TraceOver),
// where a pose set puts them (#273). One thread at a time places and traces
typedef struct {
	spGeometry_t		*models;	// SP_CopyModels'; NULL: the level has none
	spGeometry_t		geom;		// their triangles placed, for SP_TracerScene
	struct trScene_s	*scene;		// NULL: none placed
	spPoseSet_t			poses;		// where they were placed
	qboolean			placed;
	int					moved;		// times placed anew
	int64_t				us;			// placing them
} spMoverScene_t;
void SP_MoverSceneSet( spMoverScene_t *ms, const spGeometry_t *geom );		// geom's inline models; NULL: none
void SP_MoverSceneFree( spMoverScene_t *ms );
qboolean SP_MoverScenePlace( spMoverScene_t *ms, const spPoseSet_t *poses );	// qtrue: placed anew
void SP_FieldTest( const char *map, const vec3_t listener, vec3_t axis[3], const vec3_t source,
	int rays, int bounces, float duration, int order );

#endif // SND_SP_LOCAL_H
