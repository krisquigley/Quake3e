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
 * snd_fir.c -- direct-form FIR (see snd_fir.h)
 */

#include "snd_fir.h"


void SND_FIR( const float *__restrict h, int taps, const float *x, float *__restrict y, int n ) {
	int c, i, k;
	for ( c = 0; c < n; c += SND_FIR_CHUNK ) {
		float acc[SND_FIR_CHUNK];
		for ( i = 0; i < SND_FIR_CHUNK; i++ )
			acc[i] = 0.0f;
		for ( k = 0; k < taps; k++ ) {
			const float hk = h[k];
			const float *xk = x + c - k;
			for ( i = 0; i < SND_FIR_CHUNK; i++ )
				acc[i] += hk * xk[i];
		}
		for ( i = 0; i < SND_FIR_CHUNK; i++ )
			y[c + i] = acc[i];
	}
}
