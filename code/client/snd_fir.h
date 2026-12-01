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
 * snd_fir.h -- the direct-form FIR of the engine's binaural renderers
 * (snd_binaural.c, snd_hoa.c)
 *
 * The inner loop runs over SND_FIR_CHUNK frames with the taps outside, so
 * each output sums in a fixed order and GCC, Clang and MSVC vectorise it
 * without reordering floating-point additions.
 */

#ifndef SND_FIR_H
#define SND_FIR_H

#define SND_FIR_CHUNK	64		// frames per inner loop; n is a multiple

/*
y[i] = sum over k of h[k] x[i - k], for i < n; x[-taps + 1] to x[-1] are
the history.
*/
void SND_FIR( const float *__restrict h, int taps, const float *x, float *__restrict y, int n );

#endif
