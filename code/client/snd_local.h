/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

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
// snd_local.h -- private sound definitions

#ifndef SND_LOCAL_H
#define SND_LOCAL_H

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "snd_public.h"
#include "snd_acoustics.h"

#define	PAINTBUFFER_SIZE		4096					// this is in samples

#define SND_CHUNK_SIZE			1024					// samples
#define SND_CHUNK_SIZE_FLOAT	(SND_CHUNK_SIZE/2)		// floats
#define SND_CHUNK_SIZE_BYTE		(SND_CHUNK_SIZE*2)		// floats

typedef struct {
	int			left;	// the final values will be clamped to +/- 0x00ffff00 and shifted down
	int			right;
} portable_samplepair_t;

typedef struct adpcm_state {
	short	sample;		/* Previous output value */
	char	index;		/* Index into stepsize table */
} adpcm_state_t;

typedef	struct sndBuffer_s {
	short					sndChunk[SND_CHUNK_SIZE];
	struct sndBuffer_s		*next;
	int						size;
	adpcm_state_t			adpcm;
} sndBuffer;

typedef struct sfx_s {
	sndBuffer		*soundData;
	qboolean		defaultSound;			// couldn't be loaded, so use buzz
	qboolean		inMemory;				// not in Memory
	qboolean		soundCompressed;		// not in Memory
	int				soundCompressionMethod;
	int 			soundLength;
	int				soundChannels;
	char 			soundName[MAX_QPATH];
	int				lastTimeUsed;
	struct sfx_s	*next;
} sfx_t;

typedef struct {
	unsigned int channels;
	unsigned int samples;				// mono samples in buffer
	int			fullsamples;			// samples with all channels in buffer (samples divided by channels)
	int			submission_chunk;		// don't mix less than this #
	int			samplebits;
	int			isfloat;
	int			speed;
	byte		*buffer;
	const char	*driver;
	// pull rendering (#6): set by a driver that can call the backend from its
	// device callback, from dmaHints.render; NULL when it can't or wasn't asked
	void		(*render)( byte *out, int frames );
	// the callback calls render instead of copying from buffer: changed only
	// between SNDDMA_BeginPainting and SNDDMA_Submit, which exclude the callback
	int			pull;
	// pull rendering: when set, qtrue while the callback has stopped (the
	// device went away) or the device asks to be restarted. The driver
	// restarts it only with pull off and on the main thread (WASAPI, from
	// SNDDMA_GetDMAPos), so the backend renders there until it plays again.
	// NULL: the callback runs as long as the device is open.
	qboolean	(*stopped)( void );
	// frames per device callback, when the driver knows it; 0 otherwise
	int			period;
	// set by a driver whose buffer calls (SNDDMA_GetDMAPos, SNDDMA_BeginPainting,
	// SNDDMA_Submit) can come from the spatial backend's mixer thread, as it
	// never restarts the device or shuts sound down from another thread than
	// the one that opened it, and whose callback rendering has been measured
	// (#6, #7): SDL, PipeWire and Core Audio. The backend's mixer thread and
	// s_spatialDriver auto use only these.
	int			threadSafe;
} dma_t;

extern byte *dma_buffer2;

#define START_SAMPLE_IMMEDIATE	0x7fffffff

#define MAX_DOPPLER_SCALE 50.0f //arbitrary

typedef struct loopSound_s {
	vec3_t		origin;
	vec3_t		velocity;
	sfx_t		*sfx;
	int			mergeFrame;
	qboolean	active;
	qboolean	kill;
	qboolean	doppler;
	float		dopplerScale;
	float		oldDopplerScale;
	int			framenum;
} loopSound_t;

typedef struct
{
	int			allocTime;
	int			startSample;	// START_SAMPLE_IMMEDIATE = set immediately on next mix
	int			entnum;			// to allow overriding a specific sound
	int			entchannel;		// to allow overriding a specific sound
	int			leftvol;		// 0-255 volume after spatialization
	int			rightvol;		// 0-255 volume after spatialization
	int			master_vol;		// 0-255 volume before spatialization
	float		dopplerScale;
	float		oldDopplerScale;
	vec3_t		origin;			// only use if fixed_origin is set
	qboolean	fixed_origin;	// use origin instead of fetching entnum's origin
	sfx_t		*thesfx;		// sfx structure
	qboolean	doppler;
} channel_t;


#define WAV_FORMAT_PCM			0x0001
#define WAVE_FORMAT_IEEE_FLOAT	0x0003

