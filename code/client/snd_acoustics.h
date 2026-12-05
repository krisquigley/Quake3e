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
 * snd_acoustics.h -- the constants of the engine's acoustics, shared by
 * every part that models sound in the level: its scale, the speed of sound
 * and the frequency bands that surfaces, paths and the late tail are given in
 *
 * The bands and the speed of sound are Steam Audio's (its materials and
 * PropagationMedium::kSpeedOfSound, v4.8.1), so the engine's results could
 * be compared with its, until it was removed (#340).
 */

#ifndef SND_ACOUSTICS_H
#define SND_ACOUSTICS_H

#define SND_UNITS_PER_METRE		32.0f		// a player (56 units) is about 1.75 m, as Steam Audio is given positions
#define SND_SPEED_OF_SOUND		340.0f		// m/s

// three bands: below SND_XOVER_LOW, between, and above SND_XOVER_HIGH
#define SND_BANDS				3
#define SND_XOVER_LOW			800.0f		// Hz
#define SND_XOVER_HIGH			8000.0f

#endif
