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
 * snd_air.h -- air absorption (#15): what the air takes off a sound's
 * highs over its distance, as two equal one-pole low-passes in series
 *
 * The loss is ISO 9613-1's at 20 degrees C and 50% relative humidity. In dB
 * it grows about as the square of the frequency above 2 kHz, and so does a
 * one-pole low-pass's well below its corner, so two of them follow it: their
 * corner is set so that together they lose ISO's loss at AIR_REF_HZ. At 48
 * kHz that is within 0.3 dB RMS of ISO from 200 Hz to 11 kHz (the retail
 * sounds' range) up to 42 m, 1,330 units, where the game's distance law
 * reaches silence; the most is 0.7 dB, at 42 m. A fourth band in occlusion's
 * filter (500 Hz, 2 kHz, 6 kHz), each band's gain fitted, does worse there:
 * 0.5 dB RMS and 2.2 dB at most. To 16 kHz the two are alike (0.8 and 1.1 dB
 * RMS at 42 m). tools/audio/air.py compares them.
 */
#ifndef SND_AIR_H
#define SND_AIR_H

#define AIR_REF_HZ			10000.0f	// the frequency the filters match ISO 9613-1 at
#define AIR_REF_DB_PER_M	0.158839f	// ISO 9613-1 at AIR_REF_HZ, 20 degrees C, 50% RH, 101.325 kPa

// the pole p of each one-pole (y = (1 - p) x + p y[-1]) for a sound metres
// away, at rate Hz; 0 for none, so a cleared voice has none
float	AIR_Pole( float metres, float rate );
// n samples of x in place through the two filters, their pole moving from
// p0 to p1 over them; state: the two filters' outputs, set to x[0] first
// when settle is set (a voice starting afresh, without a click)
void	AIR_Process( float state[2], int settle, float p0, float p1, float *x, int n );

#endif