typedef struct {
	int			format;
	int			rate;
	int			width;
	int			channels;
	int			samples;
	int			dataofs;		// chunk starts this many bytes from file start
} wavinfo_t;

// Interface between Q3 sound "api" and the sound backend
typedef struct
{
	void (*Shutdown)(void);
	void (*StartSound)( const vec3_t origin, int entnum, int entchannel, sfxHandle_t sfx );
	void (*StartLocalSound)( sfxHandle_t sfx, int channelNum );
	void (*StartBackgroundTrack)( const char *intro, const char *loop );
	void (*StopBackgroundTrack)( void );
	void (*RawSamples)(int samples, int rate, int width, int channels, const byte *data, float volume);
	void (*StopAllSounds)( void );
	void (*ClearLoopingSounds)( qboolean killall );
	void (*AddLoopingSound)( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfx );
	void (*AddRealLoopingSound)( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfx );
	void (*StopLoopingSound)(int entityNum );
	void (*Respatialize)( int entityNum, const vec3_t origin, vec3_t axis[3], int inwater );
	void (*UpdateEntityPosition)( int entityNum, const vec3_t origin );
	void (*Update)( int msec );
	void (*DisableSounds)( void );
	void (*BeginRegistration)( void );
	sfxHandle_t (*RegisterSound)( const char *sample, qboolean compressed );
	void (*ClearSoundBuffer)( void );
	void (*SoundInfo)( void );
	void (*SoundList)( void );
} soundInterface_t;


/*
====================================================================

  SYSTEM SPECIFIC FUNCTIONS

====================================================================
*/

// initializes cycling through a DMA buffer and returns information on it
qboolean SNDDMA_Init(void);

// gets the current DMA position
int		SNDDMA_GetDMAPos(void);

// the output latency below the device callback, in frames at dma.speed:
// from the moment the callback (or the driver's thread) hands audio over
// to the moment it leaves the device; -1 when the driver can't report it
// (#7). Main thread.
int		SNDDMA_GetOutputLatency(void);

// shutdown the DMA xfer.
void	SNDDMA_Shutdown(void);

void	SNDDMA_BeginPainting (void);

void	SNDDMA_Submit(void);

// s_info's line for the output below the mixer: the driver, its period and
// SNDDMA_GetOutputLatency (snd_main.c)
void	S_PrintOutputLatency( void );

//====================================================================

#define	MAX_CHANNELS			96

extern	channel_t   s_channels[MAX_CHANNELS];
extern	channel_t   loop_channels[MAX_CHANNELS];
extern	int		numLoopChannels;

extern	int		s_soundtime;
extern	int		s_paintedtime;
extern	int		s_rawend;
extern	vec3_t	listener_forward;
extern	vec3_t	listener_right;
extern	vec3_t	listener_up;
extern	dma_t	dma;

#define	MAX_RAW_SAMPLES	16384
extern	portable_samplepair_t	s_rawsamples[MAX_RAW_SAMPLES];

extern cvar_t *s_volume;
extern cvar_t *s_musicVolume;
extern cvar_t *s_doppler;
extern cvar_t *s_muteWhenUnfocused;
extern cvar_t *s_muteWhenMinimized;

extern cvar_t *s_testsound;

qboolean S_LoadSound( sfx_t *sfx );

void		SND_free(sndBuffer *v);
sndBuffer*	SND_malloc( void );
void		SND_setup( void );
void		SND_shutdown( void );

void S_PaintChannels(int endtime);

// spatializes a channel
void S_Spatialize(channel_t *ch);

// adpcm functions
int  S_AdpcmMemoryNeeded( const wavinfo_t *info );
void S_AdpcmEncodeSound( sfx_t *sfx, short *samples );
void S_AdpcmGetSamples(sndBuffer *chunk, short *to);

// wavelet function

#define SENTINEL_MULAW_ZERO_RUN 127
#define SENTINEL_MULAW_FOUR_BIT_RUN 126

void S_FreeOldestSound( void );

#define	NXStream byte

void encodeWavelet(sfx_t *sfx, short *packets);
void decodeWavelet( sndBuffer *stream, short *packets);

void encodeMuLaw( sfx_t *sfx, short *packets);
extern short mulawToShort[256];

extern short *sfxScratchBuffer;
extern sfx_t *sfxScratchPointer;
extern int	   sfxScratchIndex;

qboolean S_Base_Init( soundInterface_t *si );
qboolean S_Spatial_Init( soundInterface_t *si );

