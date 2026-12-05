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
 * snd_tracer.h -- the engine's own diffuse ray tracer (#17, step 1): energy
 * fields from a listener to sources over the level's triangles, and their
 * decay per band
 *
 * Rays leave the listener and bounce off the triangles of the sound
 * geometry (snd_geometry.c) through the hierarchy of snd_sp_bvh.c. At each
 * hit a shadow ray to each source adds the energy the surface sends it back
 * along the ray (diffuse rain, Schroeder 2011), into an energy field in
 * Steam Audio's layout: channels (spherical harmonics of the direction the
 * ray left the listener, order 0 to TR_MAX_ORDER) x SND_BANDS bands x 10 ms
 * bins, the time counted from the direct sound's arrival. The surfaces are
 * Steam Audio's model (compared with it until #340): a Lambertian part in proportion
 * to the material's scattering, a specular lobe for the rest, and the
 * absorption per band; and the air takes its share over each path.
 *
 * A scene is read-only once built, so a trace may run on any thread; the
 * engine runs it on workers, never on the audio callback. The calling
 * thread and settings.threads - 1 more share the rays, in chunks whose
 * fields add in a fixed order (#198). A trace is deterministic: the same
 * scene, settings and positions give the same field, on any number of
 * threads. Needs no other code of the engine but snd_thread.h.
 */

#ifndef SND_TRACER_H
#define SND_TRACER_H

#include "../qcommon/q_shared.h"
#include "snd_acoustics.h"
#include "snd_sp_bvh.h"

#define TR_BIN_SECONDS		0.01f		// Steam Audio's EnergyField::kBinDuration
#define TR_MAX_BINS			400			// the most bins a field's reader takes at once (4 s)
#define TR_MAX_ORDER		3			// 3 for the early fill's direction (#344)
#define TR_MAX_CHANNELS		( ( TR_MAX_ORDER + 1 ) * ( TR_MAX_ORDER + 1 ) )
#define TR_SPECULAR_EXP		100.0f		// the specular lobe's exponent, Steam Audio's
#define TR_SURFACE_OFFSET	0.01f		// m: a hit point is moved this far off its surface
#define TR_SPHERE_RADIUS	0.1f		// m: a ray ends at a surface this near, or (after the first hit) through this near the listener or a source
#define TR_MAX_SOURCES		64
#define TR_MAX_THREADS		32
#define TR_CHUNK_RAYS		32			// rays a worker takes at a time
// Steam Audio's default air absorption per band (AirAbsorptionModel, v4.8.1),
// as trSettings_t.air: its reconstructor applies it to the energy over the
// path's length beyond the direct sound's, so the tracer does too
#define TR_AIR_LOW			0.0002f
#define TR_AIR_MID			0.0017f
#define TR_AIR_HIGH			0.0182f

typedef struct trScene_s trScene_t;

// an energy field: data[( channel * SND_BANDS + band ) * bins + bin], the
// energy over a unit source's at 1 m, weighted by the real orthonormal
// spherical harmonics (ACN) of the arrival direction in game axes (x
// forward, y left, z up). Channel 0 over TR_Y00 is the energy from all round.
// Steam Audio's layout and normalisation, but not its axes (y up, z back):
// channels above 0 need turning before they go to its functions.
typedef struct {
	int		order;
	int		channels;
	int		bins;
	float	*data;
} trField_t;

#define TR_Y00				0.28209479f		// 1 / sqrt( 4 pi )
#define TR_FIELD( f, c, b, i )	( (f)->data[( (c) * SND_BANDS + (b) ) * (f)->bins + (i)] )

typedef struct {
	int		rays;			// from the listener
	int		bounces;		// hits per ray, the first included
	float	duration;		// s of the field
	int		order;			// 0 to TR_MAX_ORDER
	float	minDistance;	// m: a hit this close to a source sends it nothing (Steam Audio's irradianceMinDistance)
	float	air[SND_BANDS];	// per m: the energy left after a path L m longer than the direct one is exp( -air * L ); 0 for none
	unsigned seed;			// of the bounces' random choices
	int		threads;		// workers, the calling thread included (1 to TR_MAX_THREADS); the field is the same for any number
	int		specularFrom;	// the specular lobe counts from this hit on (0: every hit); 1 leaves out the first-order
							// specular paths, which the image sources play (#212)
} trSettings_t;

typedef struct {
	int64_t	us;				// the trace's time, for the caller to fill
	int64_t	casts;			// rays and shadow rays tested
	int		hits;			// surfaces reached
	int		threads;		// workers that traced
} trStats_t;

// a scene of numTris triangles (wound so the right-hand normal faces out;
// either side reflects), each of a material: numMaterials of them, with
// absorption per band and a scattering each. Copies what it keeps. NULL
// when there are no triangles.
trScene_t	*TR_BuildScene( const vec3_t *verts, const int (*tris)[3], const int *materials, int numTris,
				const float (*absorption)[SND_BANDS], const float *scattering, int numMaterials );
void		TR_FreeScene( trScene_t **scene );
size_t		TR_SceneBytes( const trScene_t *scene );
int			TR_SceneTris( const trScene_t *scene );
// read only, for other users of the level's triangles (the rooms, #216): the
// hierarchy, and a triangle's unit normal and material (an index of those
// TR_BuildScene was given)
const bvhTree_t	*TR_SceneTree( const trScene_t *scene );
const float		*TR_SceneNormal( const trScene_t *scene, int tri );
int				TR_SceneMaterial( const trScene_t *scene, int tri );

qboolean	TR_FieldAlloc( trField_t *field, int order, float duration );
void		TR_FieldFree( trField_t *field );
void		TR_FieldClear( trField_t *field );
size_t		TR_FieldBytes( const trField_t *field );
// channel 0's energy in band b over TR_Y00: from all round, per bin
void		TR_FieldOmni( const trField_t *field, int band, float *energy );

// traces from listener to numSources sources (game units, at most
// TR_MAX_SOURCES) into fields[i], which must have been allocated at
// settings' order and duration; clears them first. The calling thread and
// settings->threads - 1 more share the rays. The new threads run in the
// default floating-point mode; a caller that sets flush-to-zero would make
// its own chunks differ, so the field is the same on any number of threads
// only from a caller in the default mode (as SP_FieldTest's worker is).
void		TR_Trace( const trScene_t *scene, const trSettings_t *settings, const vec3_t listener,
				const vec3_t *sources, int numSources, trField_t *fields, trStats_t *stats );
// the same over scene and a second, over (NULL for none: TR_Trace): a ray
// hits the nearer of the two, and either blocks a shadow ray. The two share
// the materials' numbering. For the movers (#229), placed in a scene of their own
void		TR_TraceOver( const trScene_t *scene, const trScene_t *over, const trSettings_t *settings, const vec3_t listener,
				const vec3_t *sources, int numSources, trField_t *fields, trStats_t *stats );
// TR_TraceOver's trace in parts, so a long trace can stop between them
// (#293). TR_TraceStart clears the fields and makes what the trace needs,
// once; NULL when there is nothing to trace. Its arguments must outlive the
// trace. TR_TraceRays adds rays first to last - 1 of settings->rays to the
// fields, with the part's stats. Parts that start on multiples of
// TR_CHUNK_RAYS add up to TR_TraceOver's field exactly. TR_TraceEnd frees it
typedef struct trTrace_s trTrace_t;
trTrace_t	*TR_TraceStart( const trScene_t *scene, const trScene_t *over, const trSettings_t *settings, const vec3_t listener,
				const vec3_t *sources, int numSources, trField_t *fields );
void		TR_TraceRays( trTrace_t *trace, int first, int last, trStats_t *stats );
void		TR_TraceEnd( trTrace_t **trace );

// workers for this machine: half its logical processors (its cores, where
// each runs two threads), 1 to TR_MAX_THREADS
int			TR_DefaultThreads( void );

// decay times from energy per bin by Schroeder's backward integration (1965):
// the time to fall 60 dB from the slope of the decay curve, fitted by least
// squares over 0 to -10 dB (EDT), -5 to -25 dB (T20) and -5 to -35 dB (T30),
// or from where the curve crosses a range's ends when fewer than three bins
// fall in it. 0 where the curve doesn't fall that far.
typedef struct {
	float	edt, t20, t30;
	float	total;			// the energy summed
} trDecay_t;
void		TR_Decay( const float *energy, int bins, float binSeconds, trDecay_t *decay );

#endif
