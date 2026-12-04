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
 * snd_pathing.h -- sound finding its way round corners with the engine's own
 * code (#87): a visibility graph over the level's pathing probes
 * (SP_PlaceProbes in snd_spatial.c) and the shortest paths through it from a
 * sound to the listener
 *
 * Main thread only: the graph and the paths are built with collision traces
 * (CM_BoxTrace), which are not thread-safe.
 *
 * Doors and platforms (#277): the graph is baked against the world alone, and
 * the movers, posed each frame as the occlusion and the image sources take
 * them (SP_MoverPoses), close the links they cover. Only the links a mover can
 * cover are traced against it, and only those near it, once it has moved a
 * few units or come to rest (PTH_RETEST_MOVE). A link's openness
 * glides between 0 and 1 over PTH_LINK_FADE, so a door doesn't switch a path
 * on and off: a path's gains are scaled by the least open link it takes, and
 * a link at 0 is out of the search. A path's ends and its taut segments are
 * traced against the movers as they are now.
 */

#ifndef SND_PATHING_H
#define SND_PATHING_H

#include "../qcommon/q_shared.h"
#include "snd_local.h"			// spPoseSet_t: the movers' poses (#229)
#include "snd_acoustics.h"

// linking two probes; Steam Audio's bake used the same until its removal
// (#340), so the two graphs compared
#define PTH_RADIUS		16.0f		// units round a probe where its rays start (0.5 m)
#define PTH_SAMPLES		3			// points per probe: PTH_SAMPLES^2 rays per pair
#define PTH_THRESHOLD	0.3f		// share of the rays that must get through
#define PTH_VISRANGE	768.0f		// units: probes further apart are not linked (24 m)
#define PTH_RANGE		2048.0f		// units: longer paths are dropped (64 m)

#define PTH_MAX_PATHS	4
#define PTH_MAX_POINTS	32
#define PTH_LINK_FADE	0.3f		// seconds for a link a mover covers or uncovers to close or open (#277)

// a path's bands, the engine's (snd_acoustics.h)
#define PTH_BANDS		SND_BANDS
#define PTH_XOVER_LOW	SND_XOVER_LOW
#define PTH_XOVER_HIGH	SND_XOVER_HIGH

// one way from a sound to the listener, pulled taut round the corners
typedef struct {
	int		numPoints;
	vec3_t	points[PTH_MAX_POINTS];	// the sound, the corners, the listener
	float	length;					// units along the points
	vec3_t	arrival;				// unit vector from the listener towards the last corner
	float	turn;					// radians: the sum of the angles the path turns through at its corners
	float	gain[PTH_BANDS];		// amplitude per band: 1 / length in metres, the loss from the turn, and open
	float	open;					// the least open link it takes, 0 to 1 (#277): 1 unless a mover covers or uncovers one
} pthPath_t;

// the level's probes (copied), its map's file checksum (CM_Checksum) and an
// earlier bake of them (cache, may be NULL); a cache of other probes or of
// another build of the map is ignored and the graph baked again
void		PTH_SetLevel( const vec3_t *probes, int numProbes, int levelChecksum, const byte *cache, int cacheSize );
void		PTH_Clear( void );
// bakes for up to budgetMs; qtrue once the graph is ready
qboolean	PTH_Bake( int budgetMs );
qboolean	PTH_Ready( void );
qboolean	PTH_Baking( void );		// probes, and the graph not ready yet
// the finished graph as saved to disk (malloc'd), once after each bake;
// NULL when there is nothing new to save
byte		*PTH_TakeBake( int *size );
// probes, links, and how the graph was made
const char	*PTH_Describe( void );
// up to max paths from source to listener, shortest first; others only when
// they arrive from another direction. Returns how many.
int			PTH_FindPaths( const vec3_t listener, const vec3_t source, pthPath_t *paths, int max );

// the movers (#277) as SP_MoverPoses poses them, once a frame; NULL when they
// don't count (s_occlusionMovers 0). seconds: since the last call, for the
// links' fades. A mover not in poses stays where it was last seen.
void		PTH_UpdateMovers( const spPoseSet_t *poses, float seconds );

typedef struct {
	int		movers;			// movers seen this level that block sound (SP_MoverBlocksSound)
	int		candidates;		// links they can cover, each pair once
	int		closed;			// links covered now, each pair once
	int		updates;		// a mover's links traced again, as it moved or first showed
	int		tests;			// link traces those took
	int		calls;			// PTH_UpdateMovers calls with the graph ready
	int64_t	us;				// in them, in all
	int64_t	maxUs;			// the most one call took
	int64_t	updateUs;		// in the updates alone (the traces, and finding the links), in all
} pthMoverStats_t;

const pthMoverStats_t	*PTH_MoverStats( void );
// s_pathingDoorTest (#277): the paths from source to listener without the
// movers; with them standing as posed; each raised clear by its own height,
// halfway through its links' fade and then open; and standing again. Prints
// each case's paths and closed links, and the movers' updates' costs
void		PTH_MoverTest( const spPoseSet_t *standing, const vec3_t listener, const vec3_t source );

// the three bands of a signal, sample by sample: one-pole low-passes at the
// two crossovers, below, between (the second of the rest) and above
typedef struct {
	float	a1, a2;			// the low-passes' coefficients (PTH_InitSplit)
	float	lp1, lp2;
} pthSplit_t;

void		PTH_InitSplit( pthSplit_t *s, float rate );
// the bands of the next sample x into bands[PTH_BANDS]
void		PTH_Split( pthSplit_t *s, float x, float *bands );

#endif
