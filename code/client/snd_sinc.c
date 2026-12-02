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
 * snd_sinc.c -- Kaiser-windowed sinc kernels (see snd_sinc.h)
 */

#include "../qcommon/q_shared.h"	// M_PI as the resampler had it on every platform
#include "snd_sinc.h"


static double SND_BesselI0( double x ) {
	double sum = 1.0, term = 1.0;
	int k;
	for ( k = 1; k < 32; k++ ) {
		term *= ( x / ( 2.0 * k ) ) * ( x / ( 2.0 * k ) );
		sum += term;
		if ( term < sum * 1e-12 )
			break;
	}
	return sum;
}


void SND_SincTable( float *table, int phases, int half, double cutoff, double beta ) {
	const double i0beta = SND_BesselI0( beta );
	const int taps = half * 2;
	int p, j;

	for ( p = 0; p < phases; p++ ) {
		float *row = table + p * taps;
		const double frac = (double)p / phases;
		double sum = 0.0;
		for ( j = 0; j < taps; j++ ) {
			// distance from the output position to input sample (centre - half + 1 + j)
			const double t = frac + ( half - 1 - j );
			const double r = t / half;
			double v = 0.0;
			if ( r > -1.0 && r < 1.0 ) {
				const double s = ( t == 0.0 ) ? 1.0 : sin( M_PI * cutoff * t ) / ( M_PI * cutoff * t );
				v = cutoff * s * SND_BesselI0( beta * sqrt( 1.0 - r * r ) ) / i0beta;
			}
			row[j] = (float)v;
			sum += v;
		}
		for ( j = 0; j < taps; j++ )
			row[j] = (float)( row[j] / sum );
	}
}


void SND_DelayRead( const float *table, int phases, int half, const float *in, float d0, float d1, int n, float *__restrict out ) {
	const int taps = half * 2;
	int i, j;

	if ( d0 == d1 ) {
		// one kernel for the block: taps outside, so the samples vectorise
		const double pos = -half - (double)d1;
		int c = (int)floor( pos );
		int ph = (int)( ( pos - c ) * phases + 0.5 );
		const float *k;
		if ( ph >= phases ) {
			ph -= phases;
			c++;
		}
		k = table + ph * taps;
		for ( i = 0; i < n; i++ )
			out[i] = 0.0f;
		for ( j = 0; j < taps; j++ ) {
			const float kj = k[j];
			const float *x = in + c - half + 1 + j;
			for ( i = 0; i < n; i++ )
				out[i] += kj * x[i];
		}
		return;
	}

	for ( i = 0; i < n; i++ ) {
		const float dl = d0 + ( d1 - d0 ) * (float)( i + 1 ) / n;
		const double pos = i - half - (double)dl;
		int c = (int)floor( pos );
		int ph = (int)( ( pos - c ) * phases + 0.5 );
		const float *k, *x;
		float acc = 0.0f;
		if ( ph >= phases ) {
			ph -= phases;
			c++;
		}
		k = table + ph * taps;
		x = in + c - half + 1 - i;
		for ( j = 0; j < taps; j++ )
			acc += k[j] * x[i + j];
		out[i] = acc;
	}
}


const float *SND_FracDelayKernel( void ) {
	static float table[SND_FD_PHASES * SND_FD_HALF * 2];
	static qboolean made;
	if ( !made ) {
		SND_SincTable( table, SND_FD_PHASES, SND_FD_HALF, SND_FD_CUTOFF, SND_FD_BETA );
		made = qtrue;
	}
	return table;
}
