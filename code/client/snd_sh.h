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
 * snd_sh.h -- real spherical harmonics for the engine's Ambisonics
 *
 * The convention of tools/audio/sh.py and of the decoders in the HRTF
 * tables file: ACN channel order, N3D normalisation, no Condon-Shortley
 * phase, in the listener's frame (x forward, y left, z up). Channel
 * k = n^2 + n + m holds degree n and order m. A plane wave from direction d
 * is the signal times Y(d), so W (k = 0) carries it at gain 1.
 */

#ifndef SND_SH_H
#define SND_SH_H

#define SND_SH_MAX_ORDER	5
#define SND_SH_CHANNELS( order )	( ( ( order ) + 1 ) * ( ( order ) + 1 ) )

// Y up to order (at most SND_SH_MAX_ORDER) at direction dir, which need not
// be unit length: SND_SH_CHANNELS( order ) values into y
void SND_RealSH( int order, const float *dir, float *y );

// The gain of each degree n = 0..order for a source that fills a spherical
// cap of half-angle width round its direction (#88): the mean of P_n(cos)
// over the cap (Funk-Hecke), (P_(n-1)(cos w) - P_(n+1)(cos w)) / ((2n + 1)
// (1 - cos w)). All 1 at width 0; only degree 0 is left at width M_PI.
// g[1] = (1 + cos w) / 2 is the length of the cap's mean direction.
// order + 1 values into g.
void SND_CapGains( int order, float width, float *g );

#endif
