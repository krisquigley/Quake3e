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
 * snd_sp_lane.h -- the reflection lane (#14): Steam Audio's reflections off
 * the device callback, in blocks of their own (render side)
 */
#ifndef SND_SP_LANE_H
#define SND_SP_LANE_H

#include "snd_sp_mixer.h"

#define SP_LANE_MAX_BLOCK	512		// s_reflectionBlock: 256 or 512

typedef struct spLane_s spLane_t;

// what the lane needs of a block besides the slots' sends: the render
// side's state as of the block's end
typedef struct {
	vec3_t		origin;				// the listener's
	vec3_t		axis[3];
	vec3_t		origins[SP_REFL_SLOTS];	// the slots' places
	qboolean	active[SP_REFL_SLOTS];	// the slots in use
	int			bounces, intervalMs;	// SPH_ReflectionsSetLive
	int			imageMode;			// SPH_ReflectionsSetImageSources
	qboolean	hrtf, magls;		// sp_rs.hrtf, sp_rs.reflMagLS
} spLaneState_t;

// block: the lane's (s_reflectionBlock); render: the render block, which
// divides it; delay: frames from a send to its reflections' first sample
spLane_t	*SP_LaneCreate( int block, int render, int delay );
void		SP_LaneFree( spLane_t **lane );
// the lane's thread: with pull rendering the main mix's lane runs on one
// (game side, render side idle); otherwise each block is processed on the
// render side as it completes, so captures and tests sound as live play does
void		SP_LaneThread( spLane_t *lane, qboolean run );

// render side, each render block: SP_LaneSend for each slot in use (mono
// NULL with no input), SP_LaneReset for a slot at a new place, then
// SP_LaneEnd, then SP_LaneOut for the block's reflections
void		SP_LaneSend( spLane_t *lane, int slot, const float *mono );
void		SP_LaneReset( spLane_t *lane, int slot, int gen );
void		SP_LaneEnd( spLane_t *lane, const spLaneState_t *state );
void		SP_LaneOut( spLane_t *lane, float *l, float *r );
// the slot's reflections have rung out since its last send (SPH_ReflectionsProcess)
qboolean	SP_LaneQuiet( spLane_t *lane, int slot );

int			SP_LaneDelay( const spLane_t *lane );

// the lane's own timing since the last SP_LaneRestart, read only: for
// s_info's lines (SP_LaneDescribe) and s_spatialProfile's (#148)
typedef struct {
	int			block;				// frames in a lane block
	double		blockUs;			// its duration
	qboolean	threaded;			// on a thread of its own; else processed on the render side
	qboolean	raised;				// that thread at a raised priority (Snd_ThreadRaise)
	int			blocks;				// processed since the restart
	double		meanUs;				// their mean processing time
	int			maxUs;				// the longest
	int			underruns, drops;	// since the lane started
} spLaneStats_t;
void		SP_LaneStats( spLane_t *lane, spLaneStats_t *out );
void		SP_LaneDescribe( spLane_t *lane );		// s_info
void		SP_LaneRestart( spLane_t *lane );		// s_info, after every reader: a new "since the last s_info"

extern spLane_t	*sp_lane;		// the main mix's, with Steam Audio's reflections and s_reflectionBlock

#endif
