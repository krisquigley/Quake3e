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
 * snd_air.c -- air absorption (#15); see snd_air.h
 */

#include "../qcommon/q_shared.h"
#include "snd_air.h"


/*
Each one-pole loses half of the loss at AIR_REF_HZ, so its power gain there
is g = 10^(-loss / 20). Its |H|^2 = (1 - p)^2 / (1 - 2 p cos w + p^2), which
gives (1 - g) p^2 - 2 (1 - g cos w) p + (1 - g) = 0. Its roots' product is
1: the pole is the one below 1.
*/
float AIR_Pole( float metres, float rate ) {
	const double loss = AIR_REF_DB_PER_M * (double)metres;
	const double g = pow( 10.0, -loss / 20.0 );
	const double cw = cos( 2.0 * M_PI * AIR_REF_HZ / rate );
	const double a = 1.0 - g, b = 1.0 - g * cw;
	if ( metres <= 0.0f || a < 1e-9 )
		return 0.0f;
	return (float)( ( b - sqrt( b * b - a * a ) ) / a );
}


void AIR_Process( float state[2], int settle, float p0, float p1, float *x, int n ) {
	const float dp = ( p1 - p0 ) / n;
	float s0, s1;
	int i;

	if ( settle )
		state[0] = state[1] = x[0];
	s0 = state[0];
	s1 = state[1];
	for ( i = 0; i < n; i++ ) {
		const float c = 1.0f - ( p0 + dp * ( i + 1 ) );
		s0 += c * ( x[i] - s0 );
		s1 += c * ( s0 - s1 );
		x[i] = s1;
	}
	state[0] = s0;
	state[1] = s1;
}
