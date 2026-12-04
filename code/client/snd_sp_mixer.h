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
 * snd_sp_mixer.h -- the render side of the spatial backend (snd_sp_mixer.c)
 */
#ifndef SND_SP_MIXER_H
#define SND_SP_MIXER_H

#include "snd_sp_link.h"

// =======================================================================
// snd_sp_mixer.c (render side)
// =======================================================================

// a sound position in the reflection simulation (SP_ReflSlot)
typedef struct {
	qboolean	used;
	unsigned	opens;				// times it has opened: each new count is another sound's (#302); wraps
	vec3_t		origin;
	vec3_t		sumPos;				// this block's voices, weighted by level
	float		sumWeight;
	int			lastFed;			// sp_mixtime of the last block with input
	qboolean	fed;				// has input this block
	float		in[SP_MAX_BLOCK];
	qboolean	pathFed;
	float		pathIn[SP_MAX_BLOCK];	// the blocked part of the slot's sounds, for pathing
	int			lastPathFed;		// sp_mixtime of the last block with pathing input
	qboolean	havePathFed;		// lastPathFed is set: the clock starts at 0 again with snd_restart (#318)
	// the engine's pathing (#87): the paths' voices (searched on the game side, played here)
	pthVoices_t	paths;
	// the engine's late tail (#17): made at init, with the room it plays
	rvbTail_t	*tail;
	qboolean	roomKnown;
	vec3_t		roomAt;				// where the room was estimated
	spRoomParams_t	room;			// as its model made it (SP_TailRoom makes the tail's)
	float		coupling;			// the gain at which the listener hears it (SP_TailHeard of SPC_ROOM's share)
	float		couplingNow;		// gliding to it
} spReflSlot_t;

// a decode state of the reflections (SP_ReflectionsOut)
typedef struct {
	ambBus_t	*bus;
	float		R[AMB_MAX_CHANNELS * AMB_MAX_CHANNELS];	// the last block's rotation
	ambBus_t	*earlyBus;			// the early part at its own order (SPH_ReflectionsEarlyOrder)
	float		earlyR[AMB_MAX_CHANNELS * AMB_MAX_CHANNELS];
	qboolean	primed;
	int			frames;				// the block it decodes: the render block, or the lane's (#14)
	float		*work;				// SP_ReflectionsOutN's channels, frames each
	// with the lane, the render side's decodes Steam Audio's paths (SP_PathsOut)
	float		pathR[SND_SH_CHANNELS( 1 ) * SND_SH_CHANNELS( 1 )];
	qboolean	pathPrimed;
} spReflDecode_t;

extern spChannel_t	sp_channels[MAX_CHANNELS];
extern spEntity_t	sp_entities[MAX_GENTITIES];
extern spListener_t	sp_listener;
extern int			sp_glideSpan;
extern int			sp_updateSpan;
extern const float	*sp_fdKernel;
extern spSettings_t	sp_rs;
extern int			sp_respatApplied;
extern int			sp_mixtime;
extern int			sp_loopEpoch;
extern spSpatial_t	sp_chanTail[MAX_CHANNELS];
extern void			*sp_chanHRTF[MAX_CHANNELS];
extern int			sp_stageStart;
extern int			sp_stageEnd;
extern spStats_t	sp_stats;
extern int			sp_statsResetsSeen;
extern spReflSlot_t	sp_refl[SP_REFL_SLOTS];
extern ambDecoder_t		sp_reflDecoder;
extern ambDecoder_t		sp_reflEarlyDecoder;
extern spReflDecode_t	sp_reflDecode;
void SP_NewReflDecode( spReflDecode_t *d );
void SP_NewReflDecodeFrames( spReflDecode_t *d, int frames );
void SP_FreeReflDecode( spReflDecode_t *d );
void SP_ReflDecodeInit( qboolean tail );
void SP_TailsInit( void );
void SP_TailsFree( void );
void SP_TailsOut( spReflDecode_t *d, float *const *field, float *l, float *r );
void			SP_TailImagesOut( spReflDecode_t *d, vec3_t axis[3], float *l, float *r );	// the image sources (#16) over it, or over the lane
void SP_TailRoom( const spRoomParams_t *room, rvbParams_t *tail );
float SP_TailHeard( float share );
// a tone over the bands as an energy factor for band: high for the high
// band, 1 for the low band, the band between on a log scale (#275)
float SP_BandTilt( float high, int band );
// the early part's gain per band (an amplitude) for s_reflectionEarlyTone
// (the high band's energy factor) and s_reflectionEarlyLevel (dB), #275
void SP_EarlyGains( float tone, float levelDb, float gain[SND_BANDS] );
void SP_TailsRetune( void );
void SP_ReflDecodeShutdown( void );
// images: with the image sources' taps of the block (sp_imageEarly), when they go there
void SP_ReflectionsOut( spReflDecode_t *d, vec3_t axis[3], float *l, float *r, qboolean images );
// the same in d's block, with the settings given (the lane's, #14)
void SP_ReflectionsOutN( spReflDecode_t *d, vec3_t axis[3], float *l, float *r, qboolean images, qboolean hrtf, qboolean magls );
// with the lane, the render block's Steam Audio paths added into l and r
void SP_PathsOut( spReflDecode_t *d, vec3_t axis[3], float *l, float *r );
float SP_Width( float radius, float dist );
void SP_Spatialize( spSpatial_t *sp, const spListener_t *listener, const vec3_t origin, float masterVol, float radius,
	qboolean headLocked, const spOccl_t *occl );
void *SP_NewVoice( srBus_t *bus );
srBus_t *SP_NewBus( void );
void SP_FreeBus( srBus_t **bus );
void SP_MixBus( srBus_t *bus, float *out );
void SP_MixSpread( sprBus_t *spread, float *out );
void SP_FreeVoice( void **voice );
void SP_ClearVoice( void *voice );
int SP_Read( const spSfx_t *sfx, double *phase, double rate, qboolean loop, float *left, float *right );
int SP_MixVoice( const spSfx_t *sfx, double *phase, double rate, qboolean loop, spSpatial_t *sp, sprBus_t *spread, float *out );
void SP_LimiterReset( void );
extern int			sp_clickLeft;		// frames of s_latencyClick's click still to play; 0: none
int SP_ClickFrames( void );
extern const spSnapshot_t	*sp_snapFront;
extern int			sp_snapTime;
void SP_Drain( void );
void SP_RenderRestart( int t );
void SP_PublishStats( void );
void SP_Render( float *out, int frames );

// =======================================================================
// snd_sp_drive.c (the drive)
// =======================================================================

extern int			sp_soundtime;
extern int			sp_cursor;
extern int			sp_clearedTo;
extern int			sp_dmaBuffers;
extern int			sp_oldSamplePos;
extern qboolean		sp_clockValid;
extern int			sp_clearRingDone;
extern spLeadStats_t	sp_lead;
extern sndThread_t	sp_thread;
void SP_DriveClearRing( void );
void SP_WriteVideoFrame( void );
void SP_Pump( void );
void SP_MixerThread( void );
extern qboolean		sp_pullActive;
void SP_PullRender( byte *out, int frames );
void SP_PullStart( void );
void SP_PullStop( void );

#endif // SND_SP_MIXER_H
