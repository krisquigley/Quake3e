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
 * snd_noise.h -- deterministic pink noise for calibration and test signals
 *
 * One generator for the HRTF loudness calibration (SPH_FrontResponse) and
 * the motion test (s_spatialSweepTest), so both measure with the same
 * signal. The same seed gives the same samples on every run.
 */

#ifndef SND_NOISE_H
#define SND_NOISE_H

typedef struct {
	unsigned int	seed;		// linear congruential generator state
	float			b[7];		// filter states
} sndPinkNoise_t;

void	SND_PinkNoiseInit( sndPinkNoise_t *pn, unsigned int seed );
void	SND_PinkNoiseFill( sndPinkNoise_t *pn, float *out, int frames );

#endif
