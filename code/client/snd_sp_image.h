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
 * snd_sp_image.h -- the image sources (#16) in the spatial backend; see
 * snd_sp_image.c
 */

#ifndef SND_SP_IMAGE_H
#define SND_SP_IMAGE_H

#include "snd_sp_link.h"
#include "snd_imagesource.h"

#define SP_IMAGE_VOICES		64			// voices with image sources at once
#define SP_IMAGE_MAX_WINDOW	0.25f		// s: the longest a tap may lag the direct sound

// where the taps go (spSettings_t.imageDest)
#define SP_IMAGE_OFF		0
#define SP_IMAGE_EARLY3		3			// the order-3 early reflections (the engine tail's early bus, MagLS), world frame
#define SP_IMAGE_HOA5		5			// the order-5 bus of hoa5, the listener's frame

// game side
qboolean	SP_ImageInit( int rate, float window );
void		SP_ImageShutdown( void );
qboolean	SP_ImageActive( void );
void		SP_ImageSetLevel( const spGeometry_t *geom, float minArea );
void		SP_ImageSetSettings( const isSettings_t *settings, int intervalMs );
float		SP_ImageWindow( void );		// seconds a tap may lag the direct sound
void		SP_ImageSetCapture( qboolean capture );		// video capture: the passes in step with the mix (#347)
void		SP_ImageDescribe( const spStats_t *st );
// the tests: validity on the calling thread with level, every block, instead
// of the worker's (with settings, or NULL for the live ones); level NULL
// goes back to the worker. Either way every image voice stops.
void		SP_ImageSync( const isLevel_t *level, const isSettings_t *settings );
// the tests: the source's paths in level now, with the live settings; returns how many
int			SP_ImageTestPaths( const isLevel_t *level, const vec3_t listener, const vec3_t source, isCounts_t *counts );

// render side
extern float	sp_imageEarly[SND_SH_CHANNELS( 3 )][SP_MAX_BLOCK];	// the taps, for SP_ReflectionsOut
extern qboolean	sp_imageEarlyFed;
extern qboolean	sp_imageSend;		// voices may take image voices; off while a test renders
// level: the send's gain at the block's end, gliding from the last block's.
// fresh: src is the sound's first block (it starts at its beginning), so
// nothing comes before it: an image voice taken for it starts at its level,
// and its taps at theirs while what they read is still the line's silence
void		SP_ImageSendBlock( spSpatial_t *sp, const float *src, float level, qboolean fresh );
void		SP_ImageRelease( spSpatial_t *sp );
void		SP_MixImages( srBus_t *hoaBus );
// the movers' poses (#229), as of the latest snapshot: for the taps' paths
// off their faces, and the image sources' and the early fill's workers
extern spPoseSet_t		sp_moverPoses;
extern const spPose_t	*sp_moverByModel[SP_MAX_MODELS];		// NULL: not placed
void		SP_SetMoverPoses( const spPoseSet_t *set );
// s_imageSourceTest air (#218): one tap's render with air absorption off and on, frames samples of each
qboolean	SP_ImageAirTest( float height, int frames, float *off, float *on );

#endif