// Steam Audio for the spatial backend (snd_steamaudio.c): the library and its
// HRTF, for the steamaudio renderer and the reflections; blocks are frameSize
// frames of mono input.
qboolean	SPH_Init( const char *libName, const char *sofaPath, int rate, int frameSize );
void		SPH_Shutdown( void );
qboolean	SPH_Active( void );
void		SPH_SetInterpolation( qboolean nearest );	// HRTF interpolation, nearest or bilinear
const char	*SPH_Describe( void );
// the binaural effect is a renderer: sr_steamAudio (snd_renderer.h)

// level geometry for reflections (snd_geometry.c), in game coordinates
typedef enum {
	SP_MAT_STONE,			// default: concrete, brick, rock
	SP_MAT_METAL,
	SP_MAT_WOOD,
	SP_MAT_GLASS,
	SP_MAT_TILE,
	SP_MAT_SOFT,			// earth, grass, organic
	SP_MAT_FABRIC,
	SP_NUM_MATERIALS
} spMaterial_t;

// a material's acoustic values, per band (SND_BANDS): Steam Audio's presets,
// for its scene and for the engine's own room estimate (#17)
typedef struct {
	const char	*name;			// its sound class, as a level's materials name it (tools/assets/cook_level.py)
	float	absorption[SND_BANDS];
	float	scattering;
	float	transmission[SND_BANDS];
} spAcoustics_t;

extern const spAcoustics_t	spg_acoustics[SP_NUM_MATERIALS];
// a material from a surface's shader name ("" when unknown) and flags
spMaterial_t	SPG_Material( const char *shader, int surfaceFlags );

// the pressure a face mirrors in band b: sqrt( ( 1 - absorption ) ( 1 - scattering ) )
float			SP_MaterialReflection( int material, int band );

// a planar face (#16): coplanar, edge-connected triangles of one material,
// from planar surfaces and triangle soups (patches form none)
typedef struct {
	vec3_t	normal;				// unit, out of the surface: the side sound reflects from
	float	dist;				// DotProduct( normal, p ) on the face
	int		material;			// spMaterial_t
	float	area;				// square units
	vec3_t	mins, maxs;
	int		firstTri, numTris;			// into faceTris
	int		firstEdge, numEdges;		// its outline: into faceEdges
	int		firstCluster, numClusters;	// the visibility clusters it is in: into faceClusters
} spFace_t;

// the BSP's tree and visibility, to find the potentially visible set of a point
typedef struct {
	int		numPlanes;
	float	(*planes)[4];		// normal, dist
	int		numNodes;
	int		(*nodes)[3];		// plane, front child, back child; a child below 0 is leaf -( child + 1 )
	int		numLeafs;
	int		*leafCluster;		// -1: opaque
	int		numClusters;
	int		clusterBytes;
	byte	*vis;				// [numClusters][clusterBytes]; NULL: every cluster sees every other
} spVis_t;

// an inline model (a door, platform or other brush entity, #229) placed in
// the world: a point p of the model is at origin + p[0] axis[0] + p[1]
// axis[1] + p[2] axis[2], as the collision code places it (AnglesToAxis)
#define SP_MAX_MODELS		256			// inline models of a level, the world's included (MAX_SUBMODELS)
#define SP_MAX_POSES		128			// placed at once
typedef struct {
	int		model;				// 1 .. SP_MAX_MODELS - 1
	vec3_t	origin;
	vec3_t	axis[3];
} spPose_t;

typedef struct {
	int			numModels;		// the level's inline models, the world's included: poses of another level are not used
	int			num;
	spPose_t	pose[SP_MAX_POSES];
} spPoseSet_t;

// the bytes of set that hold its poses
#define SP_POSESET_BYTES( set )	( (size_t)( (byte *)&(set)->pose[(set)->num] - (byte *)(set) ) )

// does the inline model index, posed as a mover, block sound? The one home of
// that rule (snd_sp_occlusion.c, #277): solid, and not a trigger. Main thread.
qboolean	SP_MoverBlocksSound( int index );

// a direction of the model in the world
static ID_INLINE void SP_PoseDir( const spPose_t *p, const vec3_t in, vec3_t out ) {
	vec3_t t;
	t[0] = in[0] * p->axis[0][0] + in[1] * p->axis[1][0] + in[2] * p->axis[2][0];
	t[1] = in[0] * p->axis[0][1] + in[1] * p->axis[1][1] + in[2] * p->axis[2][1];
	t[2] = in[0] * p->axis[0][2] + in[1] * p->axis[1][2] + in[2] * p->axis[2][2];
	VectorCopy( t, out );
}

