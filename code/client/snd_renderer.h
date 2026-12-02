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
typedef struct {
	vec3_t	dir;		// unit vector to the source's centre (forward, left, up)
	float	width;		// half-angle of the cone the source fills, radians: 0 for
						// a point source, M_PI for one all round the listener (#88)
} srPose_t;

typedef struct {
	const char	*name;			// the value of s_hrtfRenderer that picks it

	// qfalse, with a message, when the provider can't run; frameSize is
	// the block every Process and Tail call handles
	qboolean	(*Init)( int rate, int frameSize );
	void		(*Shutdown)( void );
	const char	*(*Describe)( void );

	void		*(*CreateVoice)( void *bus );	// NULL on failure; bus: from CreateBus, NULL without
	void		(*ReleaseVoice)( void **voice );	// sets *voice to NULL
	void		(*ResetVoice)( void *voice );		// silence: a new sound starts

	// one block, the pose moving from start to end over it; writes (does
	// not add) outL and outR. A provider that has no width renders the
	// point source at dir.
	void		(*Process)( void *voice, const float *mono, const srPose_t *start, const srPose_t *end, float *outL, float *outR );
	// the next block of output after the input stopped; qtrue while more remains
	qboolean	(*Tail)( void *voice, float *outL, float *outR );

	void		*(*CreateBus)( void );			// NULL on failure
	void		(*ReleaseBus)( void **bus );		// sets *bus to NULL
	// one block of the bus's sound, after its voices' Process calls; writes
	// (does not add) outL and outR, and empties the bus for the next block
	void		(*MixBus)( void *bus, float *outL, float *outR );
} sndRenderer_t;

extern const sndRenderer_t	sr_steamAudio;	// snd_steamaudio.c
extern const sndRenderer_t	sr_voice;		// snd_binaural.c
extern const sndRenderer_t	sr_hoa5;		// snd_hoa.c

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
// how r plays pink noise from a source of half-angle width (#88): level,
// output RMS over input RMS for uncorrelated sources all over the sphere
// played together (the same at every width when r keeps the loudness), and
// iacc, the interaural cross-correlation of one source straight ahead.
// qfalse if the provider can't make the voices.
qboolean			SR_WidthResponse( const sndRenderer_t *r, int rate, int frameSize, float width, float *level, float *iacc );

#endif
