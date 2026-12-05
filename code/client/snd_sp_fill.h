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
 * snd_sp_fill.h -- the diffuse early fill (#212): the energy of the first
 * s_reflectionEarlyTime that the image sources' specular paths leave out,
 * from the tracer's energy fields (#188), played over the engine's tail
 * (see snd_sp_fill.c)
 */
#ifndef SND_SP_FILL_H
#define SND_SP_FILL_H

#include "snd_sp_mixer.h"

#define SP_FILL_MAX_WINDOW	0.2f		// s: the longest early part it fills
#define SP_FILL_MAX_BINS	20			// its 10 ms bins

#define SP_FILL_SH3			16			// order 3's terms (#344)

// a place's field as the fill takes it: the energy per band in 10 ms bins
// and, traced with a direction (s_reflectionFillDirection, #253), the
// energy's mean direction there in world axes, of length 0 (from all round)
// to 1 (all from one way); at order 3 (s_reflectionFillDirection 2, #344)
// also the field's order-3 terms there, the tracer's (orthonormal, ACN,
// world axes)
typedef struct {
	int			bins;
	qboolean	directed;			// dir is set
	qboolean	order3;				// sh3 is set
	float		energy[SND_BANDS][SP_FILL_MAX_BINS];
	float		dir[SND_BANDS][SP_FILL_MAX_BINS][3];
	float		sh3[SND_BANDS][SP_FILL_MAX_BINS][SP_FILL_SH3];
} spFillField_t;

// game side
qboolean	SP_FillInit( int rate, float window );		// before the render side runs; window: s_reflectionEarlyTime
void		SP_FillShutdown( void );
qboolean	SP_FillActive( void );
void		SP_FillSetLevel( const spGeometry_t *geom );	// the tracer's scene, built here; NULL: no level
// the traces' settings (their interval is sp_rs.reflInterval); direction
// (s_reflectionFillDirection): 0 from all round, 1 trace the fields'
// direction too and lean the taps toward it (#253), 2 trace them at order 3
// and send each tap from a direction chosen from that (#344, herded since #363)
void		SP_FillSetSettings( int rays, int bounces, int specularFrom, int direction );
void		SP_FillUpdate( void );		// each frame: without the sound worker, the traces asked for run here (#253)
void		SP_FillSetCapture( qboolean capture );		// video capture: the traces run on the game side (#347)
void		SP_FillDescribe( const spStats_t *st );
// s_reflectionTest: the fill's field at one place, traced now on this thread
// with the live settings, the movers placed by poses (NULL: none); qfalse with no level
qboolean	SP_FillTestField( const char *map, const vec3_t listener, const vec3_t source, const spPoseSet_t *poses,
				spFillField_t *field );

// render side
// every slot, every block, before SP_FillMix: its send (NULL: none)
void		SP_FillSend( int slot, qboolean used, const float *in );
// the slot's send delayed for the tail (SP_FillTailDelay), NULL while that is silent; the send itself when the fill is off
const float	*SP_FillTailIn( int slot, const float *in );
// the fill of every slot into the tail's field (W, Y, Z, X), then on to the next block
void		SP_FillMix( float *const *field );
// at order 3 (#344), the fill of every slot into an Ambisonic bus instead,
// its first SP_FILL_SH3 channels (ACN, N3D) times gain: in the listener's
// frame of axis, or with axis NULL in world axes. The slots' sends of the
// block first (SP_FillSend), and SP_FillAdvance once the tails have read them
void		SP_FillMixBus( float *const *bus, float gain, vec3_t axis[3] );
void		SP_FillAdvance( void );
void		SP_FillIdle( void );				// the fill is off this block
// whether a slot's tail still has delayed send to come
qboolean	SP_FillTailPending( int slot );
// s_reflectionTest: a slot's field at once, no glide
void		SP_FillTestSet( int slot, const spFillField_t *field );
// the tail's energy factor for its decay of decay seconds, as it starts SP_FillTailDelay later (1 when the fill is off)
float		SP_FillTailLevel( float decay );
float		SP_FillTailDelay( void );		// s

#endif
