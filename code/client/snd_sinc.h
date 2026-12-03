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
 * snd_sinc.h -- Kaiser-windowed sinc kernels at fractional positions
 *
 * One implementation for the spatial mixer's resampler (snd_spatial.c), and
 * one fractional-delay kernel for the binaural renderer's delay lines
 * (snd_binaural.c), the spatial mixer's one-shot Doppler (snd_sp_mixer.c)
 * and the taps of the image sources (snd_sp_image.c, #16).
 */

#ifndef SND_SINC_H
#define SND_SINC_H

#include "../qcommon/q_shared.h"

// the fractional-delay kernel: taps each side, fractional positions, its
// cutoff relative to Nyquist (22.6 kHz at 48 kHz), its Kaiser window
#define SND_FD_HALF		8
#define SND_FD_PHASES	1024
#define SND_FD_CUTOFF	0.94
#define SND_FD_BETA		8.0

// its table, [SND_FD_PHASES][2 * SND_FD_HALF] as SND_SincTable fills it;
// made on the first call, so call it at init, not on the audio callback
const float *SND_FracDelayKernel( void );

/*
Fills table[phases][2 * half]: row p is the kernel for an output at
fractional position p / phases past input sample centre, and tap j weights
input sample centre - half + 1 + j. cutoff is relative to the input Nyquist
frequency (1 = Nyquist); beta shapes the Kaiser window. Each row is
normalised to a DC gain of 1.
*/
void SND_SincTable( float *table, int phases, int half, double cutoff, double beta );

/*
Writes n samples of in (in[0] is the block's first sample; negative indices
are history) delayed by half plus a delay that moves from d0 to d1 over the
block, reaching d1 at the last sample; table is SND_SincTable's of phases
and half, such as SND_FracDelayKernel with SND_FD_PHASES and SND_FD_HALF
(Laakso et al. 1996).
*/
void SND_DelayRead( const float *table, int phases, int half, const float *in, float d0, float d1, int n, float *out );

/*
The row of table (SND_SincTable's of phases and half) for an output at
position pos of the input, an index with a fraction, and in *centre the
input sample the row counts from: pos's whole part, or the next sample when
the fraction rounds up to a whole row. Tap j then weights input sample
*centre - half + 1 + j.
*/
static ID_INLINE const float *SND_KernelRow( const float *table, int phases, int half, double pos, int *centre ) {
	int c = (int)floor( pos );
	int ph = (int)( ( pos - c ) * phases + 0.5 );
	if ( ph >= phases ) {
		ph -= phases;
		c++;
	}
	*centre = c;
	return table + ph * 2 * half;
}

#endif
