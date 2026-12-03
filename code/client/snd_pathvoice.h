/*
===========================================================================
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
 * snd_pathvoice.h -- the engine's paths (snd_pathing.h) played through the
 * active HRTF renderer (snd_renderer.h), #87
 *
 * One pthVoices_t plays the paths of one sound position: each path through
 * a voice of its own, filtered per band by the path's gains and heard from
 * its arrival direction. A new set of paths goes to the voices already
 * playing a direction within PTH_MATCH_ANGLE, so a path keeps its voice;
 * voices left without a path fade out.
 */

#ifndef SND_PATHVOICE_H
#define SND_PATHVOICE_H

#include "snd_pathing.h"
#include "snd_renderer.h"

typedef struct {
	qboolean	live;					// has a path
	vec3_t		target;					// the path's arrival, world frame
	float		targetGain[PTH_BANDS];
	vec3_t		dir;					// the arrival heard, gliding to target, world frame
	vec3_t		heard;					// dir in the listener's frame at the end of the last block
	float		gain[PTH_BANDS];		// at the end of the last block
	qboolean	playing;				// gains above 0, or a block of tail to go
	int			tail;
	void		*voice;					// of the renderer; NULL: panned
} pthVoice_t;

typedef struct {
	const sndRenderer_t	*renderer;		// NULL: stereo panning
	srBus_t				*bus;			// the renderer's bus for this mix, if it has buses
	pthSplit_t			split;
	float				rate;
	pthVoice_t			v[PTH_MAX_PATHS];
} pthVoices_t;

// renderer may be NULL (panned); bus is the mix's bus for renderers with buses
void	PTHV_Init( pthVoices_t *pv, const sndRenderer_t *renderer, srBus_t *bus, float rate );
// the renderer's voices for every path, made up front so that nothing is
// allocated while mixing: call it on the game side with the render side
// stopped (see the thread roles in snd_steamaudio.c); a voice that fails is
// panned
void	PTHV_CreateVoices( pthVoices_t *pv );
void	PTHV_Free( pthVoices_t *pv );
// the paths to play from now on (n may be 0: everything fades out); never
// allocates

void	PTHV_SetPaths( pthVoices_t *pv, const pthPath_t *paths, int n );
// one block of n samples of the paths' input (NULL: silence) through the
// paths, from the listener of axis (forward, left, up); adds to outL and outR
void	PTHV_Render( pthVoices_t *pv, const float *mono, vec3_t axis[3], int n, float *outL, float *outR );
// any path playing or still fading
qboolean PTHV_Playing( const pthVoices_t *pv );

#endif
