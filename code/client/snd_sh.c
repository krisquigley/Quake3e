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
 * snd_sh.c -- real spherical harmonics (see snd_sh.h)
 *
 * With z = sin(elevation) and x + iy = cos(elevation) e^(i azimuth),
 *
 *   Y_nm = N_nm Q_n^|m|(z) * (Re (x + iy)^m for m > 0, 1 for m = 0, Im (x + iy)^|m| for m < 0)
 *   N_nm = sqrt((2n + 1) (2 - [m == 0]) (n - |m|)! / (n + |m|)!)
 *
 * where Q_n^m(z) (1 - z^2)^(m/2) is the associated Legendre function
 * without the Condon-Shortley phase, so no trigonometry is needed:
 *
 *   Q_m^m = (2m - 1)!!,  Q_(m+1)^m = (2m + 1) z Q_m^m,
 *   Q_n^m = ((2n - 1) z Q_(n-1)^m - (n + m - 1) Q_(n-2)^m) / (n - m).
 */

#include <math.h>
#include "snd_sh.h"


void SND_CapGains( int order, float width, float *g ) {
	const double c = cos( width ), oneMinusC = 1.0 - c;
	double p[SND_SH_MAX_ORDER + 2];
	int n;

	g[0] = 1.0f;
	if ( oneMinusC < 1e-9 ) {
		for ( n = 1; n <= order; n++ )
			g[n] = 1.0f;
		return;
	}
	// Legendre polynomials P_0 .. P_(order + 1) at c
	p[0] = 1.0;
	p[1] = c;
	for ( n = 1; n <= order; n++ )
		p[n + 1] = ( ( 2 * n + 1 ) * c * p[n] - n * p[n - 1] ) / ( n + 1 );
	for ( n = 1; n <= order; n++ )
		g[n] = (float)( ( p[n - 1] - p[n + 1] ) / ( ( 2 * n + 1 ) * oneMinusC ) );
}


void SND_RealSH( int order, const float *dir, float *y ) {
	static const double fact[2 * SND_SH_MAX_ORDER + 1] = {
		1, 1, 2, 6, 24, 120, 720, 5040, 40320, 362880, 3628800
	};
	double q[SND_SH_MAX_ORDER + 1][SND_SH_MAX_ORDER + 1];
	double re[SND_SH_MAX_ORDER + 1], im[SND_SH_MAX_ORDER + 1];
	double x = dir[0], yy = dir[1], z = dir[2];
	const double len = sqrt( x * x + yy * yy + z * z );
	int n, m;

	if ( order > SND_SH_MAX_ORDER )
		order = SND_SH_MAX_ORDER;
	if ( len > 0.0 ) {
		x /= len;
		yy /= len;
		z /= len;
	} else {
		x = 1.0;
		yy = z = 0.0;
	}

	re[0] = 1.0;
	im[0] = 0.0;
	for ( m = 1; m <= order; m++ ) {
		re[m] = re[m - 1] * x - im[m - 1] * yy;
		im[m] = re[m - 1] * yy + im[m - 1] * x;
	}

	for ( m = 0; m <= order; m++ ) {
		q[m][m] = m ? q[m - 1][m - 1] * ( 2 * m - 1 ) : 1.0;
		if ( m + 1 <= order )
			q[m + 1][m] = ( 2 * m + 1 ) * z * q[m][m];
		for ( n = m + 2; n <= order; n++ )
			q[n][m] = ( ( 2 * n - 1 ) * z * q[n - 1][m] - ( n + m - 1 ) * q[n - 2][m] ) / ( n - m );
	}

	for ( n = 0; n <= order; n++ ) {
		for ( m = -n; m <= n; m++ ) {
			const int a = m < 0 ? -m : m;
			const double norm = sqrt( ( 2 * n + 1 ) * ( m ? 2.0 : 1.0 ) * fact[n - a] / fact[n + a] );
			const double azimuthal = m > 0 ? re[a] : ( m < 0 ? im[a] : 1.0 );
			y[n * n + n + m] = (float)( norm * q[n][a] * azimuthal );
		}
	}
}
