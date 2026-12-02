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
 * snd_reverb.h -- the late tail of the reverberation, with no Steam Audio
 * (#17, option B): a feedback delay network (Jot and Chaigne 1991) whose
 * decay in each band is set by a filter in each of its lines (Jot 1992)
 *
 * The tail takes a mono send and gives an isotropic order-1 Ambisonics
 * field: W, X, Y and Z in the convention of snd_sh.h (ACN, N3D), of equal
 * power and uncorrelated, as a diffuse field's are. The order-1 MagLS
 * decoder (snd_ambisonics.h) takes it to the ears, and its diffuse-field
 * constraint gives them the HRTF's diffuse-field coherence. A diffuse field
 * is the same in every frame, so the tail needs no rotation.
 *
 * Its decay times and levels come from the room (snd_room.h) or, later,
 * from #17's tracer.
 */

#ifndef SND_REVERB_H
#define SND_REVERB_H

#include "../qcommon/q_shared.h"
#include "snd_acoustics.h"

#define RVB_OUTPUTS		4			// W, X, Y, Z
#define RVB_MIN_DECAY	0.05f		// s
#define RVB_MAX_DECAY	10.0f

typedef struct {
	float	decay[SND_BANDS];		// s to fall by 60 dB, kept within RVB_MIN_DECAY and RVB_MAX_DECAY
	float	level[SND_BANDS];		// each output's mean square over the input's, once steady; 0: none
} rvbParams_t;

// a tail's calls all come from one thread (the mixer's)
typedef struct rvbTail_s rvbTail_t;

rvbTail_t	*RVB_Create( float rate );				// NULL on failure
void		RVB_Free( rvbTail_t **tail );
// the parameters from now on, reached over RVB_GLIDE_TIME; at once when
// the tail is silent
void		RVB_Set( rvbTail_t *tail, const rvbParams_t *p );
// silences the tail
void		RVB_Reset( rvbTail_t *tail );
// one block of n samples of the send (NULL: silence); adds the field to
// out[RVB_OUTPUTS][n]
void		RVB_Process( rvbTail_t *tail, const float *in, int n, float *const *out );
// qfalse once the tail has died away with no send since: until the next
// send, Process adds nothing and may be skipped
qboolean	RVB_Ringing( const rvbTail_t *tail );

#endif
