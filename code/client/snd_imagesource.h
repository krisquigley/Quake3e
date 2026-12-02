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

// a path, as the render side needs it: everything but validity
typedef struct {
	int		order;
	int		face[IS_MAX_ORDER];			// the level's reflector faces: the path's identity
	float	plane[IS_MAX_ORDER][4];		// normal, dist
	float	gain[SND_BANDS];			// pressure the reflections leave, per band
} isPath_t;

// the level as the image sources see it: the faces that reflect, and what
// validity needs (copied out of a spGeometry_t, which it doesn't keep)
typedef struct isLevel_s isLevel_t;

// minArea: square units below which a face doesn't reflect
isLevel_t	*IS_BuildLevel( const spGeometry_t *geom, float minArea );
void		IS_FreeLevel( isLevel_t **level );
int			IS_NumReflectors( const isLevel_t *level );

// the source mirrored across the path's planes in turn
void		IS_PathImage( const isPath_t *path, const vec3_t source, vec3_t image );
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

// s_imageSourceTest box: a shoebox room built in code, its paths of orders 1
// and 2 against the image positions of Allen and Berkley (1979); prints the
// result. size: the room's extent from the origin; source and listener inside
qboolean	IS_BoxTest( const vec3_t size, const vec3_t source, const vec3_t listener, int rate );

#endif
