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
 * snd_spread.h -- the diffuse share of wide sources (#88)
 *
 * A source of half-angle w (srPose_t.width) plays as two shares that keep
 * its energy. Below SPR_CROSSOVER_HZ all of it goes through the HRTF
 * renderer: at those frequencies a velvet-noise decorrelator acts as a few
 * random-sign taps, so a diffuse share would add to the direct one or cancel
 * it, and the two ears hear a diffuse field coherently there anyway. Above
 * the crossover, the share r = (1 + cos w) / 2 of the amplitude, the length
 * of the cap's mean direction (SND_CapGains), goes through the renderer, and
 * the share sqrt(1 - r^2) goes into a spread bus. The renderer plays the
 * direct share as a point source at the source's direction, whichever
 * renderer it is: hoa5's cap weights would take treble out of it (with
 * degree 0 alone, at 180 degrees, DEC5 of SADIE II D1 plays the 2 kHz
 * octave 10 dB below a point source of the same pink-noise power).
 *
 * The crossover is a third-order Butterworth lowpass and highpass (bilinear
 * transform). Their powers sum to 1 at every frequency and they are in
 * quadrature, so the split keeps the power; each falls 18 dB per octave
 * past the crossover, so little of the sound below it reaches the
 * decorrelators. With a first-order pair (6 dB per octave) what leaked
 * through moved a wide source's level by up to 0.35 dB, depending on the
 * decorrelators' random signs. The two bands sum to an allpass, not to the
 * input, so a voice that turns wide or narrow crossfades between the input
 * and the split over one block; a narrow voice skips the crossover.
 *
 * The bus has SPR_DIRS fixed directions in the listener's frame. A voice's
 * share goes to the directions inside its cap, and to those within one
 * taper past the cap's edge, so a moving source pans between them without
 * steps. Once per block each direction's signal goes through a velvet-noise
 * decorrelator of its own (Alary, Politis and Valimaki 2017), is encoded at
 * its direction at order 3, and the sum is decoded by the order-3 decoder of
 * the HRTF tables file (DEC3). The decorrelated directions add as powers:
 * the share fills the cap, and the two ears get less correlated signals as
 * the width grows, where the cap weights alone give them the same signal.
 *
 * Each mix that renders on its own (the main mix, each test) has its own
 * bus, as with the renderers' buses.
 */

#ifndef SND_SPREAD_H
#define SND_SPREAD_H

#include "snd_renderer.h"

typedef struct sprBus_s sprBus_t;

// the crossover's state
typedef struct {
	float		x1;					// the last input
	float		lp1, hp1;			// the first-order sections' last outputs
	float		lp2[2], hp2[2];		// the second-order sections' states
} sprCrossover_t;

// a voice's split; zero for a new sound
typedef struct {
	qboolean		wide;			// the last block was split
	qboolean		started;		// off has been set
	float			off;			// how far s_widthDiffuse 0 has faded the split out, 0 to 1
	float			splitWidth;		// at the end of the last block, the width the split worked at
	float			directWidth;	// and the width it gave the direct share (for the tests)
	sprCrossover_t	xo;
} sprVoice_t;

// loads the order-3 decoder from the tables file (s_hrtfData) and designs
// the decorrelators for rate; frameSize is the block of every call. qfalse,
// with a message, without tables.
qboolean	SPR_Init( int rate, int frameSize );
void		SPR_Shutdown( void );
const char	*SPR_Describe( void );

// a bus for one mix whose direct share plays through r. The diffuse share
// is scaled so that, averaged over directions and above the crossover, it
// plays as loud as r plays a point source: measured once per renderer, as
// the renderers and the order-3 decoder differ in how much louder a source
// ahead is than the average over directions. NULL without SPR_Init, or when
// r can't make voices.
sprBus_t	*SPR_CreateBus( const sndRenderer_t *r );
void		SPR_FreeBus( sprBus_t **bus );

// splits one block of a voice's mono, the pose moving from start to end:
// writes the direct share into direct (which may be mono) and the poses to
// render it at into directStart and directEnd (start and end, as point
// sources while s_widthDiffuse is on), and adds the diffuse share into the
// bus. With both widths 0,
// and the last block narrow too, it copies mono into direct, passes start
// and end on, and adds nothing. diffuse is s_widthDiffuse: switched off,
// the width passes from the split to the renderer over SPR_FADE (the split
// narrows as the direct share widens, with hoa5's cap weights), and the
// voice then plays whole at its own width; switched on, it passes back.
void		SPR_Split( sprBus_t *bus, sprVoice_t *v, qboolean diffuse, const float *mono, const srPose_t *start,
				const srPose_t *end, float *direct, srPose_t *directStart, srPose_t *directEnd );
// one block of the bus's sound, after the block's SPR_Split calls; writes
// (does not add) outL and outR, and empties the bus for the next block
void		SPR_Mix( sprBus_t *bus, float *outL, float *outR );

// how r, with the spread bus when diffuse is qtrue, plays pink noise from
// sources of half-angle width: level, output RMS over input RMS for
// uncorrelated sources all over the sphere played together, and iacc, the
// interaural cross-correlation of one source straight ahead. qfalse if
// the voices or the bus can't be made.
qboolean	SPR_WidthResponse( const sndRenderer_t *r, int rate, int frameSize, float width, qboolean diffuse, float *level, float *iacc );

#endif
