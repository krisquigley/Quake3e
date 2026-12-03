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
 * snd_renderer.h -- binaural renderers of the spatial mixer's direct sound
 *
 * Each provider turns a voice's mono blocks into the two ears' blocks for a
 * pose (srPose_t) that moves from start to end over the block:
 * - steamaudio: Steam Audio's binaural effect (snd_steamaudio.c), loaded at
 *   runtime with the SOFA file of s_hrtfFile;
 * - voice: the engine's own (snd_binaural.c), from the tables that
 *   tools/audio/hrtf_cook.py writes (s_hrtfData);
 * - hoa5: the engine's order-5 Ambisonics renderer (snd_hoa.c), from the
 *   order-5 decoder in the same tables; it renders through a bus.
 * The mixer (snd_spatial.c) picks one with s_hrtfRenderer at sound start.
 * A new provider is added to the list in snd_renderer.c.
 *
 * A provider can sum its voices into a bus and render the bus once per
 * block (CreateBus not NULL). Every voice then belongs to the bus it was
 * created on, its Process adds to that bus and writes silence, and MixBus,
 * after the Process calls of a block, gives the sound of all of them. Each
 * mix that renders on its own (the main mix, each test command) has its
 * own bus. Providers without a bus leave the three bus functions NULL.
 */

#ifndef SND_RENDERER_H
#define SND_RENDERER_H

#include "../qcommon/q_shared.h"

// Where a voice's sound comes from at one instant, in the listener's frame.
// Each property of a voice that a renderer needs per block is a field here,
// so a new one (#13's distance) changes this struct and not every provider's
// Process.
// A provider's bus (CreateBus): opaque to everyone but the provider that
// makes it, which defines struct srBus_s privately in its own file (hoa5's in
// snd_hoa.c), so a caller that reaches into one is a compile error (#187).
typedef struct srBus_s srBus_t;

typedef struct {
	vec3_t	dir;		// unit vector to the source's centre (forward, left, up)
	float	width;		// half-angle of the cone the source fills, radians: 0 for
						// a point source, M_PI for one all round the listener (#88)
	float	distance;	// metres from the head's centre, for the near field (#13);
						// 0 for a source far enough not to need it, or unknown
} srPose_t;

typedef struct {
	const char	*name;			// the value of s_hrtfRenderer that picks it

	// qfalse, with a message, when the provider can't run; frameSize is
	// the block every Process and Tail call handles
	qboolean	(*Init)( int rate, int frameSize );
	void		(*Shutdown)( void );
	const char	*(*Describe)( void );

	void		*(*CreateVoice)( srBus_t *bus );	// NULL on failure; bus: from CreateBus, NULL without
	void		(*ReleaseVoice)( void **voice );	// sets *voice to NULL
	void		(*ResetVoice)( void *voice );		// silence: a new sound starts

	// one block, the pose moving from start to end over it; writes (does
	// not add) outL and outR. Providers render the point source at dir: a
	// wide source reaches them as its direct share, a point (snd_spread.c).
	void		(*Process)( void *voice, const float *mono, const srPose_t *start, const srPose_t *end, float *outL, float *outR );
	// the next block of output after the input stopped; qtrue while more remains
	qboolean	(*Tail)( void *voice, float *outL, float *outR );

	srBus_t		*(*CreateBus)( void );			// NULL on failure
	void		(*ReleaseBus)( srBus_t **bus );	// sets *bus to NULL
	// one block of the bus's sound, after its voices' Process calls; writes
	// (does not add) outL and outR, and empties the bus for the next block
	void		(*MixBus)( srBus_t *bus, float *outL, float *outR );
} sndRenderer_t;

extern const sndRenderer_t	sr_steamAudio;	// snd_steamaudio.c
extern const sndRenderer_t	sr_voice;		// snd_binaural.c
extern const sndRenderer_t	sr_hoa5;		// snd_hoa.c
struct ambBus_s *HOA_FarBus( srBus_t *bus );	// an sr_hoa5 bus's ambBus_t at order 5 (snd_ambisonics.h)

// the provider named name, or NULL
const sndRenderer_t	*SR_Find( const char *name );
// the providers' names, for messages: "steamaudio, voice"
const char			*SR_Names( void );
// starts the provider named name; if it can't run, the first other one that
// can; NULL if none can
const sndRenderer_t	*SR_Start( const char *name, int rate, int frameSize );
// output RMS over input RMS for pink noise straight ahead, both ears
// averaged; the mixer scales by its inverse so every provider and dataset
// plays at one loudness. 0 if the provider can't make a voice.
float				SR_FrontResponse( const sndRenderer_t *r, int frameSize );
// the measure of SR_FrontResponse for anything that renders a mono block
// into two ears (render writes outL and outR)
typedef void		( *srBlockFn_t )( void *ctx, const float *in, float *outL, float *outR );
float				SR_PinkResponse( srBlockFn_t render, void *ctx, int frameSize );

#endif
