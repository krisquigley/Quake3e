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
 * snd_imagesource.h -- early reflections from image sources over the
 * level's planar faces (#16)
 *
 * A path over faces F1 ... Fn reaches the listener from the source mirrored
 * across F1, then F2, ... Fn (Borish 1984). It is valid when, traced back
 * from the listener, each reflection point lies inside its face and each
 * leg between the source, the reflection points and the listener is clear.
 * Validity needs the level; the image's position, the path's length, its
 * gains and its arrival direction need only the planes and the source's
 * position, so the render side recomputes them every block from the pose
 * while validity runs at its own rate.
 */

#ifndef SND_IMAGESOURCE_H
#define SND_IMAGESOURCE_H

// needs snd_local.h (spGeometry_t) included before it

#define IS_MAX_ORDER		2			// reflections per path
#define IS_MAX_PATHS		16			// per source (s_imageSourceMaxPaths at most this)
#define IS_LEG_MARGIN		0.5f		// units left out at each end of a leg, so a leg doesn't meet its own face

// a path, as the render side needs it: everything but validity
typedef struct {
	int		order;
	int		face[IS_MAX_ORDER];			// the level's reflector faces: the path's identity
	float	plane[IS_MAX_ORDER][4];		// normal, dist
	float	gain[SND_BANDS];			// pressure the reflections leave, per band
	// a reflection off a mover's face (#229): its inline model (0 for the
	// world's faces) and the plane in the model's frame, for IS_PathPlace
	int		model[IS_MAX_ORDER];
	float	local[IS_MAX_ORDER][4];
} isPath_t;

// the level as the image sources see it: the faces that reflect, and what
// validity needs (copied out of a spGeometry_t, which it doesn't keep)
typedef struct isLevel_s isLevel_t;

// minArea: square units below which a face doesn't reflect. Every triangle
// of geom (patches too) goes into a bounding volume hierarchy for the legs.
// The faces of geom's inline models (#229) reflect too, and their triangles
// block the legs, once IS_PlaceMovers has placed them.
isLevel_t	*IS_BuildLevel( const spGeometry_t *geom, float minArea );
void		IS_FreeLevel( isLevel_t **level );
int			IS_NumReflectors( const isLevel_t *level );
const char	*IS_DescribeLevel( const isLevel_t *level );

// what IS_PlaceMovers did
typedef struct {
	int		movers;				// models placed that have faces or triangles
	int		faces;				// their faces that reflect
	int		tris;				// their triangles, in the hierarchy of the legs
	qboolean	moved;			// a pose changed: the faces were placed and the hierarchy built anew
} isPlaced_t;

// the movers' faces and triangles where poses put them (the models not in
// poses are left out: no paths off them, nothing blocked by them). Builds a
// hierarchy of their triangles when a pose has changed, so not on the
// render side; validity's thread, or the caller's for the tests. placed may be NULL.
void		IS_PlaceMovers( isLevel_t *level, const spPoseSet_t *poses, isPlaced_t *placed );

// the source mirrored across the path's planes in turn
void		IS_PathImage( const isPath_t *path, const vec3_t source, vec3_t image );
// the planes of the path's reflections off movers placed anew: byModel[m],
// the pose of inline model m, or NULL to keep where it was. Render side
void		IS_PathPlace( isPath_t *path, const spPose_t *const *byModel );
// Steam Audio's default distance law (IPL_DISTANCEATTENUATIONTYPE_DEFAULT):
// 1 / distance in metres, and 1 within a metre
float		IS_DistanceGain( float units );

// the path over the reflectors faces[0 .. order - 1] (indices into the
// level's reflectors) from source to listener: its planes and gains into
// path; qtrue when, traced back from the listener, every reflection point
// lies inside its face grown by margin (shrunk when margin is negative),
// with the points into points[0 .. order - 1] (source side first). The legs
// are not tested.
qboolean	IS_TracePath( const isLevel_t *level, const int *faces, int order, const vec3_t source, const vec3_t listener,
				float margin, isPath_t *path, vec3_t *points );

// -----------------------------------------------------------------------
// Validity (a worker thread, or the caller's for the tests)
// -----------------------------------------------------------------------

typedef struct {
	int			order;				// highest order of the paths, 1 or 2 (IS_MAX_ORDER)
	float		window;				// units: a path may be at most this much longer than the direct path...
	qboolean	fromEmission;		// ...or, with this, at most this long
	float		edge;				// units: a path turns valid inside its faces shrunk by this, and invalid outside them grown by it
	int			maxPaths;			// the strongest, at most IS_MAX_PATHS
	qboolean	vis;				// prune with the potentially visible sets
} isSettings_t;

// a source's valid paths, kept between updates for the hysteresis
typedef struct {
	int			numPaths;
	isPath_t	paths[IS_MAX_PATHS];
} isValid_t;

// what an update did, summed
typedef struct {
	int			sources;
	int			candidates;			// faces through the pruning
	int			pairs;				// order 2: pairs of faces through each one's pruning
	int			inside;				// whose reflection points lie inside them
	int			legs;				// legs tested
	int			valid;				// paths kept
	int			dropped;			// valid, but past maxPaths
	int			moverPaths;			// of those kept, the ones off a mover's face (#229)
} isCounts_t;

// one listener position's view of the level, for the sources of an update
typedef struct {
	vec3_t		listener;
	int			cluster;
	byte		*seen;				// per reflector: in a cluster the listener's may see
	int			numSeen;
	// order 2: the faces a path's last reflection may be off (the listener
	// in front, seen), with the listener mirrored across each; and scratch
	// for a source's first faces
	int			*last;
	vec3_t		*lastImage;
	int			numLast;
	int			*first;
	vec3_t		*firstImage;
} isQuery_t;

void		IS_BeginQuery( const isLevel_t *level, isQuery_t *query, const vec3_t listener, qboolean vis );
void		IS_FreeQuery( isQuery_t *query );
// the source's valid paths now, from its previous ones (hysteresis); counts may be NULL.
// search: look for paths of order 2 anew; otherwise only those valid at the
// last update can stay (the search costs far more than the rest)
void		IS_Validate( const isLevel_t *level, const isQuery_t *query, const isSettings_t *settings, const vec3_t source,
				qboolean search, isValid_t *valid, isCounts_t *counts );

// s_imageSourceTest box: a shoebox room built in code, its paths of orders 1
// and 2 against the image positions of Allen and Berkley (1979); prints the
// result. size: the room's extent from the origin; source and listener inside
qboolean	IS_BoxTest( const vec3_t size, const vec3_t source, const vec3_t listener, int rate );
// s_imageSourceTest mover: the faces of an inline model placed by a pose,
// against the same faces built in place (#229); prints the result
qboolean	IS_MoverTest( void );
// s_imageSourceTest faces: SP_BuildFaces across a T-junction, on a curved
// wall and on a patch (#273); prints the result
qboolean	IS_FacesTest( void );

#endif