// a point of the model in the world
static ID_INLINE void SP_PosePoint( const spPose_t *p, const vec3_t in, vec3_t out ) {
	SP_PoseDir( p, in, out );
	VectorAdd( out, p->origin, out );
}

// a point of the world in the model's frame: SP_PosePoint's inverse
static ID_INLINE void SP_PoseLocal( const spPose_t *p, const vec3_t in, vec3_t out ) {
	vec3_t d;
	VectorSubtract( in, p->origin, d );
	out[0] = DotProduct( d, p->axis[0] );
	out[1] = DotProduct( d, p->axis[1] );
	out[2] = DotProduct( d, p->axis[2] );
}

// does the segment a-b (grown by pad) touch the box? (occlusion's movers, and pathing's, #277)
static ID_INLINE qboolean SND_SegmentTouchesBox( const vec3_t a, const vec3_t b, float pad, const vec3_t mins, const vec3_t maxs ) {
	float t0 = 0.0f, t1 = 1.0f;
	int i;

	for ( i = 0; i < 3; i++ ) {
		const float lo = mins[i] - pad, hi = maxs[i] + pad, d = b[i] - a[i];
		if ( fabsf( d ) < 1e-6f ) {
			if ( a[i] < lo || a[i] > hi )
				return qfalse;
		} else {
			float ta = ( lo - a[i] ) / d, tb = ( hi - a[i] ) / d;
			if ( ta > tb ) { const float t = ta; ta = tb; tb = t; }
			if ( ta > t0 ) t0 = ta;
			if ( tb < t1 ) t1 = tb;
			if ( t0 > t1 )
				return qfalse;
		}
	}
	return qtrue;
}

// a mover a sound comes from: its box, padded by SND_OWN_MOVER_PAD, holds the
// sound's point. The cgame plays a door's or a platform's own sounds at its
// model's midpoint (CG_SetEntitySoundPosition), inside its brush, so neither
// the occlusion nor the pathing counts that mover against them (#277)
#define SND_OWN_MOVER_PAD	8.0f
static ID_INLINE qboolean SND_SoundFromMover( const vec3_t source, const vec3_t mins, const vec3_t maxs ) {
	return SND_SegmentTouchesBox( source, source, SND_OWN_MOVER_PAD, mins, maxs );
}

typedef struct spGeometry_s {
	char	name[MAX_QPATH];
	vec3_t	*verts;
	int		numVerts;
	int		(*tris)[3];			// wound so the right-hand normal faces out of the surface
	int		*materials;			// spMaterial_t per triangle
	int		*triSurface;		// the BSP draw surface of each triangle
	byte	*triPatch;			// 1 for a triangle of a tessellated patch
	int		numTris;
	// faces (#16), and what they are made of
	spFace_t	*faces;
	int		numFaces;
	int		*faceTris;			// triangles, by face
	vec3_t	(*faceEdges)[2];	// outline edges, by face
	int		numFaceEdges;
	int		*faceClusters;		// clusters, by face
	int		numFaceClusters;
	spVis_t	vis;
	// pathing (sound finding its way around corners), optional
	vec3_t	*probes;			// probe positions, a little above walkable floors
	int		numProbes;
	float	probeSpacing;		// game units between neighbouring probes
	int		levelChecksum;		// the collision map's (CM_Checksum) they were placed in: a bake for another build of the map is baked again (#237)
	byte	*pathCache;			// an earlier bake of these probes, as saved to disk, or NULL
	int		pathCacheSize;
	// the inline models (#229), each a geometry of its own in its own frame,
	// with faces and no visibility; models[0] (the world) and a model with no
	// solid surfaces are NULL. Only the image sources and the early fill read them
	int		numModels;
	struct spGeometry_s	**models;
} spGeometry_t;

