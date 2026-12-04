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
 * snd_ambisonics.h -- the engine's Ambisonics: binaural decoders, buses
 * and rotations, in the convention of snd_sh.h (ACN, N3D, listener frame
 * x forward, y left, z up)
 *
 * Used by the order-5 renderer of direct sounds (snd_hoa.c, #10) and by the
 * decode of the reflections (snd_spatial.c, #11).
 */

#ifndef SND_AMBISONICS_H
#define SND_AMBISONICS_H

#include "snd_sh.h"

#define AMB_MAX_CHANNELS	SND_SH_CHANNELS( SND_SH_MAX_ORDER )

// a binaural decoder from the HRTF tables file (DEC1, DEC3 or DEC5, and DLAT)
typedef struct {
	int		order, channels, taps;
	int		latency;		// samples the decoder adds (DLAT)
	float	*h;				// [channels][2][taps]
	struct ambSpectra_s	*spectra;	// the filters' spectra for each partition its buses' FFT decode uses
} ambDecoder_t;

// reads the decoder of this order from the tables file at path, whose rate
// must be rate. Returns an error message, or NULL.
const char	*AMB_LoadDecoder( ambDecoder_t *d, const char *path, int rate, int order );
void		AMB_FreeDecoder( ambDecoder_t *d );
// the decoder's output RMS over its input RMS for pink noise from straight
// ahead, both ears averaged, as SR_FrontResponse measures a renderer
float		AMB_FrontResponse( ambDecoder_t *d, int block );

// the channel signals in front of a decoder, a block at a time, with the
// history its filters need
typedef struct ambBus_s ambBus_t;

// The decode convolves each channel with each ear's filter, either by the
// direct-form FIR or by uniformly partitioned FFT convolution, in partitions
// no longer than the block so it adds no delay. AMB_Partition chooses, for
// every bus: the partition in frames, or 0 for the direct FIR.
int			AMB_Partition( int taps, int channels, int block );
// a bus for blocks of block frames (a multiple of SND_FIR_CHUNK), NULL on
// failure. The first bus of a decoder at a partition computes the filters'
// spectra for it, so make buses at init or level load, not while mixing
ambBus_t	*AMB_CreateBus( ambDecoder_t *d, int block );
// as AMB_CreateBus with the partition given (0: the direct FIR), for tests
ambBus_t	*AMB_CreateBusPartitioned( ambDecoder_t *d, int block, int partition );
void		AMB_FreeBus( ambBus_t **bus );
// this block's samples of channel c, to add into
float		*AMB_BusInput( ambBus_t *bus, int c );
// writes one block of the decoder's output, then empties the bus for the
// next block; with nothing added since its filters stopped ringing, writes
// silence without filtering. An ear given NULL isn't decoded (a bus for one
// ear: hoa5's near voices, #13)
void		AMB_Decode( ambBus_t *bus, float *outL, float *outR );

// rotations of the spherical harmonics up to one order: R with
// Y( m d ) = R Y( d ) for every direction d, from m's action on fixed
// sample directions (exact, as each degree rotates within itself)
typedef struct {
	int		order, channels, points;
	float	dirs[2 * AMB_MAX_CHANNELS][3];
	double	pinv[2 * AMB_MAX_CHANNELS][AMB_MAX_CHANNELS];	// [points][channels]
} ambRotator_t;

void		AMB_InitRotator( ambRotator_t *r, int order );
// R, channels x channels row-major, for the 3 x 3 rotation m (row i: the
// new frame's axis i in the old frame's coordinates)
void		AMB_Rotation( const ambRotator_t *r, const float m[3][3], float *R );
// out[c][i] = sum over k of R(i)[c][k] in[k][i], with R(i) moving linearly
// from R0 to R1 and reaching R1 at the last of the n samples
void		AMB_Rotate( int channels, const float *R0, const float *R1, const float *const *in, float *const *out, int n );

#endif
