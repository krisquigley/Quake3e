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
 * snd_nearfield.h -- near-field shelves (#13): what a source closer than the
 * HRTF set's measurement distance does to each ear, as one first-order
 * shelf per ear on the set's far-field HRIR.
 *
 * The shelves come from the tables (s_hrtfData; chunks NFRD, NFTH, NFLD,
 * written by tools/audio/hrtf_cook.py with nearfield.py): a rigid sphere's
 * ratio near over far for each ear (Duda and Martens 1998; Kan, Jin and van
 * Schaik 2009), fitted per distance and per angle from the ear's axis.
 * Against a measured KU100 near-field set it brings the interaural level
 * difference at 0.25 m within 2.9 dB RMS, from 7.2 dB with the far-field HRIR
 * alone (tools/audio/README.md). A renderer loads the shelves with its
 * tables (NF_Load), and per block designs each ear's filter for the voice's
 * pose and runs it on that ear's signal (NF_Begin, NF_Process). s_nearField
 * 0 gives every pose a distance of 0, which needs no filter.
 */
#ifndef SND_NEARFIELD_H
#define SND_NEARFIELD_H

#include "../qcommon/q_shared.h"
#include "snd_hrtfdata.h"

typedef struct {
	int		distances, angles;
	float	*distance;		// m from the head's centre, ascending; the last is the set's own
	float	*angle;			// degrees from the ear's axis, 0 to 180, evenly spaced
	float	*shelf;			// [distance][angle][3]: gain at low frequencies (dB), at high (dB), corner (Hz)
	float	rate;
} nfTable_t;

// one ear's filter: y = b0 x + b1 x[-1] - a1 y[-1]
typedef struct {
	float	b0, b1, a1;		// the coefficients the last block ended with
	float	x1, y1;
	qboolean	primed;		// coefficients set: a first block starts at its own
} nfEar_t;

// a voice's two ears (left, right)
typedef struct {
	nfEar_t		ear[2];
	qboolean	on;			// the last block's end needed filtering
	qboolean	started;	// a block has played since the voice was cleared
} nfVoice_t;

// reads the shelves of the tables file at path, for rate; NULL, or why it
// can't (the tables have none: cooked before #13)
const char	*NF_Load( nfTable_t *t, const char *path, int rate );
void		NF_Free( nfTable_t *t );
// the set's measurement distance (m): sources at or past it need no shelves
float		NF_Reach( const nfTable_t *t );
// the most a shelf may raise an ear, dB (s_nearFieldMaxBoost); for every
// table. The render side sets it with its settings, before any NF_Design
void		NF_SetMaxBoost( float db );
// each ear's coefficients (b0, b1, a1; left then right) for a source at
// distance metres from the head's centre along dir (unit; forward, left,
// up); none (b0 1, the rest 0) for a distance of 0 or past NF_Reach
void		NF_Design( const nfTable_t *t, const vec3_t dir, float distance, float coef[2][3] );
// the voice's coefficients for this block (NF_Design); qtrue when it needs
// NF_Process this block: its shelves aren't flat, or its filters glide back
// to flat. A voice that played flat and starts to need them glides in from
// flat; one that needs them from its first block starts with them.
qboolean	NF_Begin( const nfTable_t *t, nfVoice_t *v, const vec3_t dir, float distance, float coef[2][3] );
// one ear's n samples in place, its coefficients moving from the last
// block's to coef over them
void		NF_Process( nfEar_t *e, const float coef[3], float *x, int n );
// a voice starting afresh
void		NF_Reset( nfEar_t *e );

#endif