spGeometry_t	*SP_LoadMapGeometry( const char *bspName );
void			SP_FreeGeometry( spGeometry_t *geom );
void			SP_FreeVis( spVis_t *vis );
// the visibility cluster of a point; -1 in a solid or outside the level
int				SP_PointCluster( const spVis_t *vis, const vec3_t p );
// whether cluster from may see cluster to; qtrue when either is -1 or there is no visibility data
qboolean		SP_ClusterSees( const spVis_t *vis, int from, int to );
// the faces of geom's triangles (geom->faces and the arrays they index), with
// no clusters; for geometry made in code (SP_LoadMapGeometry makes a map's)
void			SP_BuildFaces( spGeometry_t *geom );
// the inline models' triangles and vertices, all of them
int				SP_ModelTris( const spGeometry_t *geom, int *numVerts );
// a copy of geom's inline models: their triangles and materials, no faces; NULL for none
spGeometry_t	*SP_CopyModels( const spGeometry_t *geom );
// the triangles of the models placed by poses, into verts, tris and
// materials (NULL for none), which must hold SP_ModelTris' counts; returns
// how many triangles
int				SP_PlaceModels( const spGeometry_t *geom, const spPoseSet_t *poses, vec3_t *verts, int (*tris)[3], int *materials );

// reflections through Steam Audio (snd_steamaudio.c). Each slot is one
// sound position; the mixer feeds each slot's mono input per block and
// gets one stereo reflection signal for all of them.
typedef struct {
	int			numSlots;			// sound positions simulated at once
	float		duration;			// seconds of impulse response simulated
	qboolean	convolution;		// convolve the whole response, or only the start (hybrid)
	int			rays;
	qboolean	embree;				// Intel Embree ray tracer instead of Steam Audio's own
	int			order;				// Ambisonics order: 1, or 3 for the early part (#12)
	float		earlyTime;			// seconds of the response at that order; the rest at order 1
	int			frame;				// the lane's block (#14), a multiple of the render block; 0: the render block, no lane
} sphReflSettings_t;

