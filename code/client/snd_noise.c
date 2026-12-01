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
 * snd_noise.c -- deterministic pink noise (see snd_noise.h)
 */

#include <string.h>
#include "snd_noise.h"


void SND_PinkNoiseInit( sndPinkNoise_t *pn, unsigned int seed ) {
	memset( pn, 0, sizeof( *pn ) );
	pn->seed = seed;
}


/*
================
SND_PinkNoiseFill

White noise from a 32-bit linear congruential generator, through Paul
Kellet's pink noise filter. The arithmetic and its order are those of the
original calibration loop in SPH_FrontResponse (now SR_FrontResponse): the calibration sets the
HRTF gain, so any change here changes every HRTF render and its golden.
================
*/
void SND_PinkNoiseFill( sndPinkNoise_t *pn, float *out, int frames ) {
	float *b = pn->b;
	int i;

	for ( i = 0; i < frames; i++ ) {
		float white;
		pn->seed = pn->seed * 1664525u + 1013904223u;
		white = ( (int)( pn->seed >> 8 ) - ( 1 << 23 ) ) / (float)( 1 << 23 );
		b[0] = 0.99886f * b[0] + white * 0.0555179f;
		b[1] = 0.99332f * b[1] + white * 0.0750759f;
		b[2] = 0.96900f * b[2] + white * 0.1538520f;
		b[3] = 0.86650f * b[3] + white * 0.3104856f;
		b[4] = 0.55000f * b[4] + white * 0.5329522f;
		b[5] = -0.7616f * b[5] - white * 0.0168980f;
		out[i] = ( b[0] + b[1] + b[2] + b[3] + b[4] + b[5] + b[6] + white * 0.5362f ) * 0.1f;
		b[6] = white * 0.115926f;
	}
}