qboolean	SPH_ReflectionsInit( const sphReflSettings_t *settings );
void		SPH_ReflectionsSetLive( int bounces, int intervalMs );
void		SPH_ReflectionsShutdown( void );
qboolean	SPH_ReflectionsActive( void );
const char	*SPH_ReflectionsDescribe( void );
void		SPH_ReflectionsSetGeometry( spGeometry_t *geom );	// takes ownership; NULL = no level
void		SPH_ReflectionsSetSync( qboolean sync );
void		SPH_ReflectionsSimulate( void );
void		SPH_ReflectionsUpdate( const vec3_t listener, vec3_t axis[3], const vec3_t *origins, const qboolean *active );
void		SPH_ReflectionsReset( int slot );
// the lane (#14): the reflection side runs on it, in blocks of
// SPH_ReflectionsFrame, and the render side keeps Steam Audio's paths:
// SPH_PathsReset gives a slot's new generation for the lane's
// SPH_ReflectionsResetEffects; SPH_PathsProcess, SPH_PathsSetListener,
// and SPH_PathsBus or SPH_PathsOutput each render block
int			SPH_ReflectionsFrame( void );
qboolean	SPH_ReflectionsSplit( void );
void		SPH_ReflectionsSetLaneDelay( int frames );
void		SPH_ReflectionsResetEffects( int slot, int gen );
int			SPH_PathsReset( int slot );
qboolean	SPH_PathsProcess( int slot, const float *pathMono );
void		SPH_PathsSetListener( vec3_t axis[3] );
qboolean	SPH_PathsBus( float *const *bus, float *pathL, float *pathR );
void		SPH_PathsOutput( float *outL, float *outR, qboolean binaural );
// pull rendering (#6): the render side runs on the device callback, so it
// doesn't wait for the simulation's lock: it skips an update, or reuses the
// slot's last simulation result, when the lock is held. Render side.
void		SPH_SetRealtime( qboolean realtime );
qboolean	SPH_ReflectionsProcess( int slot, const float *mono, const float *pathMono );
qboolean	SPH_PathingReady( void );
qboolean	SPH_PathingTakeCache( char *name, int nameSize, byte **data, int *size );	// a new bake to save
void		SPH_PathingSetEnabled( qboolean enabled );
qboolean	SPH_PathingArrival( int slot, vec3_t dir, float *spread, float *gain, float *eq );
void		SPH_PathingSetRender( int mode );			// 0 ambisonic, 1 point source
void		SPH_ReflectionsOutput( float *outL, float *outR, qboolean binaural );
// the block's reflections as the engine's Ambisonics in the game's world
// frame (snd_ambisonics.h), for its own decoder, and the paths rendered as
// point sources; instead of SPH_ReflectionsOutput. Returns the order, or -1
// when reflections are off.
int			SPH_ReflectionsBus( float *const *bus, float *const *earlyBus, float *pathL, float *pathR );
int			SPH_ReflectionsOrder( void );		// of SPH_ReflectionsBus's bus; -1 when reflections are off
int			SPH_ReflectionsEarlyOrder( void );	// of its earlyBus; 0 when it has none
// the image sources (#16) and Steam Audio's response: none, the response
// after s_reflectionEarlyTime only, or the order-1 response whole
#define SPH_IMAGES_OFF		0
#define SPH_IMAGES_CUT		1
#define SPH_IMAGES_KEEP		2
void		SPH_ReflectionsSetImageSources( int mode );
// s_reflectionOrderTest (#12): the order-3 split against single effects, and
// the response's energy in orders 2 and 3 per bin
#define SPH_ORDERTEST_BINS	300
typedef struct {
	float	earlySeconds;			// s_reflectionEarlyTime as used
	float	peak;					// largest sample of the order-3 reference
	float	diffLow;				// split at earlySeconds, orders 0-1, against order 1 throughout
	float	diffHigh;				// split at earlySeconds, orders 2-3, against order 3 for earlySeconds
	float	diffZero;				// split with no early part against order 1 throughout
	float	diffFull;				// split with an early part the whole response against order 3 throughout
	float	peakEarly;				// largest sample of orders 0-1 over the early time, from the main simulation
	float	diffSims;				// orders 0-1 over the early time: the early simulation's against the main one's
	int		bins;
	float	binSeconds;
	float	high[SPH_ORDERTEST_BINS];	// energy in orders 2 and 3, from an impulse
	float	total[SPH_ORDERTEST_BINS];	// in all orders
} sphOrderTest_t;
qboolean	SPH_ReflectionsOrderTest( int slot, sphOrderTest_t *t );
// s_reflectionTest (#17): Steam Audio's response from source to listener,
// the energy field its omnidirectional channel was made from, per band
// (SND_BANDS) per bin, over a unit source's at 1 m
#define SPH_ENERGY_BINS		400
typedef struct {
	int		bins;
	float	binSeconds;
	float	energy[SND_BANDS][SPH_ENERGY_BINS];
	float	reverbTimes[SND_BANDS];		// as Steam Audio reports them with the response
	float	fitResidual;				// the share of the response's energy its fit leaves (SA_EnergyFit)
	float	roundTripRms, roundTripMax;	// dB: the fit's round trip on a known field
	int64_t	simUs;						// its simulation's time
	int		sources, threads;			// the simulation's
	// the simulation alone timed for 1, 4 and 32 sources, on the live
	// simulator's threads and on TR_DefaultThreads (#198)
#define SPH_TIMED_COUNTS	3
	int64_t	timedUs[2][SPH_TIMED_COUNTS];	// 0 where it couldn't run
	int		timedThreads[2];
	int		rays, bounces, order;
	float	duration;
} sphEnergyTest_t;
qboolean	SPH_ReflectionsEnergyTest( const vec3_t listener, vec3_t axis[3], const vec3_t source, sphEnergyTest_t *t );
// #344: Steam Audio's order-3 early part over duration s as an energy field,
// each of its 16 terms per band per bin in the tracer's convention (real
// orthonormal SH, ACN, the game's world axes), over a unit source's at 1 m
#define SPH_EARLY_CHANNELS	16
#define SPH_EARLY_BINS		40
typedef struct {
	int		bins;
	float	binSeconds;
	float	energy[SPH_EARLY_CHANNELS][SND_BANDS][SPH_EARLY_BINS];
	float	fitResidual;				// of channel 0
	float	roundTripRms, roundTripMax;	// dB, every channel
} sphEarlyField_t;
qboolean	SPH_ReflectionsEarlyField( const vec3_t listener, vec3_t axis[3], const vec3_t source, float duration, sphEarlyField_t *t );

// Optional requests from the active backend to the device layer, read by
// SNDDMA_Init. Zero means "no preference". Drivers may ignore them.
typedef struct {
	int		minSpeed;			// lowest acceptable sample rate in Hz
	int		deviceSamples;		// preferred device buffer size in frames
	// pull rendering (#6): fills out with frames frames in the device's
	// format, from the device's own callback or thread. A driver that can
	// keeps it in dma.render (the hints are cleared after init) and opens
	// the device with a period of exactly deviceSamples frames; it calls it
	// only while dma.pull is set, and plays silence before that.
	void	(*render)( byte *out, int frames );
} dmaHints_t;

extern dmaHints_t dmaHints;

#endif // SND_LOCAL_H
