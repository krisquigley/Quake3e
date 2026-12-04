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
/*
 * snd_spatial.c -- "spatial" sound backend (s_backend spatial)
 *
 * A replacement for the classic mixer in snd_dma.c/snd_mix.c, built so that
 * per-voice spatial processing (HRTF, occlusion, reflections) can be added.
 * It implements soundInterface_t and reuses the platform device layer
 * (SNDDMA_*) and the decoders (S_Codec*).
 *
 * Differences from the classic mixer:
 *  - Forward-only mixing. The classic mixer re-mixes the next s_mixAhead
 *    seconds from scratch every frame. That cannot work with stateful
 *    filters (HRTF convolution), so here every output frame is mixed exactly
 *    once, in fixed blocks of sp_block frames (s_spatialBlock), with a small lead over the
 *    device playback position (s_spatialMixAhead).
 *  - Floating point mixing, output at >= 44.1 kHz (48 kHz requested).
 *  - Sounds are resampled to the output rate once, at load time, with a
 *    windowed-sinc filter (the classic loader uses nearest-sample, which
 *    adds aliasing above the source Nyquist frequency).
 *  - Gains are ramped across each block, so moving sounds do not click.
 *  - All positional processing goes through SP_Spatialize() and
 *    SP_MixVoice(). With Steam Audio loaded (snd_steamaudio.c) each
 *    positioned voice gets its own HRTF filter, so height and front/back
 *    are audible on headphones. Without it, the classic left/right pan law.
 *
 * Quake's up axis is Z. The listener axis is forward, left, up.
 */

#include "snd_sp_mixer.h"
#include "snd_sp_speakers.h"
#include "snd_sp_surfaces.h"
#include "snd_noise.h"
#include "snd_sinc.h"
#include "snd_sp_image.h"
#include "snd_sp_fill.h"
#include "snd_sp_lane.h"
#include "snd_sp_worker.h"

// ---- read-only while sound runs: set at init, cleared at shutdown ----

static qboolean		sp_started;
int			sp_block = SP_MAX_BLOCK;	// frames per mix block (s_spatialBlock, latched)
float		sp_hrtfGain = SP_HRTF_FRONT_LEVEL;	// direct sound, through sp_renderer
float		sp_saGain = SP_HRTF_FRONT_LEVEL;	// reflections and paths, through Steam Audio's HRTF
const sndRenderer_t	*sp_renderer;		// HRTF of the direct sound; NULL: stereo pan
srBus_t		*sp_bus;				// the main mix's bus, for a renderer with buses
sprBus_t		*sp_spread;				// the main mix's spread bus: the diffuse share of wide sources (#88)
qboolean		sp_reflActive;
static qboolean	sp_tailActive;		// the engine's late tail plays the reflections (s_reflectionEngine engine, #17)
spSfx_t		sp_sfx[SP_MAX_SFX];		// appended by the game side; entries never move

// ---- game side ----

static qboolean		sp_muted;			// sound disabled between levels
static int			sp_numSfx;
static spSfx_t		*sp_sfxHash[SP_SFX_HASH];
static spGameChannel_t	sp_gameChannels[MAX_CHANNELS];
static spGameEntity_t	sp_gameEntities[MAX_GENTITIES];
static int			sp_gameLoopsHigh;	// entities below it may have a loop
static spListener_t	sp_gameListener;
static int			sp_respatializeTime;	// cls.realtime at the last S_Spatial_Respatialize
static int			sp_glideSpanNext;		// the glide span the next snapshot carries
static int			sp_startSeq;		// last START's seq
static int			sp_respatSeq;		// last S_Respatialize's
static spSnapshot_t	sp_snapBuild;		// the next snapshot, built in place
static spSettings_t	sp_settingsSent;
static qboolean		sp_settingsValid;
static int			sp_resetsSeen;
static qboolean		sp_pathReady;		// pathing probes are in place for this level
static char			sp_reflMap[MAX_QPATH];
static char			sp_reflKey[MAX_QPATH + 16];		// sp_reflMap's level key (SP_LevelKey)
static char			sp_imageMap[MAX_QPATH];		// the level the image sources have (#16); only while they are wanted
static char			sp_imageKey[MAX_QPATH + 16];
static qboolean		sp_threadRunning;	// the render side runs off the main thread: the mixer thread, or the device callback
static qboolean		sp_threadWanted;	// s_spatialThread, with a driver that allows it; cleared if the thread can't start
static qboolean		sp_pullWanted;		// s_spatialDriver: the device callback renders (#6)
static qboolean		sp_pullRunning;
static qboolean		sp_pullSuspended;	// the device stopped (dma.stopped): mixing on the main thread until it plays again, instead of its callback or the mixer thread
static int			sp_pullPeriod;		// the device period asked for pull rendering
// s_spatialDriver auto mixing ahead instead of rendering in the callback (#90)
typedef enum { SP_AUTO_PULL, SP_AUTO_HEAVY, SP_AUTO_LATE } spAutoPush_t;
static spAutoPush_t	sp_autoPush;
#define SP_LATE_GAPS		5
static int			sp_lateTimes[SP_LATE_GAPS];	// Sys_Milliseconds of the last late callback starts seen (SP_CheckPullLate)
static int			sp_lateCount;		// of sp_lateTimes filled, up to SP_LATE_GAPS
static int			sp_lateGapsSeen;	// stats->pullGaps at the last check
static void			SP_CheckPullLate( const spStats_t *stats );
static qboolean		sp_capturing;		// video capture renders on the main thread
static int			sp_captureFrame;	// the render clock where the capture's audio starts
static int			sp_underrunsShown;
static int			sp_statsResetsSent;
static int			sp_clearRingAsked;
static double		sp_rawFrac;
static float		sp_rawPrev[2];
static snd_stream_t	*sp_music;
static char			sp_musicLoop[MAX_QPATH];

// ---- cvars (game side) ----

static cvar_t		*s_spatialMixAhead;
static cvar_t		*s_spatialBlock;
static cvar_t		*s_spatialShow;
static cvar_t		*s_spatialHRTF;
static cvar_t		*s_spatialGlide;
static cvar_t		*s_spatialProfile;

// s_spatialProfile on the game side (#148): microseconds per stage per frame,
// since the last s_info
typedef enum {
	SPG_MOVERS,			// doors and platforms for occlusion (SP_UpdateMovers)
	SPG_VOICES,			// the voices' occlusion traces and the snapshot
	SPG_PATHS,			// the engine's path searches (SP_PathSearch)
	SPG_ROOMS,			// the engine's tail's room estimates (SP_RoomUpdate); without the sound worker, the early fill's traces too
	SPG_LEVEL,			// a level's geometry, probes and bakes
	SPG_MUSIC,			// music decoding (SP_UpdateBackgroundTrack)
	SPG_PUMP,			// mixing on this thread, without the mixer thread or the callback
	SPG_COUNT
} spGameStage_t;
static const char *const sp_gameStageNames[SPG_COUNT] = {
	"movers", "voices' occlusion and snapshot", "path searches", "room estimates", "level loads and bakes", "music", "mixing on this thread"
};
static int64_t	sp_gameNow[SPG_COUNT];		// this frame's
static struct {
	int64_t		us[SPG_COUNT];
	int			max[SPG_COUNT];
	int64_t		frameUs;
	int			frameMax;
	int			frames;
} sp_gameProfile;

// this frame's stages into sp_gameProfile
static void SP_GameProfileFrame( void ) {
	int64_t frame = 0;
	int s;
	if ( !s_spatialProfile->integer )
		return;
	for ( s = 0; s < SPG_COUNT; s++ ) {
		sp_gameProfile.us[s] += sp_gameNow[s];
		sp_gameProfile.max[s] = MAX( sp_gameProfile.max[s], (int)sp_gameNow[s] );
		frame += sp_gameNow[s];
		sp_gameNow[s] = 0;
	}
	sp_gameProfile.frameUs += frame;
	sp_gameProfile.frameMax = MAX( sp_gameProfile.frameMax, (int)frame );
	sp_gameProfile.frames++;
}
static cvar_t		*s_ambientRadius;
static cvar_t		*s_ambientOneShots;
static cvar_t		*s_ambientSizes;
static cvar_t		*s_globalSpeakersLocal;
static cvar_t		*s_steamAudioLib;
static cvar_t		*s_hrtfFile;
static cvar_t		*s_hrtfInterpolation;
static cvar_t		*s_hrtfRenderer;
cvar_t		*s_occlusion;
cvar_t		*s_occlusionStrength;
cvar_t		*s_occlusionMaxLoss;
cvar_t		*s_occlusionMovers;
static cvar_t		*s_spatialThread;
static cvar_t		*s_spatialDriver;
static cvar_t		*s_spatialTestLateCallback;
static cvar_t		*s_spatialPeriod;
static cvar_t		*s_pathing;
static cvar_t		*s_pathingGain;
static cvar_t		*s_pathingRender;
static cvar_t		*s_pathingSpacing;
static cvar_t		*s_limiter;
static cvar_t		*s_reflections;
static cvar_t		*s_reflectionGain;
static cvar_t		*s_reflectionDecoder;
static cvar_t		*s_reflectionEngine;
static cvar_t		*s_reflectionDecayScale;
static cvar_t		*s_reflectionTail;
static cvar_t		*s_reflectionTailHighDecay;
static cvar_t		*s_reflectionTailLevel;
static cvar_t		*s_pathingEngine;
static cvar_t		*s_reflectionType;
static cvar_t		*s_reflectionRays;
static cvar_t		*s_reflectionDuration;
static cvar_t		*s_reflectionOrder;
static cvar_t		*s_reflectionEarlyTime;
static cvar_t		*s_reflectionBlock;
static cvar_t		*s_reflectionBounces;
static cvar_t		*s_reflectionInterval;
static cvar_t		*s_reflectionEmbree;
static cvar_t		*s_reflectionSources;
static cvar_t		*s_reflectionEarly;
static cvar_t		*s_imageSourceMaxPaths;
static cvar_t		*s_imageSourceEdge;
static cvar_t		*s_imageSourceFade;
static cvar_t		*s_imageSourceMaxTaps;
static cvar_t		*s_reflectionFill;
static cvar_t		*s_reflectionFillMaxTaps;
static cvar_t		*s_reflectionFillDirection;
static cvar_t		*s_reflectionEarlyTone;
static cvar_t		*s_reflectionEarlyLevel;
static cvar_t		*s_imageSourceOrder;
static cvar_t		*s_imageSourceMinArea;
static cvar_t		*s_imageSourceInterval;
static cvar_t		*s_imageSourceHandOver;
static cvar_t		*s_airAbsorption;
static cvar_t		*s_dopplerOneShot;
static cvar_t		*s_nearField;
static cvar_t		*s_nearFieldMaxBoost;
extern cvar_t		*s_khz;
extern cvar_t		*s_show;


// =======================================================================
// Resampling (load time only)
// =======================================================================

static float	*sp_rsPoly;				// [phases][taps]
static int		sp_rsPhases, sp_rsTaps, sp_rsHalf;
static int		sp_rsIn = -1, sp_rsOut = -1;

static int SP_Gcd( int a, int b ) {
	while ( b ) {
		const int t = a % b;
		a = b;
		b = t;
	}
	return a;
}


/*
================
SP_BuildPolyphase

Kaiser-windowed sinc filter bank for inRate -> outRate (snd_sinc.c). For
a rational ratio in/out = M/L every output sample falls on one of L
fractional input positions, so the filter is precomputed per position
("phase") and each output sample is a plain dot product. Rows are
normalised to unity DC gain. Downsampling widens the kernel so the cutoff
follows the output Nyquist.
================
*/
static void SP_BuildPolyphase( int inRate, int outRate ) {
	const double scale = ( outRate < inRate ) ? (double)outRate / inRate : 1.0;
	const double fc = 0.97 * scale;		// cutoff relative to the input Nyquist frequency
	int L;

	if ( sp_rsPoly && sp_rsIn == inRate && sp_rsOut == outRate )
		return;

	L = outRate / SP_Gcd( inRate, outRate );
	sp_rsPhases = ( L > SP_RS_MAXPHASES ) ? SP_RS_MAXPHASES : L;
	sp_rsHalf = (int)ceil( SP_RS_HALFWIDTH / scale );
	sp_rsTaps = sp_rsHalf * 2;

	free( sp_rsPoly );
	sp_rsPoly = malloc( sp_rsPhases * sp_rsTaps * sizeof( float ) );
	SND_SincTable( sp_rsPoly, sp_rsPhases, sp_rsHalf, fc, SP_RS_BETA );

	sp_rsIn = inRate;
	sp_rsOut = outRate;
}


/*
================
SP_Resample

in: interleaved floats at inRate. out: interleaved shorts at outRate.
================
*/
static void SP_Resample( const float *in, int inFrames, int channels, int inRate, int outRate, short *out, int outFrames ) {
	float *padded;
	int o, c, j;

	SP_BuildPolyphase( inRate, outRate );

	// zero padding on both sides removes all bounds checks from the inner loop
	padded = calloc( ( inFrames + sp_rsTaps + 2 ) * channels, sizeof( float ) );
	Com_Memcpy( padded + sp_rsHalf * channels, in, inFrames * channels * sizeof( float ) );

	for ( o = 0; o < outFrames; o++ ) {
		const long long num = (long long)o * inRate;
		int centre = (int)( num / outRate );
		int phase = (int)( (double)( num % outRate ) * sp_rsPhases / outRate + 0.5 );
		const float *row;
		const float *src;

		if ( phase >= sp_rsPhases ) {
			phase = 0;
			centre++;
		}
		row = sp_rsPoly + phase * sp_rsTaps;
		// padded index of input sample (centre - half + 1) is centre + 1
		src = padded + ( centre + 1 ) * channels;

		for ( c = 0; c < channels; c++ ) {
			float acc = 0.0f;
			int s;
			for ( j = 0; j < sp_rsTaps; j++ )
				acc += row[j] * src[j * channels + c];
			s = (int)lrintf( acc * 32767.0f );
			if ( s > 32767 ) s = 32767;
			else if ( s < -32768 ) s = -32768;
			out[o * channels + c] = (short)s;
		}
	}

	free( padded );
}

// =======================================================================
// Sound effects
// =======================================================================

static unsigned int SP_HashName( const char *name ) {
	unsigned int hash = 0;
	int i;
	for ( i = 0; name[i]; i++ ) {
		char c = tolower( name[i] );
		if ( c == '.' ) break;
		if ( c == '\\' ) c = '/';
		hash += (unsigned int)c * ( i + 119 );
	}
	return hash & ( SP_SFX_HASH - 1 );
}


static qboolean SP_LoadSfx( spSfx_t *sfx ) {
	snd_info_t info;
	byte *data;
	float *pcm;
	int i, n, outFrames;

	data = S_CodecLoad( sfx->name, &info );
	if ( !data )
		return qfalse;

	if ( ( info.width != 1 && info.width != 2 ) || info.channels < 1 || info.channels > 2 || info.samples <= 0 ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: %s: unsupported format (%d channels, %d bytes per sample)\n",
			sfx->name, info.channels, info.width );
		Hunk_FreeTempMemory( data );
		return qfalse;
	}

	n = info.samples * info.channels;
	pcm = malloc( n * sizeof( float ) );
	for ( i = 0; i < n; i++ ) {
		if ( info.width == 2 )
			pcm[i] = ((short *)( data + info.dataofs ))[i] * ( 1.0f / 32768.0f );
		else
			pcm[i] = ( (int)( data + info.dataofs )[i] - 128 ) * ( 1.0f / 128.0f );
	}
	Hunk_FreeTempMemory( data );

	outFrames = (int)( (double)info.samples * dma.speed / info.rate );
	if ( outFrames < 1 )
		outFrames = 1;

	sfx->data = malloc( outFrames * info.channels * sizeof( short ) );
	sfx->frames = outFrames;
	sfx->channels = info.channels;

	if ( info.rate == dma.speed ) {
		for ( i = 0; i < n; i++ )
			sfx->data[i] = (short)lrintf( pcm[i] * 32767.0f );
	} else {
		SP_Resample( pcm, info.samples, info.channels, info.rate, dma.speed, sfx->data, outFrames );
	}

	free( pcm );
	return qtrue;
}


static spSfx_t *SP_FindSfx( const char *name ) {
	unsigned int hash;
	spSfx_t *sfx;
	int i;

	if ( !name || !name[0] ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Sound name is empty\n" );
		return NULL;
	}
	if ( strlen( name ) >= MAX_QPATH ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Sound name is too long: %s\n", name );
		return NULL;
	}
	if ( name[0] == '*' ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Tried to load player sound directly: %s\n", name );
		return NULL;
	}

	hash = SP_HashName( name );
	for ( sfx = sp_sfxHash[hash]; sfx; sfx = sfx->hashNext ) {
		if ( !Q_stricmp( sfx->name, name ) )
			return sfx;
	}

	if ( sp_numSfx >= SP_MAX_SFX ) {
		Com_Error( ERR_FATAL, "SP_FindSfx: out of sfx slots" );
	}

	i = sp_numSfx++;
	sfx = &sp_sfx[i];
	Com_Memset( sfx, 0, sizeof( *sfx ) );
	Q_strncpyz( sfx->name, name, sizeof( sfx->name ) );
	sfx->hashNext = sp_sfxHash[hash];
	sp_sfxHash[hash] = sfx;

	if ( !SP_LoadSfx( sfx ) ) {
		Com_DPrintf( S_COLOR_YELLOW "WARNING: couldn't load sound: %s\n", sfx->name );
		sfx->defaultSound = qtrue;
	}

	return sfx;
}


static void SP_FreeAllSfx( void ) {
	int i;
	for ( i = 0; i < sp_numSfx; i++ ) {
		free( sp_sfx[i].data );
	}
	Com_Memset( sp_sfx, 0, sizeof( sp_sfx ) );
	Com_Memset( sp_sfxHash, 0, sizeof( sp_sfxHash ) );
	sp_numSfx = 0;
}

/*
================
SP_PlaceProbes

Pathing probes for the level in the collision map: on a grid of
s_pathingSpacing, one a little above every walkable floor in each column
(every storey, not just the top one), where a player could stand.
================
*/
#define SP_PROBE_HEIGHT		40.0f		// above the floor (about ear height)
#define SP_PROBE_STEP		16.0f		// when working down through solid
#define SP_MAX_PROBES		16384

static void SP_PlaceProbes( spGeometry_t *geom ) {
	const float spacing = s_pathingSpacing->value;
	vec3_t mins, maxs, p, end;
	trace_t tr;
	float x, y, z;
	int n = 0;

	if ( CM_NumInlineModels() <= 0 )
		return;
	CM_ModelBounds( 0, mins, maxs );
	geom->probes = malloc( SP_MAX_PROBES * sizeof( vec3_t ) );
	geom->probeSpacing = spacing;
	geom->levelChecksum = CM_Checksum();

	for ( x = mins[0] + 0.5f * spacing; x < maxs[0]; x += spacing ) {
		for ( y = mins[1] + 0.5f * spacing; y < maxs[1]; y += spacing ) {
			z = maxs[2] - 1.0f;
			while ( z > mins[2] && n < SP_MAX_PROBES ) {
				vec3_t probe, up;
				VectorSet( p, x, y, z );
				if ( CM_PointContents( p, 0 ) & CONTENTS_SOLID ) {
					z -= SP_PROBE_STEP;		// work down through the brush
					continue;
				}
				VectorSet( end, x, y, mins[2] - 1.0f );
				CM_BoxTrace( &tr, p, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
				if ( tr.fraction >= 1.0f || tr.allsolid )
					break;
				z = tr.endpos[2] - 1.0f;	// next time, below this floor
				if ( tr.plane.normal[2] < 0.7f || ( tr.surfaceFlags & SURF_SKY ) )
					continue;				// too steep to stand on
				VectorCopy( tr.endpos, probe );
				probe[2] += SP_PROBE_HEIGHT;
				// room to stand, and inside the level (the void outside has no cluster)
				VectorCopy( tr.endpos, up );
				up[2] += 1.0f;
				CM_BoxTrace( &tr, up, probe, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
				if ( tr.fraction < 1.0f || tr.startsolid )
					continue;
				if ( CM_LeafCluster( CM_PointLeafnum( probe ) ) < 0 )
					continue;
				VectorCopy( probe, geom->probes[n] );
				n++;
			}
		}
	}
	if ( n >= SP_MAX_PROBES )
		Com_Printf( S_COLOR_YELLOW "pathing: stopped at %i probes; raise s_pathingSpacing\n", n );
	geom->numProbes = n;
}


// =======================================================================
// The level being played
// =======================================================================

static int		sp_levelSalt;				// s_levelKeyTest: as if the map's checksum changed

/*
The level being played, as every level-change path goes by it: "" until the
client is primed, so that a level loading or left is no level.
*/
static const char *SP_LevelName( void ) {
	return ( cls.state >= CA_PRIMED && cl.mapname[0] ) ? cl.mapname : "";
}

/*
What tells one level from another (#159): its name with the map's checksum,
"" for none. A new gamestate goes from CL_ParseGamestate to CL_InitCGame in
one frame, so the client never drops below CA_PRIMED, and another build of a
map under the same name changes only the checksum. Every user that builds
something for a level (the speakers, the reflections and image sources, the
engine's pathing, the rooms) keeps the key it built for and rebuilds when it
changes. The checksum is always the loaded collision map's: a test command
that names another map (s_reflectionBorrowTest, s_reflectionTest) gets that
map's name with it, which still tells the two apart by name. The returned
string lasts until the next call.
*/
static const char *SP_LevelKeyOf( const char *name ) {
	static char key[MAX_QPATH + 16];
	if ( !name || !name[0] )
		return "";
	Com_sprintf( key, sizeof( key ), "%s#%08x", name, (unsigned int)( CM_Checksum() + sp_levelSalt ) );
	return key;
}

static const char *SP_LevelKey( void ) {
	return SP_LevelKeyOf( SP_LevelName() );
}


// =======================================================================
// The engine's own pathing graph (#87, snd_pathing.c)
// =======================================================================

static char		sp_pathMap[MAX_QPATH];		// the level of the engine's graph
static char		sp_pathKey[MAX_QPATH + 16];	// and its key (SP_LevelKey)

static const char *SP_PathGraphName( const char *bspName ) {
	char base[MAX_QPATH];
	COM_StripExtension( COM_SkipPath( (char *)bspName ), base, sizeof( base ) );
	return va( "spatial/%s.graph", base );
}

#define SP_PATH_BAKE_MS		2		// main thread's time per frame for baking the graph
#define SP_PATH_SEARCHES	4		// slots searched per frame, at most

static int		sp_pathSearches, sp_pathsFound;		// since the start, for s_info
static int64_t	sp_pathSearchUs;

static qboolean SP_EnginePathing( void ) {
	return s_pathing->integer && !Q_stricmp( s_pathingEngine->string, "engine" );
}

// reflections asked of the engine's own late tail (#17), which needs no Steam Audio
static qboolean SP_TailReflections( void ) {
	return s_reflections->integer && !Q_stricmp( s_reflectionEngine->string, "engine" );
}

// reflections asked of Steam Audio, with its library given
static qboolean SP_SteamReflections( void ) {
	return s_reflections->integer && s_steamAudioLib->string[0] && !SP_TailReflections();
}

static qboolean SP_SlotsActive( void ) {
	return sp_reflActive || sp_tailActive || SP_EnginePathing();
}

// the level loaded, as a path in the game's file system, into map; "" if none
static void SP_LoadedMap( char *map, int size ) {
	if ( cl.mapname[0] )
		Q_strncpyz( map, cl.mapname, size );
	else if ( Cvar_VariableString( "mapname" )[0] )
		Com_sprintf( map, size, "maps/%s.bsp", Cvar_VariableString( "mapname" ) );
	else
		map[0] = '\0';
}

/*
The engine's graph for the level map, from the probes of SP_PlaceProbes and
its saved bake if there is one. Main thread; the level's collision map must
be loaded.
*/
static void SP_PathSetLevel( const char *map ) {
	spGeometry_t probes;
	void *cache = NULL;
	int size;

	Q_strncpyz( sp_pathMap, map, sizeof( sp_pathMap ) );
	Q_strncpyz( sp_pathKey, SP_LevelKeyOf( map ), sizeof( sp_pathKey ) );
	Com_Memset( &probes, 0, sizeof( probes ) );
	SP_PlaceProbes( &probes );
	size = FS_ReadFile( SP_PathGraphName( map ), &cache );
	PTH_SetLevel( (const vec3_t *)probes.probes, probes.numProbes, probes.levelChecksum, cache, size > 0 ? size : 0 );
	if ( cache )
		FS_FreeFile( cache );
	free( probes.probes );
}

// saves a finished bake of the graph, once
static void SP_PathSaveBake( void ) {
	int size;
	byte *bake = PTH_TakeBake( &size );
	if ( bake ) {
		FS_WriteFile( SP_PathGraphName( sp_pathMap ), bake, size );
		free( bake );
		Com_Printf( "pathing graph: %s, %s, saved\n", sp_pathMap, PTH_Describe() );
	}
}

/*
The engine's graph for the level map, baked now if it isn't saved (the test
commands). Main thread.
*/
static void SP_PathGraphForLevel( const char *map ) {
	if ( Q_stricmp( SP_LevelKeyOf( map ), sp_pathKey ) || !PTH_Ready() )
		SP_PathSetLevel( map );
	while ( PTH_Baking() )
		PTH_Bake( 1000 );
	SP_PathSaveBake();
	Com_Printf( "pathing graph: %s, %s\n", map, PTH_Describe() );
}

/*
Keeps the engine's graph on the level being played and bakes it a slice per
frame. Main thread, without the mixer's lock (the graph is the main
thread's).
*/
static void SP_PathUpdateLevel( void ) {
	const char *want = SP_LevelName();
	if ( !SP_EnginePathing() || !want[0] )
		return;
	if ( Q_stricmp( SP_LevelKey(), sp_pathKey ) )
		SP_PathSetLevel( want );
	// video capture isn't played live, and keeps its sound repeatable: baked at once
	if ( !PTH_Ready() && PTH_Bake( CL_VideoRecording() ? 0x7fffffff : SP_PATH_BAKE_MS ) )
		SP_PathSaveBake();
}

/*
Searches the paths of the slots with pathing input, each every
s_reflectionInterval ms of sound and at most SP_PATH_SEARCHES a frame, and
fades the paths of the others. A slot opened again for another sound is
searched at once, whenever its last search was (#302). Main thread, under
the mixer's lock.

Video capture starts the render clock wherever live play left it, which
depends on how long the engine and the level took to start: input fed, or a
search made, before the capture started counts as none, and the rotation
starts afresh, so the capture's searches don't depend on that time (#284).
Live play keeps its schedule. A slot that has had no pathing input since it
opened has none to search for (havePathFed): its lastPathFed of 0 is a real
clock value too, as snd_restart starts the clock at 0 again (#318).

That holds for a capture started with the demo, as the tests do (+demo
+video), before any slot is in use. A capture started in the middle of play
still takes over what live play left: the slots in use, their path voices,
and the paths pushed by the frame the capture starts in, which searches
before sp_capturing is set.

The doors' and platforms' fade steps by the game's clock, which steps by the
fixed frame time during capture. Its first step after the capture starts is
none, as #284 does for the searches, so it doesn't take the time since a
frame of live play (#318). That too holds for a capture started with the
demo, which has no frame with the graph between: one started in the middle
of play has taken the step of the frame it starts in from live play's clock.
*/
static int		sp_gamePathSearched[SP_REFL_SLOTS];	// game side: render clock of each slot's last search
static unsigned	sp_gamePathOpens[SP_REFL_SLOTS];	// and its opens then: a slot opened since for another sound is searched at once (#302)
static int		sp_gamePathNext;					// game side: the slot the next frame's searches start from
static int		sp_gameMoverClock;					// game side: cls.realtime of the movers' last fade step
static qboolean	sp_gameMoverClockSet;				// sp_gameMoverClock is set: its next step is none without it
static int		sp_captureMoverSteps;				// the movers' fade steps since the capture started, for s_info
static double	sp_captureMoverSeconds;				// and the time they stepped, in all

// a render clock from before the capture started (SP_PathSearch)
static qboolean SP_BeforeCapture( int t ) {
	return sp_capturing && t - sp_captureFrame < 0;
}

static void SP_PathSearch( void ) {
	const spSlotView_t *view = SP_SlotView();
	const int mixtime = view->mixtime;
	const int hold = dma.speed;		// a second after a slot's last pathing input
	const int interval = s_reflectionInterval->integer * dma.speed / 1000;
	const qboolean on = SP_EnginePathing() && PTH_Ready() && !Q_stricmp( sp_pathKey, SP_LevelKey() );
	pthPath_t paths[PTH_MAX_PATHS];
	spCmd_t cmd;
	int i, k, searched = 0;

	if ( on ) {
		// the doors and platforms, as the occlusion poses them (#277), on the
		// game's clock
		static spPoseSet_t poses;
		const float seconds = sp_gameMoverClockSet ? Com_Clamp( 0.0f, 1.0f, ( cls.realtime - sp_gameMoverClock ) * 0.001f ) : 0.0f;
		sp_gameMoverClock = cls.realtime;
		sp_gameMoverClockSet = qtrue;
		if ( sp_capturing ) {
			sp_captureMoverSteps++;
			sp_captureMoverSeconds += seconds;
		}
		if ( s_occlusionMovers->integer )
			SP_MoverPoses( &poses );
		PTH_UpdateMovers( s_occlusionMovers->integer ? &poses : NULL, seconds );
	}

	cmd.type = SPC_PATHS;
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		const int s = ( sp_gamePathNext + i ) % SP_REFL_SLOTS;
		const spSlotState_t *slot = &view->slots[s];
		const int since = mixtime - sp_gamePathSearched[s];
		const qboolean wanted = on && slot->used && slot->havePathFed && mixtime - slot->lastPathFed < hold && !SP_BeforeCapture( slot->lastPathFed );
		cmd.u.paths.slot = s;
		if ( !wanted ) {
			if ( slot->playing ) {
				cmd.u.paths.n = 0;
				SP_Push( &cmd );
			}
			continue;
		}
		if ( searched >= SP_PATH_SEARCHES || ( slot->opens == sp_gamePathOpens[s]
			&& since < interval && since >= 0 && !SP_BeforeCapture( sp_gamePathSearched[s] ) ) )
			continue;
		{
			const int64_t t0 = Sys_Microseconds();
			const int found = PTH_FindPaths( sp_gameListener.origin, slot->origin, paths, PTH_MAX_PATHS );
			sp_pathSearchUs += Sys_Microseconds() - t0;
			cmd.u.paths.n = found;
			for ( k = 0; k < found; k++ ) {
				VectorCopy( paths[k].arrival, cmd.u.paths.arrival[k] );
				Com_Memcpy( cmd.u.paths.gain[k], paths[k].gain, sizeof( cmd.u.paths.gain[k] ) );
			}
			if ( !SP_Push( &cmd ) )
				break;		// the queue is full: no more searches this frame, as each would be thrown away; this slot's comes next frame
			sp_pathSearches++;
			sp_pathsFound += found;
		}
		sp_gamePathSearched[s] = mixtime;
		sp_gamePathOpens[s] = slot->opens;
		searched++;
	}
	sp_gamePathNext = ( sp_gamePathNext + 1 ) % SP_REFL_SLOTS;
}

// the slots' path voices, on this mix's renderer and bus
static void SP_PathVoicesInit( void ) {
	int i;
	// the voices now, with the mixer thread stopped: SPC_PATHS sets the paths
	// on the mixer thread, where the renderer must not make voices
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		PTHV_Init( &sp_refl[i].paths, sp_renderer, sp_bus, (float)dma.speed );
		PTHV_CreateVoices( &sp_refl[i].paths );
	}
}

static void SP_PathVoicesFree( void ) {
	int i;
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		PTHV_Free( &sp_refl[i].paths );
}

static const char *SP_PathCacheName( const char *bspName ) {
	char base[MAX_QPATH];
	COM_StripExtension( COM_SkipPath( (char *)bspName ), base, sizeof( base ) );
	return va( "spatial/%s.paths", base );
}


/*
Saves pathing bakes as they finish, so the next visit loads them. Main thread.
*/
static void SP_PathingSaveBakes( void ) {
	char name[MAX_QPATH];
	byte *data;
	int size;

	if ( !sp_reflActive )
		return;
	if ( SPH_PathingTakeCache( name, sizeof( name ), &data, &size ) ) {
		FS_WriteFile( SP_PathCacheName( name ), data, size );
		Com_Printf( "pathing: baked %s, saved as %s\n", name, SP_PathCacheName( name ) );
		free( data );
	}
	sp_pathReady = SPH_PathingReady();
}


// s_reflectionEarly imagesource, with the reflections on: s_reflections
// turns every reflection off, the image sources' included
static qboolean SP_ImageAsked( void ) {
	return s_reflections->integer && !Q_stricmp( s_reflectionEarly->string, "imagesource" );
}

// asked for, where the image sources can run
static qboolean SP_ImageWanted( void ) {
	return SP_ImageActive() && SP_ImageAsked();
}

// what plays the early reflections when the image sources don't
static const char *SP_EarlyInstead( void ) {
	return sp_reflActive ? "Steam Audio's" : "none";
}

// s_imageSourceHandOver: SPH_IMAGES_KEEP or SPH_IMAGES_CUT
static int SP_ImageHandOver( void ) {
	if ( !Q_stricmp( s_imageSourceHandOver->string, "cut" ) )
		return SPH_IMAGES_CUT;
	if ( Q_stricmp( s_imageSourceHandOver->string, "keep" ) && s_imageSourceHandOver->modified )
		Com_Printf( S_COLOR_YELLOW "s_imageSourceHandOver: %s is neither keep nor cut; keep plays\n", s_imageSourceHandOver->string );
	s_imageSourceHandOver->modified = qfalse;
	return SPH_IMAGES_KEEP;
}


/*
Keeps the reflection scene, the image sources' level and the rooms' scene
(#189) on the level being played. Main thread. Waits for the client to have
the level's collision map (for the pathing probes). The image sources' level
is built only while they are wanted, and let go when they are not; the
rooms' only while the engine's tail plays.
*/
static void SP_ReflUpdateLevel( const char *override ) {
	const char *want = override ? override : SP_LevelName();
	const qboolean images = SP_ImageWanted();
	char key[MAX_QPATH + 16];
	qboolean newRefl, newImages, newRooms;
	spGeometry_t *geom;

	Q_strncpyz( key, SP_LevelKeyOf( want ), sizeof( key ) );
	newRefl = sp_reflActive && Q_stricmp( key, sp_reflKey );
	newImages = images && Q_stricmp( key, sp_imageKey );
	newRooms = sp_tailActive && Q_stricmp( key, SP_RoomLevel() );
	if ( !images && sp_imageMap[0] ) {
		SP_ImageSetLevel( NULL, 0.0f );
		SP_FillSetLevel( NULL );
		sp_imageMap[0] = '\0';
		sp_imageKey[0] = '\0';
	}
	if ( !newRefl && !newImages && !newRooms )
		return;
	geom = want[0] ? SP_LoadMapGeometry( want ) : NULL;
	if ( newRooms )
		SP_RoomSetLevel( geom, key );		// the engine's tail's rooms trace its triangles (#189)
	if ( newImages ) {
		// the image sources build their faces and hierarchy from it now (#16)
		SP_ImageSetLevel( geom, s_imageSourceMinArea->value * SND_UNITS_PER_METRE * SND_UNITS_PER_METRE );
		SP_FillSetLevel( geom );		// and the early fill its tracer's scene (#212)
		Q_strncpyz( sp_imageMap, want, sizeof( sp_imageMap ) );
		Q_strncpyz( sp_imageKey, key, sizeof( sp_imageKey ) );
	}
	if ( !newRefl ) {
		SP_FreeGeometry( geom );
		return;
	}
	Q_strncpyz( sp_reflMap, want, sizeof( sp_reflMap ) );
	Q_strncpyz( sp_reflKey, key, sizeof( sp_reflKey ) );
	if ( want[0] ) {
		if ( geom && s_pathing->integer ) {
			void *cache;
			const int size = FS_ReadFile( SP_PathCacheName( want ), &cache );
			SP_PlaceProbes( geom );
			if ( size > 0 ) {
				geom->pathCache = malloc( size );
				Com_Memcpy( geom->pathCache, cache, size );
				geom->pathCacheSize = size;
				FS_FreeFile( cache );
			}
		}
		sp_pathReady = qfalse;
		if ( geom )
			Com_Printf( "reflections: %s, %i triangles, %i faces, %i visibility clusters, %i pathing probes%s\n", want, geom->numTris,
				geom->numFaces, geom->vis.numClusters, geom->numProbes, geom->pathCache ? "" : geom->numProbes ? " (baking)" : "" );
		else
			Com_Printf( S_COLOR_YELLOW "reflections: no usable geometry in %s\n", want );
		SPH_ReflectionsSetGeometry( geom );
	} else {
		SPH_ReflectionsSetGeometry( NULL );
	}
}


/*
================
SP_ImageDest

Where the image sources' taps go (#16), from s_reflectionEarly, with the
reflections on (SP_ImageAsked), and what the backend has: the order-5 bus
of hoa5, or the order-3 early reflections
decoded by MagLS (of Steam Audio's reflections at s_reflectionOrder 3, or
of the engine's tail). With Steam Audio's reflections and
s_imageSourceHandOver cut they need its early part (s_reflectionOrder 3),
which they replace. Game side; why is set when they are asked for and
can't play.
================
*/
static int SP_ImageDest( const char **why ) {
	*why = NULL;
	if ( Q_stricmp( s_reflectionEarly->string, "imagesource" ) )
		return SP_IMAGE_OFF;
	if ( !SP_ImageAsked() ) {
		*why = "they need s_reflections 1";
		return SP_IMAGE_OFF;
	}
	if ( !SP_ImageActive() ) {
		*why = "they need s_hrtfRenderer hoa5, or MagLS tables (s_hrtfData) with Steam Audio's reflections at s_reflectionOrder 3 or with s_reflectionEngine engine";
		return SP_IMAGE_OFF;
	}
	if ( !s_spatialHRTF->integer ) {
		*why = "they need s_spatialHRTF 1";
		return SP_IMAGE_OFF;
	}
	if ( sp_reflActive && SPH_ReflectionsEarlyOrder() <= 0 && SP_ImageHandOver() == SPH_IMAGES_CUT ) {
		*why = "Steam Audio's reflections have no early part to hand over (s_reflectionOrder 3, s_reflectionEarlyTime below s_reflectionDuration), "
			"so s_imageSourceHandOver cut can't";
		return SP_IMAGE_OFF;
	}
	if ( sp_renderer == &sr_hoa5 && sp_bus )
		return SP_IMAGE_HOA5;
	if ( sp_reflActive && sp_reflDecode.earlyBus && !Q_stricmp( s_reflectionDecoder->string, "magls" ) )
		return SP_IMAGE_EARLY3;
	if ( sp_tailActive && sp_reflDecode.earlyBus )
		return SP_IMAGE_EARLY3;		// over the engine's tail (#17)
	*why = sp_tailActive ? "they need s_hrtfRenderer hoa5, or HRTF tables with an order-3 decoder (s_hrtfData)"
		: "they need s_hrtfRenderer hoa5, or s_reflectionDecoder magls";
	return SP_IMAGE_OFF;
}


/*
================
SP_HRTFMode

How the direct sound is rendered, for s_info and the test commands.
================
*/
static const char *SP_HRTFMode( void ) {
	if ( !sp_renderer || !s_spatialHRTF->integer )
		return "stereo pan";
	if ( sp_renderer == &sr_steamAudio )
		return va( "HRTF, %s interpolation", s_hrtfInterpolation->string );
	return va( "HRTF, %s renderer", sp_renderer->name );
}


// =======================================================================
// Music and raw samples (game side)
// =======================================================================

/*
Where streamed audio starts again after it stopped (sp_rawEnd behind the
render clock). The mixer thread may be mixing the block at now, reading the
ring from there: start after it, and publish the start so that the block
between is silent rather than a previous lap's samples.
*/
static int SP_RawRestart( int now ) {
	const int start = sp_threadRunning ? now + sp_block : now;
	// published before the new sp_rawEnd: the render side never reads the
	// gap before start, which still holds an earlier lap of the ring
	Snd_AtomicSet( &sp_rawStart, start );
	return start;
}

static void SP_RawSamples( int samples, int rate, int width, int n_channels, const byte *data, float volume ) {
	const double step = (double)rate / dma.speed;
	const int now = SP_MixTimeNow();
	int i, end, dropped = 0;

	if ( !sp_started || sp_muted )
		return;

	end = Snd_AtomicGet( &sp_rawEnd );
	if ( end - now < 0 ) {
		end = SP_RawRestart( now );
		sp_rawFrac = 0.0;
		sp_rawPrev[0] = sp_rawPrev[1] = 0.0f;
	}

	// streaming linear interpolation between the previous and the current input frame
	for ( i = 0; i < samples; i++ ) {
		float cur[2];
		if ( width == 2 ) {
			cur[0] = ((const short *)data)[i * n_channels] * ( 1.0f / 32768.0f );
			cur[1] = ( n_channels == 2 ) ? ((const short *)data)[i * 2 + 1] * ( 1.0f / 32768.0f ) : cur[0];
		} else {
			cur[0] = ( (int)data[i * n_channels] - 128 ) * ( 1.0f / 128.0f );
			cur[1] = ( n_channels == 2 ) ? ( (int)data[i * 2 + 1] - 128 ) * ( 1.0f / 128.0f ) : cur[0];
		}
		cur[0] *= volume;
		cur[1] *= volume;

		while ( sp_rawFrac < 1.0 ) {
			const float f = (float)sp_rawFrac;
			// a full ring: the render side may still read the slot
			if ( end - now < SP_RAW_FRAMES ) {
				float *dst = sp_raw[end & ( SP_RAW_FRAMES - 1 )];
				dst[0] = sp_rawPrev[0] + f * ( cur[0] - sp_rawPrev[0] );
				dst[1] = sp_rawPrev[1] + f * ( cur[1] - sp_rawPrev[1] );
				end++;
			} else {
				dropped++;
			}
			sp_rawFrac += step;
		}
		sp_rawFrac -= 1.0;
		sp_rawPrev[0] = cur[0];
		sp_rawPrev[1] = cur[1];
	}
	Snd_AtomicSet( &sp_rawEnd, end );

	if ( dropped ) {
		Com_DPrintf( "S_RawSamples: overflowed, dropped %i frames\n", dropped );
	}
}


static void SP_StopBackgroundTrack( void ) {
	if ( !sp_music )
		return;
	S_CodecCloseStream( sp_music );
	sp_music = NULL;
	Snd_AtomicSet( &sp_rawEnd, 0 );
	Snd_AtomicSet( &sp_rawStart, 0 );
}


static void SP_OpenBackgroundStream( const char *filename ) {
	if ( sp_music ) {
		S_CodecCloseStream( sp_music );
		sp_music = NULL;
	}
	sp_music = S_CodecOpenStream( filename );
	if ( !sp_music ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: couldn't open music file %s\n", filename );
	}
}


static void SP_StartBackgroundTrack( const char *intro, const char *loop ) {
	if ( !intro )
		intro = "";
	if ( !loop || !loop[0] )
		loop = intro;
	Com_DPrintf( "S_StartBackgroundTrack( %s, %s )\n", intro, loop );

	if ( !*intro ) {
		SP_StopBackgroundTrack();
		return;
	}
	Q_strncpyz( sp_musicLoop, loop, sizeof( sp_musicLoop ) );
	SP_OpenBackgroundStream( intro );
}


static void SP_UpdateBackgroundTrack( void ) {
	byte raw[30000];
	const int now = SP_MixTimeNow();

	if ( !sp_music || s_musicVolume->value == 0.0f )
		return;

	if ( Snd_AtomicGet( &sp_rawEnd ) - now < 0 )
		Snd_AtomicSet( &sp_rawEnd, SP_RawRestart( now ) );

	while ( Snd_AtomicGet( &sp_rawEnd ) - now < SP_RAW_AHEAD ) {
		const int frameBytes = sp_music->info.width * sp_music->info.channels;
		int fileSamples = ( SP_RAW_AHEAD - ( Snd_AtomicGet( &sp_rawEnd ) - now ) ) * sp_music->info.rate / dma.speed;
		int fileBytes, r;

		if ( fileSamples <= 0 )
			return;
		fileBytes = fileSamples * frameBytes;
		if ( fileBytes > (int)sizeof( raw ) ) {
			fileBytes = sizeof( raw ) - sizeof( raw ) % frameBytes;
		}

		r = S_CodecReadStream( sp_music, fileBytes, raw );
		if ( r > 0 ) {
			SP_RawSamples( r / frameBytes, sp_music->info.rate, sp_music->info.width,
				sp_music->info.channels, raw, s_musicVolume->value );
		} else if ( sp_musicLoop[0] ) {
			SP_OpenBackgroundStream( sp_musicLoop );
			if ( !sp_music )
				return;
		} else {
			SP_StopBackgroundTrack();
			return;
		}
	}
}

// =======================================================================
// soundInterface_t implementation (game side)
// =======================================================================

// push mode: the render side takes what was just published, so it sees
// every call in order, as one shared lock gave
static void SP_Flush( void ) {
	if ( !sp_threadRunning )
		SP_Drain();
}


// the render side has finished the slot's last sound, or never had one
static qboolean SP_ChannelBusy( int i ) {
	const int seq = sp_gameChannels[i].seq;
	return seq && seq != Snd_AtomicGet( &sp_chanDone[i] );
}


static void SP_GameStopAll( void ) {
	int i;
	for ( i = 0; i < MAX_CHANNELS; i++ )
		sp_gameChannels[i].seq = 0;
	for ( i = 0; i < MAX_GENTITIES; i++ ) {
		sp_gameEntities[i].active = qfalse;
		sp_gameEntities[i].kill = qfalse;
	}
	Snd_AtomicSet( &sp_rawEnd, 0 );
	Snd_AtomicSet( &sp_rawStart, 0 );
}


static void SP_StopAll( void ) {
	spCmd_t cmd;
	SP_GameStopAll();
	cmd.type = SPC_STOP_ALL;
	SP_Push( &cmd );
	SP_Flush();
}


// the render side stopped everything itself (its clocks wrapped)
static void SP_CheckRestart( void ) {
	const int resets = Snd_AtomicGet( &sp_resets );
	if ( resets != sp_resetsSeen ) {
		sp_resetsSeen = resets;
		SP_GameStopAll();
	}
}


/*
================
SP_SyncSettings

Sends the cvars the render side uses when they changed, ahead of the
commands that follow, so each is mixed with the values of the time it was
made.
================
*/
static void SP_SyncSettings( void ) {
	spSettings_t s;
	spCmd_t cmd;

	Com_Memset( &s, 0, sizeof( s ) );
	s.volume = s_volume->value;
	s.hrtf = s_spatialHRTF->integer != 0;
	s.testsound = s_testsound->integer != 0;
	s.limiter = s_limiter->integer != 0;
	s.reflSources = s_reflectionSources->integer;
	s.reflBounces = s_reflectionBounces->integer;
	s.reflInterval = s_reflectionInterval->integer;
	s.reflGain = s_reflectionGain->value;
	s.reflMagLS = !Q_stricmp( s_reflectionDecoder->string, "magls" );
	s.reflTail = sp_tailActive;
	s.tailDecay = s_reflectionDecayScale->value;
	s.tailHighDecay = s_reflectionTailHighDecay->value;
	s.tailLevel = s_reflectionTailLevel->value;
	s.enginePathing = SP_EnginePathing();
	s.slotsActive = sp_reflActive || sp_tailActive || s.enginePathing;
	s.pathing = ( s.enginePathing ? PTH_Ready() : sp_pathReady ) && s_pathing->integer;
	s.pathingGain = s_pathingGain->value;
	// "source" renders each slot's path as a point source through an HRTF
	// voice (with s_spatialHRTF), "ambisonic" at order 1 with the reflections
	s.pathSource = s_spatialHRTF->integer && !Q_stricmp( s_pathingRender->string, "source" );
	s.glide = s_spatialGlide->integer;
	s.profile = s_spatialProfile->integer != 0;
	{
		const char *why;
		isSettings_t is;
		s.imageDest = SP_ImageDest( &why );
		s.imageFade = s_imageSourceFade->value;
		s.imageMaxTaps = s_imageSourceMaxTaps->integer;
		// the early fill (#212): over the engine's tail, with the image sources
		s.fill = s_reflectionFill->integer && s.reflTail && s.imageDest && SP_FillActive();
		s.fillMaxTaps = s_reflectionFillMaxTaps->integer;
		s.fillOrder3 = s_reflectionFillDirection->integer == 2;		// #344
		// the early part's tone and strength, the image sources' and the fill's (#275)
		SP_EarlyGains( s_reflectionEarlyTone->value, s_reflectionEarlyLevel->value, s.earlyGain );
		// 1 leaves out the specular paths the image sources play; 2 plays the whole field
		SP_FillSetSettings( s_reflectionRays->integer, s_reflectionBounces->integer, s_reflectionFill->integer == 2 ? 0 : s_imageSourceOrder->integer,
			s_reflectionFillDirection->integer );
		s.imageHandOver = SP_ImageHandOver();
		if ( s_reflectionEarly->modified ) {
			// with the reflections off (the pan and hrtf profiles) there's
			// nothing to warn about, now that imagesource is the default
			// (#340); s_info still says why
			if ( why && s_reflections->integer )
				Com_Printf( S_COLOR_YELLOW "s_reflectionEarly imagesource: the image sources don't play (%s); early reflections: %s\n", why, SP_EarlyInstead() );
			s_reflectionEarly->modified = qfalse;
		}
		// the worker's
		Com_Memset( &is, 0, sizeof( is ) );
		is.order = s_imageSourceOrder->integer;
		is.window = SP_ImageWindow() * SND_SPEED_OF_SOUND * SND_UNITS_PER_METRE;
		is.fromEmission = qfalse;		// Steam Audio's responses start at the direct sound (measured, #16)
		is.edge = s_imageSourceEdge->value;
		is.maxPaths = s_imageSourceMaxPaths->integer;
		is.vis = qtrue;
		SP_ImageSetSettings( &is, s_imageSourceInterval->integer );
	}
	s.ambientRadius = s_ambientRadius->value;
	s.airAbsorption = s_airAbsorption->integer != 0;
	s.dopplerOneShot = s_dopplerOneShot->integer != 0;
	s.nearField = s_nearField->integer != 0;
	s.nearFieldMaxBoost = s_nearFieldMaxBoost->value;

	if ( sp_settingsValid && !memcmp( &s, &sp_settingsSent, sizeof( s ) ) )
		return;
	cmd.type = SPC_SETTINGS;
	cmd.u.settings = s;
	if ( SP_Push( &cmd ) ) {
		sp_settingsSent = s;
		sp_settingsValid = qtrue;
	}
}


// the loop set as of now, and the snapshot out to the render side
static void SP_PublishSnapshot( void ) {
	spSnapshot_t *b = &sp_snapBuild;
	int i;

	b->numLoops = sp_gameLoopsHigh;
	for ( i = 0; i < sp_gameLoopsHigh; i++ ) {
		const spGameEntity_t *g = &sp_gameEntities[i];
		b->live[i].active = g->active;
		b->live[i].doppler = g->doppler;
		b->live[i].dopplerScale = g->dopplerScale;
	}
	{
		spSnapshot_t *out = SP_TripleBack( &sp_snapLink );
		// what the render side reads of it: the fixed part and the loops in use
		Com_Memcpy( out, b, (size_t)( (byte *)&b->loops[0] - (byte *)b ) );
		Com_Memcpy( out->loops, b->loops, sp_gameLoopsHigh * sizeof( b->loops[0] ) );
		Com_Memcpy( out->live, b->live, sp_gameLoopsHigh * sizeof( b->live[0] ) );
	}
	SP_TriplePublish( &sp_snapLink );
}


static void S_Spatial_ClearSoundBuffer( void ) {
	if ( !sp_started )
		return;
	SP_StopAll();
	// the device ring holds what was mixed ahead: the drive clears it
	Snd_AtomicSet( &sp_clearRingAsks, ++sp_clearRingAsked );
	if ( !sp_threadRunning )
		SP_DriveClearRing();
}


static void S_Spatial_StopAllSounds( void ) {
	if ( !sp_started )
		return;
	SP_StopBackgroundTrack();
	S_Spatial_ClearSoundBuffer();
}


/*
================
SP_OneShotSpeaker

The map's one-shot target_speaker that a one-shot sound at at is (#159):
played at the speaker, when the map triggers it or on the cgame's timer,
with the speaker's sound; NULL for none, or with on (s_ambientOneShots) 0.
Such a sound takes the speakers' width, as the loops do (SP_SpeakerSize);
its level stays the classic one-shot level, SP_MASTER_VOL. Game side.
================
*/
static const spkSpeaker_t *SP_OneShotSpeaker( const vec3_t at, const spSfx_t *sfx, qboolean on ) {
	if ( !on )
		return NULL;
	SPK_SetMap( SP_LevelName(), SP_LevelKey() );
	return SPK_Match( SPK_ONESHOT, at, sfx->name );
}


/*
================
SP_SpeakerSize

The size a map speaker's sound plays at (#159 item 3): with s_ambientSizes,
the speaker's own (its entity's radius key, or its sound's measured size,
SPK_SizeOf); 0 for s_ambientRadius, which the render side reads live. Game
side.
================
*/
static float SP_SpeakerSize( float speakerSize ) {
	return s_ambientSizes->integer ? speakerSize : 0.0f;
}


/*
================
SP_GlobalSpeakerSound

Whether a sound plays local (#155) as one of the map's global
target_speakers' (spawnflags 4, #159): head-locked as before, and nothing to
the reflections. The cgame plays them on the listener's entity on CHAN_AUTO,
as if from the player's head (EV_GLOBAL_SOUND), so they are known by the
sound alone. Narration (SP_NARRATION, q3dm0's intro_*) is always local, as
the announcer is; the rest (drones, klaxons, a gong: atmosphere) only with
atmosphere (s_globalSpeakersLocal). The powerups' global pickup and respawn
sounds aren't speakers', and play as before. Game side.
================
*/
#define SP_NARRATION	"sound/feedback/"		// a global speaker's sound in here is narration

static qboolean SP_GlobalSpeakerSound( int entityNum, int entchannel, const vec3_t origin, const spSfx_t *sfx, qboolean atmosphere ) {
	if ( origin || entityNum != sp_gameListener.entnum || entchannel != CHAN_AUTO )
		return qfalse;
	if ( !atmosphere && Q_stricmpn( sfx->name, SP_NARRATION, (int)strlen( SP_NARRATION ) ) )
		return qfalse;
	SPK_SetMap( SP_LevelName(), SP_LevelKey() );
	return SPK_HasSound( SPK_GLOBAL, sfx->name );
}


/*
================
SP_StartSound

local: started by S_StartLocalSound. A local sound (#155) plays head-locked
and sends nothing to the reflections: the UI's and the announcer's (also
CHAN_ANNOUNCER through S_StartSound), CHAN_LOCAL_SOUND's (hit beeps, chat),
and any sound started with no level loaded (the menus). The listener's own
sounds in the world, on its other channels, keep their reflections. A global
speaker's sound can play local too, and a one-shot speaker's wide (#159).
================
*/
static void SP_StartSound( const vec3_t origin, int entityNum, int entchannel, sfxHandle_t sfxHandle, qboolean local ) {
	spGameChannel_t *ch;
	spOcclState_t occl;
	spSfx_t *sfx;
	spCmd_t cmd;
	int i, oldest, chosen, startTime, inplay, allowed;

	if ( !sp_started || sp_muted )
		return;

	if ( !origin && ( entityNum < 0 || entityNum >= MAX_GENTITIES ) ) {
		Com_Error( ERR_DROP, "S_StartSound: bad entitynum %i", entityNum );
	}
	if ( sfxHandle < 0 || sfxHandle >= sp_numSfx ) {
		Com_Printf( S_COLOR_YELLOW "S_StartSound: handle %i out of range\n", sfxHandle );
		return;
	}

	sfx = &sp_sfx[sfxHandle];
	if ( !sfx->data )
		return;

	SP_CheckRestart();
	SP_SyncSettings();

	if ( s_show->integer == 1 ) {
		Com_Printf( "%i : %s\n", SP_MixTimeNow(), sfx->name );
	}

	startTime = Snd_AtomicGet( &sp_pubSoundtime );

	// the same entity starting the same sound twice in one frame only makes it louder
	if ( entityNum != ENTITYNUM_WORLD ) {
		for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
			if ( SP_ChannelBusy( i ) && ch->sfx == sfx && ch->entnum == entityNum && ch->allocTime == startTime ) {
				sfx->lastTimeUsed = startTime;
				return;
			}
		}
	}

	// limit duplication of the same sound on one entity
	allowed = ( entityNum == sp_gameListener.entnum ) ? 16 : 8;
	inplay = 0;
	for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
		if ( SP_ChannelBusy( i ) && ch->sfx == sfx && ch->entnum == entityNum ) {
			if ( startTime - ch->allocTime < 20 ) {
				return;
			}
			inplay++;
		}
	}
	if ( inplay > allowed ) {
		return;
	}

	sfx->lastTimeUsed = startTime;

	// find a free channel, otherwise steal the oldest, preferring sounds
	// from the same entity and never the listener's own or announcer sounds
	chosen = -1;
	for ( i = 0; i < MAX_CHANNELS; i++ ) {
		if ( !SP_ChannelBusy( i ) ) {
			chosen = i;
			break;
		}
	}
	if ( chosen == -1 ) {
		oldest = startTime;
		for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
			if ( ch->entnum != sp_gameListener.entnum && ch->entnum == entityNum && ch->allocTime - oldest < 0 && ch->entchannel != CHAN_ANNOUNCER ) {
				oldest = ch->allocTime;
				chosen = i;
			}
		}
		if ( chosen == -1 ) {
			for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
				if ( ch->entnum != sp_gameListener.entnum && ch->allocTime - oldest < 0 && ch->entchannel != CHAN_ANNOUNCER ) {
					oldest = ch->allocTime;
					chosen = i;
				}
			}
		}
		if ( chosen == -1 && sp_gameChannels[0].entnum == sp_gameListener.entnum ) {
			for ( i = 0, ch = sp_gameChannels; i < MAX_CHANNELS; i++, ch++ ) {
				if ( ch->allocTime - oldest < 0 ) {
					oldest = ch->allocTime;
					chosen = i;
				}
			}
		}
		if ( chosen == -1 ) {
			Com_DPrintf( S_COLOR_YELLOW "S_StartSound: No more channels free for %s\n", sfx->name );
			return;
		}
	}

	Com_Memset( &cmd, 0, sizeof( cmd ) );
	cmd.type = SPC_START;
	cmd.u.start.slot = chosen;
	cmd.u.start.seq = ( sp_startSeq == 0x7fffffff ) ? 1 : sp_startSeq + 1;
	cmd.u.start.sfx = sfx;
	cmd.u.start.entnum = entityNum;
	cmd.u.start.fixedOrigin = origin != NULL;
	VectorCopy( origin ? origin : sp_gameEntities[entityNum].origin, cmd.u.start.origin );
	cmd.u.start.masterVol = SP_MASTER_VOL;
	cmd.u.start.local = local || entchannel == CHAN_ANNOUNCER || entchannel == CHAN_LOCAL_SOUND || !SP_LevelName()[0]
		|| SP_GlobalSpeakerSound( entityNum, entchannel, origin, sfx, s_globalSpeakersLocal->integer != 0 );
	cmd.u.start.headLocked = cmd.u.start.local || entityNum == sp_gameListener.entnum;
	{
		const spkSpeaker_t *speaker = cmd.u.start.headLocked ? NULL : SP_OneShotSpeaker( cmd.u.start.origin, sfx, s_ambientOneShots->integer != 0 );
		cmd.u.start.ambient = speaker != NULL;
		cmd.u.start.ambientSize = speaker ? SP_SpeakerSize( speaker->size ) : 0.0f;
	}

	ch = &sp_gameChannels[chosen];
	occl = ch->occl;
	{
		const int64_t t = s_spatialProfile->integer ? Sys_Microseconds() : 0;
		SP_OcclUpdate( &occl, qtrue, cmd.u.start.headLocked, sp_gameListener.origin, cmd.u.start.origin, cls.realtime, 1000 );
		if ( t )
			SP_Lap( &sp_gameNow[SPG_VOICES], t );
	}
	cmd.u.start.occl = occl.occl;
	if ( !SP_Push( &cmd ) )
		return;

	sp_startSeq = cmd.u.start.seq;
	ch->occl = occl;
	ch->sfx = sfx;
	ch->seq = cmd.u.start.seq;
	ch->allocTime = startTime;
	ch->entnum = entityNum;
	ch->entchannel = entchannel;
	ch->fixedOrigin = origin != NULL;
	ch->local = cmd.u.start.local;
	if ( origin )
		VectorCopy( origin, ch->origin );
	SP_Flush();
}


static void S_Spatial_StartSound( const vec3_t origin, int entityNum, int entchannel, sfxHandle_t sfxHandle ) {
	SP_StartSound( origin, entityNum, entchannel, sfxHandle, qfalse );
}


static void S_Spatial_StartLocalSound( sfxHandle_t sfxHandle, int channelNum ) {
	if ( !sp_started || sp_muted )
		return;
	if ( sfxHandle < 0 || sfxHandle >= sp_numSfx ) {
		Com_Printf( S_COLOR_YELLOW "S_StartLocalSound: handle %i out of range\n", sfxHandle );
		return;
	}
	SP_StartSound( NULL, sp_gameListener.entnum, channelNum, sfxHandle, qtrue );
}


static void S_Spatial_StopLoopingSound( int entityNum ) {
	if ( entityNum < 0 || entityNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "S_StopLoopingSound: bad entitynum %i", entityNum );
	}
	sp_gameEntities[entityNum].active = qfalse;
	sp_gameEntities[entityNum].kill = qfalse;
}


static void S_Spatial_ClearLoopingSounds( qboolean killall ) {
	int i;
	for ( i = 0; i < MAX_GENTITIES; i++ ) {
		if ( killall || sp_gameEntities[i].kill ) {
			S_Spatial_StopLoopingSound( i );
		}
	}
}


static void SP_AddLoop( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfxHandle, qboolean kill, const char *caller ) {
	spGameEntity_t *ent;
	spSfx_t *sfx;

	if ( !sp_started || sp_muted )
		return;
	if ( entityNum < 0 || entityNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "%s: bad entitynum %i", caller, entityNum );
	}
	if ( sfxHandle < 0 || sfxHandle >= sp_numSfx ) {
		Com_Printf( S_COLOR_YELLOW "%s: handle %i out of range\n", caller, sfxHandle );
		return;
	}
	sfx = &sp_sfx[sfxHandle];
	if ( !sfx->data || sfx->frames <= 0 ) {
		Com_Error( ERR_DROP, "%s has length 0", sfx->name );
	}

	ent = &sp_gameEntities[entityNum];
	VectorCopy( origin, ent->origin );
	VectorCopy( velocity, ent->velocity );
	ent->sfx = sfx;
	ent->active = qtrue;
	ent->kill = kill;
	ent->doppler = qfalse;
	ent->dopplerScale = 1.0f;
	if ( entityNum >= sp_gameLoopsHigh )
		sp_gameLoopsHigh = entityNum + 1;
	// its renderer voice, made here so the render side never allocates
	if ( !ent->voice )
		ent->voice = SP_NewVoice( sp_bus );

	// classic doppler model for fast-moving loops (projectiles)
	if ( kill && s_doppler->integer && VectorLengthSquared( velocity ) > 0.0f ) {
		vec3_t out;
		float lena, lenb;
		lena = DistanceSquared( sp_gameEntities[sp_gameListener.entnum].origin, ent->origin );
		VectorAdd( ent->origin, ent->velocity, out );
		lenb = DistanceSquared( sp_gameEntities[sp_gameListener.entnum].origin, out );
		if ( lena > 0.0f ) {
			ent->dopplerScale = lenb / ( lena * 100.0f );
			if ( ent->dopplerScale > 1.0f ) {
				ent->doppler = qtrue;
				if ( ent->dopplerScale > MAX_DOPPLER_SCALE )
					ent->dopplerScale = MAX_DOPPLER_SCALE;
			}
		}
	}
}


/*
================
SP_MatchSpeaker

Whether an entity's loop is one of the map's looping speakers (#92), by its
origin and sound, so that a mod whose cgame plays them through
S_AddLoopingSound (CPMA) gets the speakers' level and width too. Checked
again when the loop's sound or origin changes, or the map's list does.
================
*/
static qboolean SP_MatchSpeaker( spGameEntity_t *ent ) {
	const int generation = SPK_SetMap( SP_LevelName(), SP_LevelKey() );
	if ( ent->matchGeneration != generation || ent->matchSfx != ent->sfx || !VectorCompare( ent->matchOrigin, ent->origin ) ) {
		const spkSpeaker_t *speaker = SPK_Match( SPK_LOOP, ent->origin, ent->sfx->name );
		ent->matched = speaker != NULL;
		ent->matchSize = speaker ? speaker->size : 0.0f;
		ent->matchGeneration = generation;
		ent->matchSfx = ent->sfx;
		VectorCopy( ent->origin, ent->matchOrigin );
	}
	return ent->matched;
}


static void S_Spatial_AddLoopingSound( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfxHandle ) {
	SP_AddLoop( entityNum, origin, velocity, sfxHandle, qtrue, "S_AddLoopingSound" );
}


static void S_Spatial_AddRealLoopingSound( int entityNum, const vec3_t origin, const vec3_t velocity, sfxHandle_t sfxHandle ) {
	SP_AddLoop( entityNum, origin, velocity, sfxHandle, qfalse, "S_AddRealLoopingSound" );
}


static void S_Spatial_UpdateEntityPosition( int entityNum, const vec3_t origin ) {
	if ( entityNum < 0 || entityNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "S_UpdateEntityPosition: bad entitynum %i", entityNum );
	}
	VectorCopy( origin, sp_gameEntities[entityNum].origin );
}


/*
================
The voices' timed retraces (#196)

Each live voice is traced again 1/SP_OCCL_RATE s after its last trace, by
the game's clock, so the traces don't follow the device period. A frame's
retraces are bounded, the most overdue first, and the rest wait a frame or
two:
- by twice the frame's share of the voices' rate (SP_OCCL_BUDGET): voices
  that started together fall due together, so one frame could trace them
  all and the next none. Each is next due a period after its own trace, so
  once spread they stay spread;
- by SP_OCCL_MAX_RATE retraces a second over all voices: in a busy fight
  each voice is traced less often instead of each frame tracing more.
A voice's first trace (a sound that starts, a loop the render side doesn't
play yet) is outside the budget, and a frame may always retrace
SP_OCCL_BUDGET_MIN. After a long frame (a hitch, a load) the budget covers
the time it took, so every voice due may be traced at once.
At 125 fps that is at most 16 a frame. With 20 ms frames (video capture at
50 fps) the share covers every voice, and the rate 40 a frame, more than
the four demo ever has due at once (1,200 a second changed its goldens),
so nothing waits there.
================
*/
#define SP_OCCL_BUDGET		2			// a frame's retraces: at most this many times its share of the voices' rate
#define SP_OCCL_MAX_RATE	2000		// and at most this many a second over all voices
#define SP_OCCL_BUDGET_MIN	2			// but at least this many a frame

typedef struct {
	spOcclState_t	*os;
	const float		*source;
	spOccl_t		*out;			// where the snapshot takes it from
	int				age;
	int				order;
} spOcclDue_t;

static spOcclDue_t	sp_occlDue[MAX_CHANNELS + MAX_GENTITIES];

// a voice on the schedule: listed if it is due
static int SP_OcclAddDue( int n, spOcclState_t *os, const float *source, spOccl_t *out ) {
	const int age = SP_OcclDue( os, cls.realtime, 1000 );
	if ( age >= 0 ) {
		spOcclDue_t *d = &sp_occlDue[n];
		d->os = os;
		d->source = source;
		d->out = out;
		d->age = age;
		d->order = n;
		return n + 1;
	}
	return n;
}

// the most overdue first, then in listing order
static int QDECL SP_OcclDueCompare( const void *a, const void *b ) {
	const spOcclDue_t *x = a, *y = b;
	if ( x->age != y->age )
		return y->age - x->age;
	return x->order - y->order;
}

// due: voices listed; voices: those with occlusion, including loops traced
// fresh this frame; ms: since the last frame
static void SP_OcclRetrace( int due, int voices, int ms ) {
	int budget = SP_OCCL_BUDGET_MIN, i;
	if ( ms > 0 ) {
		const int share = ( SP_OCCL_BUDGET * voices * MIN( ms, 1000 ) * SP_OCCL_RATE + 999 ) / 1000;
		const int most = ( SP_OCCL_MAX_RATE * MIN( ms, 1000 ) + 999 ) / 1000;
		budget = MAX( budget, MIN( share, most ) );
	}
	if ( due > budget ) {
		qsort( sp_occlDue, due, sizeof( sp_occlDue[0] ), SP_OcclDueCompare );
		due = budget;
	}
	for ( i = 0; i < due; i++ ) {
		spOcclDue_t *d = &sp_occlDue[i];
		SP_OcclTrace( d->os, sp_gameListener.origin, d->source, cls.realtime );
		*d->out = d->os->occl;
	}
}


// the engine tail's room model (s_reflectionTail) and the live reflections'
// settings it may trace with (#216)
static void SP_TailModel( void ) {
	spRoomSettings_t rs;
	rs.rays = s_reflectionRays->integer;
	rs.bounces = s_reflectionBounces->integer;
	rs.duration = s_reflectionDuration->value;
	rs.threads = 0;			// the rooms' choice
	if ( !SP_RoomSetModel( s_reflectionTail->string, &rs ) && s_reflectionTail->modified )
		Com_Printf( S_COLOR_YELLOW "s_reflectionTail: no model \"%s\": the room estimate plays\n", s_reflectionTail->string );
	s_reflectionTail->modified = qfalse;
}


/*
================
S_Spatial_Respatialize

The listener's pose, where every playing sound is and what occludes it, as
one snapshot for the render side, which places the voices from it.
================
*/
static void S_Spatial_Respatialize( int entityNum, const vec3_t head, vec3_t axis[3], int inwater ) {
	spSnapshot_t *b = &sp_snapBuild;
	spCmd_t cmd;
	int i, ms, timed = 0, due = 0;
	int64_t t;

	if ( !sp_started || sp_muted )
		return;
	if ( entityNum < 0 || entityNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "S_Respatialize: bad entitynum %i", entityNum );
	}

	SP_CheckRestart();
	SP_SyncSettings();
	t = s_spatialProfile->integer ? Sys_Microseconds() : 0;
	SP_UpdateMovers();
	if ( t ) t = SP_Lap( &sp_gameNow[SPG_MOVERS], t );

	// each update's targets are reached over the time since the previous
	// update (cls.realtime steps by the fixed frame time during capture, so
	// demo renders stay repeatable); after a longer gap, over one block
	ms = cls.realtime - sp_respatializeTime;
	sp_respatializeTime = cls.realtime;
	sp_glideSpanNext = ( s_spatialGlide->integer && ms > 0 && ms <= SP_GLIDE_SNAP_MS ) ? ms * dma.speed / 1000 : 0;
	b->updateSpan = ( ms > 0 && ms <= 1000 ) ? ms * dma.speed / 1000 : 0;

	sp_gameListener.entnum = entityNum;
	VectorCopy( head, sp_gameListener.origin );
	VectorCopy( axis[0], sp_gameListener.axis[0] );
	VectorCopy( axis[1], sp_gameListener.axis[1] );
	VectorCopy( axis[2], sp_gameListener.axis[2] );

	b->respatSeq = ++sp_respatSeq;
	b->listener = sp_gameListener;
	b->glideSpan = sp_glideSpanNext;
	SP_MoverPoses( &b->movers );

	for ( i = 0; i < MAX_CHANNELS; i++ ) {
		spGameChannel_t *ch = &sp_gameChannels[i];
		spChanInput_t *in = &b->chans[i];
		if ( !SP_ChannelBusy( i ) ) {
			in->seq = 0;
			continue;
		}
		in->seq = ch->seq;
		VectorCopy( ch->fixedOrigin ? ch->origin : sp_gameEntities[ch->entnum].origin, in->origin );
		in->headLocked = ch->local || ch->entnum == entityNum;
		if ( !SP_OcclOff( &ch->occl, in->headLocked ) ) {
			timed++;
			due = SP_OcclAddDue( due, &ch->occl, in->origin, &in->occl );
		}
		in->occl = ch->occl.occl;
	}

	for ( i = 0; i < sp_gameLoopsHigh; i++ ) {
		spGameEntity_t *ent = &sp_gameEntities[i];
		spLoopInput_t *in = &b->loops[i];
		if ( !ent->active ) {
			in->sfx = NULL;
			continue;
		}
		in->sfx = ent->sfx;
		// a map speaker by the call baseq3's cgame plays them with, or by the map's entities
		in->mapSpeaker = !ent->kill || SP_MatchSpeaker( ent );
		// its size, when the map's entities have it (the match is cached)
		in->size = ( in->mapSpeaker && s_ambientSizes->integer && SP_MatchSpeaker( ent ) ) ? SP_SpeakerSize( ent->matchSize ) : 0.0f;
		in->voice = ent->voice;
		VectorCopy( ent->origin, in->origin );
		// the render side starts a loop afresh unless it plays this sound
		// already: traced now; otherwise on the schedule
		if ( !SP_OcclOff( &ent->occl, qfalse ) ) {
			timed++;
			if ( Snd_AtomicGet( &sp_loopPlaying[i] ) != 1 + (int)( ent->sfx - sp_sfx ) )
				SP_OcclTrace( &ent->occl, sp_gameListener.origin, ent->origin, cls.realtime );
			else
				due = SP_OcclAddDue( due, &ent->occl, ent->origin, &in->occl );
		}
		in->occl = ent->occl.occl;
	}
	SP_OcclRetrace( due, timed, ms );

	SP_PublishSnapshot();
	cmd.type = SPC_RESPATIALIZE;
	cmd.u.seq = sp_respatSeq;
	SP_Push( &cmd );
	SP_Flush();
	if ( t ) t = SP_Lap( &sp_gameNow[SPG_VOICES], t );

	// the engine's paths from the listener's new place
	SP_PathSearch();
	if ( t ) t = SP_Lap( &sp_gameNow[SPG_PATHS], t );
	// and the rooms of the slots that are new or moved, for the engine's tail
	if ( sp_tailActive ) {
		SP_TailModel();
		SP_RoomUpdate( SP_LevelKey(), sp_gameListener.origin );
		SP_FillUpdate();		// the early fill's traces, here only without the sound worker (#253) or under capture (#347)
	}
	SP_Flush();
	if ( t )
		SP_Lap( &sp_gameNow[SPG_ROOMS], t );
}


/*
================
SP_MixAhead

Frames mixed ahead of the playback position: s_spatialMixAhead, or with 0
the measured value for the mixer in use.
================
*/
/*
Steam Audio's reflections heavier than the reflections profile (s_profile:
2048 rays, 8 bounces, 1.0 s, every 100 ms, 12 sources), convolved in the
mix block (s_reflectionBlock 0). Their fills run past a device period (#90:
reflections-high took up to 172% of a 256-frame period on the four demo),
which the device callback can't absorb and the mix-ahead can. In the lane
(#14) the convolution is off the callback, which then keeps up (#114).
*/
static qboolean SP_SteamReflections( void );

/*
The lane's block (s_reflectionBlock, #14), 0 for none: with Steam Audio's
reflections, a block no smaller than the mix block. Decided at start, after
the mix block.
*/
static int SP_LaneBlock( void ) {
	int block;
	if ( !SP_SteamReflections() || s_reflectionBlock->integer <= 0 )
		return 0;
	block = s_reflectionBlock->integer;
	if ( block != 256 && block != 512 ) {
		Com_Printf( S_COLOR_YELLOW "s_reflectionBlock: %i is not 0, 256 or 512, using 512\n", block );
		block = 512;
	}
	return block >= sp_block ? block : 0;
}

static qboolean SP_ReflectionsHeavy( void ) {
	if ( !SP_SteamReflections() || s_reflectionBlock->integer > 0 )
		return qfalse;
	return s_reflectionRays->integer > 2048 || s_reflectionBounces->integer > 8 || s_reflectionDuration->value > 1.0f
		|| s_reflectionInterval->integer < 100 || s_reflectionSources->integer > 12;
}


static int SP_MixAhead( void ) {
	// the thread's value while capture or a test command has it stopped
	// auto mixing ahead because the callback can't keep up (#90): fills that
	// long need the main thread's lead on the mixer thread too
	const float seconds = s_spatialMixAhead->value > 0.0f ? s_spatialMixAhead->value
		: ( sp_threadWanted && sp_autoPush == SP_AUTO_PULL ? SP_MIX_AHEAD_THREAD : SP_MIX_AHEAD_MAIN );
	return (int)( seconds * dma.speed );
}


static void SP_StartThread( void ) {
	if ( sp_threadRunning || ( !sp_pullWanted && !sp_threadWanted ) )
		return;
	if ( dma.stopped && dma.stopped() ) {
		// the device went away or is to be restarted: the driver does that
		// on this thread (PipeWire reconnects only from the thread that
		// opened the stream), with the render side here meanwhile (SP_Pump)
		if ( !sp_pullSuspended )
			Com_Printf( "spatial: the sound device stopped, mixing on the main thread until it plays again\n" );
		sp_pullSuspended = qtrue;
		return;
	}
	if ( sp_pullSuspended )
		Com_Printf( "spatial: the sound device plays again, %s\n", sp_pullWanted ? "rendering in its callback" : "mixing on the mixer thread" );
	sp_pullSuspended = qfalse;
	if ( sp_pullWanted ) {
		SP_PullStart();
		sp_pullRunning = sp_threadRunning = qtrue;
		return;
	}
	if ( !sp_threadWanted )
		return;
	Snd_AtomicSet( &sp_threadQuit, 0 );
	sp_threadRunning = Snd_ThreadStart( &sp_thread, SP_MixerThread );
	if ( !sp_threadRunning ) {
		Com_Printf( S_COLOR_YELLOW "spatial: couldn't start the mixer thread, mixing on the main thread\n" );
		sp_threadWanted = qfalse;
		Snd_AtomicSet( &sp_mixAheadFrames, SP_MixAhead() );
	}
}


static void SP_StopThread( void ) {
	if ( !sp_threadRunning )
		return;
	if ( sp_pullRunning ) {
		SP_PullStop();
		sp_pullRunning = sp_threadRunning = qfalse;
		return;
	}
	Snd_AtomicSet( &sp_threadQuit, 1 );
	Snd_ThreadJoin( &sp_thread );
	sp_threadRunning = qfalse;
}


/*
================
SP_ApplyHRTFInterpolation

Hands s_hrtfInterpolation to the HRTF provider. Game side.
================
*/
static void SP_ApplyHRTFInterpolation( void ) {
	const char *v = s_hrtfInterpolation->string;
	if ( Q_stricmp( v, "nearest" ) && Q_stricmp( v, "bilinear" ) )
		Com_Printf( S_COLOR_YELLOW "s_hrtfInterpolation: \"%s\" is neither nearest nor bilinear, using bilinear\n", v );
	SPH_SetInterpolation( !Q_stricmp( v, "nearest" ) );
	s_hrtfInterpolation->modified = qfalse;
}


// the render side's statistics as last published
static spStats_t sp_statsLatest;	// cleared at init: no last session's underruns
static const spStats_t *SP_Stats( void ) {
	const spStats_t *s = SP_TripleTake( &sp_statsLink );
	if ( s )
		sp_statsLatest = *s;
	return &sp_statsLatest;
}


static void S_Spatial_Update( int msec ) {
	const spStats_t *stats;
	int64_t t;
	int i;

	if ( !sp_started || sp_muted )
		return;

	SP_CheckRestart();
	if ( s_hrtfInterpolation->modified )
		SP_ApplyHRTFInterpolation();

	if ( s_show->integer == 2 ) {
		int total = 0;
		for ( i = 0; i < MAX_CHANNELS; i++ ) {
			if ( SP_ChannelBusy( i ) ) {
				const spOccl_t *o = &sp_gameChannels[i].occl.occl;
				Com_Printf( "%.1f/%.1f/%.1f dB %s\n", o->loss[0], o->loss[1], o->loss[2], sp_gameChannels[i].sfx->name );
				total++;
			}
		}
		// loops: "map (call)" from S_AddRealLoopingSound (target_speaker in
		// baseq3's cgame), "map (entities)" from S_AddLoopingSound at one of the
		// map's speakers (#92), "entity" otherwise; with the width that
		// s_ambientRadius gives
		for ( i = 0; i < sp_gameLoopsHigh; i++ ) {
			const spLoopInput_t *in = &sp_snapBuild.loops[i];
			if ( sp_gameEntities[i].active && in->sfx ) {
				const float dist = Distance( in->origin, sp_gameListener.origin );
				Com_Printf( "loop %i %s: dist %.0f width %.0f %s\n", i,
					!in->mapSpeaker ? "entity" : sp_gameEntities[i].kill ? "map (entities)" : "map (call)", dist,
					RAD2DEG( SP_Width( in->mapSpeaker ? s_ambientRadius->value : 0.0f, dist ) ), in->sfx->name );
				total++;
			}
		}
		Com_Printf( "----(%i)---- mixed: %i\n", total, SP_MixTimeNow() );
	}

	// loading a level's geometry and placing its probes, and baking the
	// engine's pathing graph, take a while; the mixer thread keeps playing
	// meanwhile
	t = s_spatialProfile->integer ? Sys_Microseconds() : 0;
	SP_ReflUpdateLevel( NULL );
	SP_PathingSaveBakes();
	SP_PathUpdateLevel();
	// the map's speakers follow the level, and are dropped between levels, so
	// that a level of the same name (another server's build) is read anew
	SPK_SetMap( SP_LevelName(), SP_LevelKey() );
	SPH_PathingSetEnabled( s_pathing->integer != 0 );
	if ( t ) t = SP_Lap( &sp_gameNow[SPG_LEVEL], t );

	// the loop set and the settings as of now, for the next blocks
	SP_SyncSettings();
	SP_PublishSnapshot();
	SP_Flush();

	if ( CL_VideoRecording() ) {
		// render on this thread, in step with the capture, so it is repeatable
		if ( !sp_capturing ) {
			spCmd_t cmd;
			SP_StopThread();
			SP_Drain();			// what the thread left in the queue, before the boundary
			cmd.type = SPC_CAPTURE_START;
			SP_Push( &cmd );
			SP_Flush();
			SP_ImageSetCapture( qtrue );		// the image sources' passes in step with the mix (#347)
			SP_FillSetCapture( qtrue );			// and the early fill's traces (#347)
			sp_capturing = qtrue;
			sp_captureFrame = Snd_AtomicGet( &sp_pubMixtime );
			sp_gamePathNext = 0;		// the path searches' rotation starts afresh (SP_PathSearch)
			sp_gameMoverClockSet = qfalse;		// and the movers' fade takes no step from live play's clock
			sp_captureMoverSteps = 0;
			sp_captureMoverSeconds = 0.0;
		}
		SPH_ReflectionsSetSync( qtrue );
		if ( t ) t = Sys_Microseconds();
		SP_UpdateBackgroundTrack();
		if ( t ) t = SP_Lap( &sp_gameNow[SPG_MUSIC], t );
		SP_WriteVideoFrame();
		if ( t )
			SP_Lap( &sp_gameNow[SPG_PUMP], t );
		SP_GameProfileFrame();
		return;
	}
	if ( sp_capturing ) {
		// their workers take them up again
		SP_ImageSetCapture( qfalse );
		SP_FillSetCapture( qfalse );
	}
	sp_capturing = qfalse;
	SPH_ReflectionsSetSync( qfalse );
	// a callback that stopped, a device asking to be restarted (WASAPI), or
	// a stream to reconnect (PipeWire) with the mixer thread or the callback:
	// the render side comes back here, and SP_Pump's device position lets
	// the driver restart it
	if ( sp_threadRunning && dma.stopped && dma.stopped() )
		SP_StopThread();
	// after a capture, or a test command that stopped it
	SP_StartThread();
	Snd_AtomicSet( &sp_mixAheadFrames, SP_MixAhead() );

	if ( t ) t = Sys_Microseconds();
	SP_UpdateBackgroundTrack();
	if ( t ) t = SP_Lap( &sp_gameNow[SPG_MUSIC], t );

	Snd_AtomicSet( &sp_pullTestDelay, s_spatialTestLateCallback->integer > 0 ? MIN( s_spatialTestLateCallback->integer, 100000 ) : 0 );
	Snd_AtomicSet( &sp_muteNow, ( !gw_active && !gw_minimized && s_muteWhenUnfocused->integer ) || ( gw_minimized && s_muteWhenMinimized->integer ) );

	if ( !sp_threadRunning )
		SP_Pump();
	if ( t )
		SP_Lap( &sp_gameNow[SPG_PUMP], t );
	SP_GameProfileFrame();

	stats = SP_Stats();
	if ( stats->underruns != sp_underrunsShown ) {
		if ( s_spatialShow->integer )
			Com_Printf( "spatial: underrun %i (%i frames late)\n", stats->underruns, stats->underrunLate );
		sp_underrunsShown = stats->underruns;
	}
	SP_CheckPullLate( stats );
}


/*
s_spatialDriver auto: the device callback starting a period or more late
(stats->pullGaps) SP_LATE_GAPS times within any SP_LATE_WINDOW ms hands
rendering to the mix-ahead (the mixer thread, or this thread) until
snd_restart. Rendering that fits has none: the reflections profile had 0
over the four and bots demos (#6, #90), reflections-high about 1 to 10 a
second. Main thread; never with s_spatialDriver pull. The late starts are
timed when this sees them, once a frame.
*/
#define SP_LATE_WINDOW		10000

static void SP_CheckPullLate( const spStats_t *stats ) {
	const int now = Sys_Milliseconds();
	int n, i;

	if ( !sp_pullRunning || Q_stricmp( s_spatialDriver->string, "auto" ) ) {
		sp_lateCount = 0;
		sp_lateGapsSeen = stats->pullGaps;
		return;
	}
	n = stats->pullGaps - sp_lateGapsSeen;
	sp_lateGapsSeen = stats->pullGaps;
	if ( n <= 0 )
		return;		// none, or s_info restarted the counts
	// the last SP_LATE_GAPS, newest at the end
	for ( ; n > 0; n-- ) {
		if ( sp_lateCount == SP_LATE_GAPS ) {
			for ( i = 1; i < SP_LATE_GAPS; i++ )
				sp_lateTimes[i - 1] = sp_lateTimes[i];
			sp_lateCount--;
		}
		sp_lateTimes[sp_lateCount++] = now;
	}
	if ( sp_lateCount < SP_LATE_GAPS || now - sp_lateTimes[0] > SP_LATE_WINDOW )
		return;
	Com_Printf( S_COLOR_YELLOW "spatial: the device callback ran late %i times in %i s, mixing ahead instead until snd_restart (s_spatialDriver)\n",
		SP_LATE_GAPS, ( now - sp_lateTimes[0] + 999 ) / 1000 );
	SP_StopThread();
	sp_pullWanted = qfalse;
	sp_autoPush = SP_AUTO_LATE;
	SP_StartThread();
	Snd_AtomicSet( &sp_mixAheadFrames, SP_MixAhead() );
}


static void S_Spatial_DisableSounds( void ) {
	S_Spatial_StopAllSounds();
	sp_muted = qtrue;
	Snd_AtomicSet( &sp_idleNow, 1 );
}


static sfxHandle_t S_Spatial_RegisterSound( const char *name, qboolean compressed ) {
	spSfx_t *sfx;

	if ( !sp_started )
		return 0;
	if ( strlen( name ) >= MAX_QPATH ) {
		Com_Printf( "Sound name exceeds MAX_QPATH\n" );
		return 0;
	}

	sfx = SP_FindSfx( name );
	if ( !sfx )
		return 0;
	if ( sfx->defaultSound ) {
		Com_DPrintf( S_COLOR_YELLOW "WARNING: could not find %s - using default\n", sfx->name );
		return 0;
	}
	return sfx - sp_sfx;
}


static void S_Spatial_BeginRegistration( void ) {
	sp_muted = qfalse;
	Snd_AtomicSet( &sp_idleNow, 0 );
	if ( sp_numSfx )
		return;
	// handle 0 is the fallback sound
	S_Spatial_RegisterSound( "sound/feedback/hit.wav", qfalse );
}


/*
================
SP_PrintProfile

s_spatialProfile's times since the last s_info (#148): the render side's per
mix block, and the game side's per frame. Then the game side's restart.
================
*/
static void SP_PrintProfile( const spStats_t *st ) {
	const double blockUs = sp_block * 1e6 / dma.speed;
	int s;

	if ( st->stageBlocks ) {
		Com_Printf( "profile, render side: %i blocks of %i frames (%.0f us), mean / longest us per block, mean share of the block's time\n",
			st->stageBlocks, sp_block, blockUs );
		Com_Printf( "  %-22s %7.1f / %5i  %5.1f%%\n", "whole block", (double)st->blockUs / st->stageBlocks, st->blockMax,
			100.0 * st->blockUs / st->stageBlocks / blockUs );
		for ( s = 0; s < SPS_COUNT; s++ )
			Com_Printf( "  %-22s %7.1f / %5i  %5.1f%%\n", sp_stageNames[s], (double)st->stageUs[s] / st->stageBlocks, st->stageMax[s],
				100.0 * st->stageUs[s] / st->stageBlocks / blockUs );
	} else {
		Com_Printf( "profile, render side: no blocks since the last s_info\n" );
	}
	if ( sp_lane ) {
		// the lane's own timing (#14), as SP_LaneDescribe reads it
		spLaneStats_t ls;
		SP_LaneStats( sp_lane, &ls );
		Com_Printf( "profile, reflection lane (%s): %i blocks of %i frames (%.0f us), mean / longest us per block, mean share of the block's time\n",
			ls.threaded ? "its own thread" : "on the render side, in its stage above", ls.blocks, ls.block, ls.blockUs );
		Com_Printf( "  %-22s %7.1f / %5i  %5.1f%%\n", "lane block", ls.meanUs, ls.maxUs, ls.blockUs > 0.0 ? 100.0 * ls.meanUs / ls.blockUs : 0.0 );
	}
	SP_WorkerDescribe();		// the rooms' jobs and the early fill's traces (#253)
	if ( sp_gameProfile.frames ) {
		const int n = sp_gameProfile.frames;
		Com_Printf( "profile, game side: %i frames, mean / longest us per frame\n", n );
		Com_Printf( "  %-30s %7.1f / %5i\n", "all", (double)sp_gameProfile.frameUs / n, sp_gameProfile.frameMax );
		for ( s = 0; s < SPG_COUNT; s++ )
			Com_Printf( "  %-30s %7.1f / %5i\n", sp_gameStageNames[s], (double)sp_gameProfile.us[s] / n, sp_gameProfile.max[s] );
	}
	Com_Memset( &sp_gameProfile, 0, sizeof( sp_gameProfile ) );
}


static void S_Spatial_SoundInfo( void ) {
	Com_Printf( "----- Sound Info -----\n" );
	if ( !sp_started ) {
		Com_Printf( "sound system not started\n" );
	} else {
		const spStats_t *st;
		if ( !sp_threadRunning )
			SP_PublishStats();		// push mode: this thread mixes, and test commands count too
		st = SP_Stats();
		Com_Printf( "backend: spatial\n" );
		Com_Printf( "HRTF: %s%s%s\n", sp_renderer ? sp_renderer->Describe() : "off",
			( sp_renderer == &sr_steamAudio ) ? va( ", %s interpolation", s_hrtfInterpolation->string ) : "",
			( sp_renderer && !s_spatialHRTF->integer ) ? " (disabled by s_spatialHRTF 0)" : "" );
		if ( SPH_Active() && sp_renderer != &sr_steamAudio )
			Com_Printf( "Steam Audio (reflections): %s\n", SPH_Describe() );
		if ( st->hrtfBlocks )
			Com_Printf( "HRTF cost: %.2f us per voice per block, %.4f%% of a core per voice (%i blocks)\n",
				(double)st->hrtfUs / st->hrtfBlocks, (double)st->hrtfUs / st->hrtfBlocks * dma.speed / sp_block * 1e-4, st->hrtfBlocks );
		if ( st->busBlocks )
			Com_Printf( "HRTF bus cost: %.2f us per block, %.4f%% of a core (%i blocks)\n",
				(double)st->busUs / st->busBlocks, (double)st->busUs / st->busBlocks * dma.speed / sp_block * 1e-4, st->busBlocks );
		Com_Printf( "reflections: %s\n", SPH_ReflectionsDescribe() );
		if ( SP_EnginePathing() ) {
			int i, playing = 0;
			for ( i = 0; i < SP_REFL_SLOTS; i++ )
				playing += SP_SlotView()->slots[i].playing;
			Com_Printf( "pathing: the engine's, %s: %s, %i positions with paths; %i searches (%.0f us each on the main thread), %i paths found\n",
				sp_pathMap[0] ? sp_pathMap : "no level", PTH_Describe(), playing, sp_pathSearches,
				sp_pathSearches ? (double)sp_pathSearchUs / sp_pathSearches : 0.0, sp_pathsFound );
			{
				const pthMoverStats_t *ms = PTH_MoverStats();
				Com_Printf( "pathing: movers (#277): %i blocking, %i links they can cover, %i shut; %i updates (%.1f us each, %i traces); "
					"%i calls, %.1f us each, %i at most\n", ms->movers, ms->candidates, ms->closed, ms->updates,
					ms->updates ? (double)ms->updateUs / ms->updates : 0.0, ms->tests, ms->calls,
					ms->calls ? (double)ms->us / ms->calls : 0.0, (int)ms->maxUs );
			}
			if ( sp_captureMoverSteps )
				Com_Printf( "pathing: the movers' fade in the last capture: %i steps, %.3f s\n", sp_captureMoverSteps, sp_captureMoverSeconds );
		}
		if ( sp_tailActive ) {
			Com_Printf( "reflections: the engine's late tail (#17), decoded by %s\n", ( sp_reflDecode.bus && s_spatialHRTF->integer )
				? va( "MagLS, order %i, %i taps", sp_reflDecoder.order, sp_reflDecoder.taps ) : "stereo from W and Y" );
			SP_RoomInfo();
		}
		if ( SP_ImageActive() ) {
			const char *why;
			const int dest = SP_ImageDest( &why );
			Com_Printf( "early reflections: %s\n", dest == SP_IMAGE_HOA5 ? "image sources, order 5 (hoa5's bus)"
				: dest == SP_IMAGE_EARLY3 ? "image sources, order 3 (the reflections' early part, MagLS)"
				: why ? va( "%s (image sources asked for: %s)", SP_EarlyInstead(), why ) : SP_EarlyInstead() );
			SP_ImageDescribe( st );
		}
		if ( SP_FillActive() ) {
			Com_Printf( "early fill: %s\n", sp_rs.fill ? "on, the tail starting after it" : "off (s_reflectionFill 0, or no image sources)" );
			SP_FillDescribe( st );
		}
		if ( sp_reflActive )
			Com_Printf( "reflections decoded by: %s\n", ( sp_reflDecode.bus && s_spatialHRTF->integer && !Q_stricmp( s_reflectionDecoder->string, "magls" ) )
				? va( "MagLS, order %i, %i taps", sp_reflDecoder.order, sp_reflDecoder.taps ) : "Steam Audio" );
		if ( sp_lane )
			SP_LaneDescribe( sp_lane );
		Com_Printf( "%5d channels\n", dma.channels );
		Com_Printf( "%5d samples\n", dma.samples );
		Com_Printf( "%5d samplebits (%s)\n", dma.samplebits, dma.isfloat ? "float" : "int" );
		Com_Printf( "%5d speed\n", dma.speed );
		Com_Printf( "%5d mix block (frames)\n", sp_block );
		Com_Printf( "%5d mix ahead (frames)%s\n", SP_MixAhead(), s_spatialMixAhead->value > 0.0f ? "" : ", chosen for the mixer in use" );
		Com_Printf( "%5d underruns\n", st->underruns );
		if ( st->leadLast.fills ) {
			const spLeadStats_t *s = &st->leadLast;
			const float ms = 1000.0f / dma.speed;
			Com_Printf( "mix lead, last second: lowest before a fill %i frames (%.1f ms), mean before %.0f, mean after %.0f, "
				"highest after a fill %i frames (%.1f ms); %i fills\n",
				s->minBefore, s->minBefore * ms, s->sumBefore / s->fills, s->sumAfter / s->fills, s->maxAfter, s->maxAfter * ms, s->fills );
			if ( s->stepMax > 0 )
				Com_Printf( "device position: steps of %i-%i frames\n", s->stepMin, s->stepMax );
		}
		if ( s_limiter->integer ) {
			Com_Printf( "limiter: since the last s_info, most gain reduction %.1f dB\n", -20.0f * log10f( st->limMin ) );
		} else {
			Com_Printf( "limiter: off\n" );
		}
		Com_Printf( "distance cues: air absorption %s, one-shot Doppler %s, near field %s\n",
			s_airAbsorption->integer ? "on (ISO 9613-1, 20 C, 50% humidity)" : "off", s_dopplerOneShot->integer ? "on" : "off",
			s_nearField->integer ? va( "on (at most +%g dB)", s_nearFieldMaxBoost->value ) : "off" );
		if ( sp_pullRunning ) {
			// the frames of the last callback; before the first, what the device took
			const int frames = st->pullFrames ? st->pullFrames : ( dma.period > 0 ? dma.period : sp_pullPeriod );
			const double periodUs = frames * 1e6 / dma.speed;
			const double meanUs = st->pullCalls ? (double)st->pullUs / st->pullCalls : 0.0;
			Com_Printf( "mixer: the device callback, period %i frames (%.2f ms), block %i\n", frames, periodUs / 1000.0, sp_block );
			Com_Printf( "callback: %i calls, mean %.0f us (%.1f%% of the period); since the last s_info, longest %i us (%.1f%%); "
				"%i took longer than their period, %i started a period or more late (underruns)\n",
				st->pullCalls, meanUs, periodUs > 0.0 ? 100.0 * meanUs / periodUs : 0.0,
				st->pullUsMax, periodUs > 0.0 ? 100.0 * st->pullUsMax / periodUs : 0.0, st->pullLate, st->pullGaps );
		} else if ( sp_pullSuspended ) {
			Com_Printf( "mixer: main thread while the sound device is stopped; back to %s when it plays again\n",
				sp_pullWanted ? "its callback" : "the mixer thread" );
		} else if ( sp_threadRunning ) {
			Com_Printf( "mixer: own thread; since the last s_info, longest fill %i ms\n", st->fillMax );
		} else {
			Com_Printf( "mixer: main thread\n" );
		}
		if ( sp_autoPush == SP_AUTO_HEAVY )
			Com_Printf( "mixer: s_spatialDriver auto mixes ahead: reflections heavier than s_profile reflections\n" );
		else if ( sp_autoPush == SP_AUTO_LATE )
			Com_Printf( "mixer: s_spatialDriver auto mixes ahead: the device callback ran late, until snd_restart\n" );
		if ( s_spatialProfile->integer )
			SP_PrintProfile( st );
		// the render side restarts these with its next publish
		Snd_AtomicSet( &sp_statsResets, ++sp_statsResetsSent );
		if ( sp_lane )
			SP_LaneRestart( sp_lane );		// after SP_LaneDescribe and the profile have read it
		if ( dma.driver )
			Com_Printf( "Using %s subsystem\n", dma.driver );
		S_PrintOutputLatency();
		Com_Printf( sp_music ? "Background file: %s\n" : "No background file.\n", sp_musicLoop );
	}
	Com_Printf( "----------------------\n" );
}


static void S_Spatial_SoundList( void ) {
	int i, total = 0;
	for ( i = 0; i < sp_numSfx; i++ ) {
		const int size = sp_sfx[i].frames * sp_sfx[i].channels * (int)sizeof( short );
		total += size;
		Com_Printf( "%8i %s%s\n", size, sp_sfx[i].name, sp_sfx[i].defaultSound ? " [missing]" : "" );
	}
	Com_Printf( "Total resident: %i\n", total );
}


static void S_Spatial_Shutdown( void ) {
	if ( !sp_started )
		return;

	SP_StopThread();
	SP_ImageShutdown();
	SP_FillShutdown();

	SNDDMA_Shutdown();
	{
		int i;
		for ( i = 0; i < MAX_CHANNELS; i++ ) {
			SP_FreeVoice( &sp_chanHRTF[i] );
			sp_chanTail[i].hrtf = NULL;
			sp_chanTail[i].tail = qfalse;
		}
		for ( i = 0; i < MAX_GENTITIES; i++ ) {
			// the loop voices are the game side's; the render side holds copies
			SP_FreeVoice( &sp_gameEntities[i].voice );
			sp_entities[i].spatial.hrtf = NULL;
		}
		SP_PathVoicesFree();
		SP_FreeBus( &sp_bus );
		SPR_FreeBus( &sp_spread );
		SPR_Shutdown();
	}
	SP_TailsFree();
	if ( sp_renderer )
		sp_renderer->Shutdown();
	sp_renderer = NULL;
	SP_LaneFree( &sp_lane );
	SP_ReflDecodeShutdown();
	PTH_Clear();
	sp_pathMap[0] = '\0';
	sp_pathKey[0] = '\0';
	SPH_Shutdown();
	sp_reflActive = qfalse;
	SP_RoomShutdown();
	sp_tailActive = qfalse;
	SP_FreeAllSfx();
	free( sp_rsPoly );
	sp_rsPoly = NULL;
	sp_rsIn = sp_rsOut = -1;
	sp_started = qfalse;

	Cmd_RemoveCommand( "s_spatialTest" );
	Cmd_RemoveCommand( "s_pathingCompare" );
	Cmd_RemoveCommand( "s_spatialCostTest" );
	Cmd_RemoveCommand( "s_spatialWidthTest" );
	Cmd_RemoveCommand( "s_mapSpeakers" );
	Cmd_RemoveCommand( "s_surfaceMaterials" );
	Cmd_RemoveCommand( "s_levelKeyTest" );
	Cmd_RemoveCommand( "s_spatialSweepTest" );
	Cmd_RemoveCommand( "s_nearFieldTest" );
	Cmd_RemoveCommand( "s_occlusionTest" );
	Cmd_RemoveCommand( "s_reflectionTest" );
	Cmd_RemoveCommand( "s_reflectionOrderTest" );
	Cmd_RemoveCommand( "s_reflectionBorrowTest" );
	Cmd_RemoveCommand( "s_localSoundTest" );
	Cmd_RemoveCommand( "s_pathingTest" );
	Cmd_RemoveCommand( "s_pathingDoorTest" );
	Cmd_RemoveCommand( "s_imageSourceTest" );
	Cmd_RemoveCommand( "s_latencyTest" );
	Cmd_RemoveCommand( "s_latencyClick" );

	cls.soundRegistered = qfalse;
}

// =======================================================================
// Offline test render
//
// The test commands render voices of their own on the main thread, through
// the render side's code, with the mixer thread stopped meanwhile (it has no
// lock to share); S_Spatial_Update starts it again.
// =======================================================================

// returns the mix-ahead in use before the thread stopped
static int SP_TestBegin( void ) {
	const int lead = SP_MixAhead();
	SP_StopThread();
	SP_SyncSettings();
	SP_Drain();
	sp_imageSend = qfalse;		// the test's voices take no image voices (the next SP_MixBlock allows them again)
	if ( sp_reflActive )
		SPH_ReflectionsSetImageSources( SPH_IMAGES_OFF );
	return lead;
}


// SP_Spatialize, with occlusion traced on the game side's schedule as for a live voice;
// radius: the source's size, 0 for a point source (#88)
static void SP_TestSpatialize( spSpatial_t *sp, spOcclState_t *os, const spListener_t *listener, const vec3_t origin, float masterVol,
	float radius ) {
	SP_OcclUpdate( os, !sp->primed, qfalse, listener->origin, origin, SP_MixTimeNow(), dma.speed );
	SP_Spatialize( sp, listener, origin, masterVol, radius, qfalse, &os->occl );
}

typedef struct {
	const char	*name;
	vec3_t		dir;		// listener frame: forward, left, up
} spPlacement_t;

static void SP_PutLE( byte *p, unsigned int v, int bytes ) {
	int i;
	for ( i = 0; i < bytes; i++ )
		p[i] = ( v >> ( 8 * i ) ) & 0xff;
}

static void SP_WriteWavHeader( fileHandle_t f, int frames, int rate ) {
	byte h[44];
	const int dataBytes = frames * 2 * 2;
	Com_Memcpy( h, "RIFF", 4 );
	SP_PutLE( h + 4, 36 + dataBytes, 4 );
	Com_Memcpy( h + 8, "WAVEfmt ", 8 );
	SP_PutLE( h + 16, 16, 4 );		// fmt chunk size
	SP_PutLE( h + 20, 1, 2 );		// PCM
	SP_PutLE( h + 22, 2, 2 );		// stereo
	SP_PutLE( h + 24, rate, 4 );
	SP_PutLE( h + 28, rate * 4, 4 );
	SP_PutLE( h + 32, 4, 2 );
	SP_PutLE( h + 34, 16, 2 );
	Com_Memcpy( h + 36, "data", 4 );
	SP_PutLE( h + 40, dataBytes, 4 );
	FS_Write( h, sizeof( h ), f );
}


/*
================
s_latencyTest and s_latencyClick (#7)

s_latencyTest <key> binds the key to s_latencyClick, which puts a click
into the output at the next block the mixer renders: in pull mode the next
device callback, in push mode the next block mixed ahead. A microphone that
hears both the key and the headphones measures key press to sound; the
procedure is in tools/audio/README.md.
================
*/
static void S_Spatial_LatencyClick_f( void ) {
	spCmd_t cmd;
	int frame;

	if ( !sp_started || sp_muted )
		return;
	cmd.type = SPC_CLICK;
	frame = Snd_AtomicGet( &sp_pubMixtime );	// the next block to render
	if ( !SP_Push( &cmd ) )
		return;
	SP_Flush();
	// for the harness: where a capture has it (the block boundary at or after this)
	if ( sp_capturing )
		Com_Printf( "s_latencyClick: capture frame %i\n", frame - sp_captureFrame );
	else if ( com_developer->integer )
		Com_Printf( "s_latencyClick: frame %i or a block later (the mixer may be inside a block)\n", frame );
}

static void S_Spatial_LatencyTest_f( void ) {
	if ( Cmd_Argc() != 2 ) {
		Com_Printf( "usage: s_latencyTest <key>\n"
			"Binds <key> to s_latencyClick: a 2 ms click in both ears at the next block the mixer renders.\n"
			"Record the key and the headphones with one microphone; see tools/audio/README.md.\n" );
		return;
	}
	Cbuf_AddText( va( "bind \"%s\" s_latencyClick\n", Cmd_Argv( 1 ) ) );
	Com_Printf( "%s plays the latency click; mixer: %s, period %s at %i Hz\n", Cmd_Argv( 1 ),
		sp_pullActive ? "the device callback" : sp_threadRunning ? "own thread, mixing ahead" : "main thread, mixing ahead",
		dma.period > 0 ? va( "%i frames", dma.period ) : "unknown", dma.speed );
}


/*
================
S_Spatial_Test_f

s_spatialTest <sound> <output.wav> [distance]

Renders <sound> at fixed positions around a listener at the origin facing
+X, through the same spatialization and voice code as the live mixer, and
writes the result as a 16-bit stereo WAV under the home path. Prints one
line per placement for automated checks. Independent of live sound state,
s_volume and the device clock, so the output is deterministic.
================
*/
static void S_Spatial_Test_f( void ) {
	static const spPlacement_t placements[] = {
		{ "front",		{  1,  0,  0 } },
		{ "right",		{  0, -1,  0 } },
		{ "back",		{ -1,  0,  0 } },
		{ "left",		{  0,  1,  0 } },
		{ "above",		{  0,  0,  1 } },
		{ "below",		{  0,  0, -1 } },
		{ "front_up",	{  0.7071f, 0,  0.7071f } },
		{ "front_down",	{  0.7071f, 0, -0.7071f } },
	};
	const int numPlacements = ARRAY_LEN( placements );
	spListener_t listener;
	spSfx_t *sfx;
	fileHandle_t f;
	void *hrtf;
	srBus_t *bus;
	float distance, *buf;
	short *pcm;
	int gap, segment, total, p, i;

	if ( Cmd_Argc() < 3 ) {
		Com_Printf( "usage: s_spatialTest <sound> <output.wav> [distance]\n" );
		return;
	}
	if ( !sp_started ) {
		Com_Printf( "s_spatialTest: sound system not started\n" );
		return;
	}

	sfx = SP_FindSfx( Cmd_Argv( 1 ) );
	if ( !sfx || sfx->defaultSound || !sfx->data ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialTest: couldn't load %s\n", Cmd_Argv( 1 ) );
		return;
	}
	distance = ( Cmd_Argc() > 3 ) ? atof( Cmd_Argv( 3 ) ) : 200.0f;

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	listener.axis[0][0] = listener.axis[1][1] = listener.axis[2][2] = 1.0f;

	gap = dma.speed / 4;
	segment = ( ( sfx->frames + gap + sp_block - 1 ) / sp_block ) * sp_block;
	total = segment * numPlacements;

	SP_TestBegin();
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );

	bus = SP_NewBus();
	hrtf = SP_NewVoice( bus );

	for ( p = 0; p < numPlacements; p++ ) {
		spSpatial_t sp;
		spOcclState_t os;
		vec3_t origin;
		double phase = 0.0;
		double sum[2] = { 0.0, 0.0 };
		float *seg = buf + p * segment * 2;
		int b;

		VectorScale( placements[p].dir, distance, origin );
		Com_Memset( &sp, 0, sizeof( sp ) );
		Com_Memset( &os, 0, sizeof( os ) );
		sp.hrtf = hrtf;
		SP_ClearVoice( hrtf );
		SP_TestSpatialize( &sp, &os, &listener, origin, SP_MASTER_VOL, 0.0f );

		// keep processing after the sound ends so the filter tail is included
		for ( b = 0; b < segment; b += sp_block ) {
			SP_MixVoice( sfx, &phase, 1.0, qfalse, &sp, NULL, seg + b * 2 );
			SP_MixBus( bus, seg + b * 2 );
		}
		for ( i = 0; i < segment; i++ ) {
			sum[0] += seg[i * 2] * seg[i * 2];
			sum[1] += seg[i * 2 + 1] * seg[i * 2 + 1];
		}
		Com_Printf( "spatialtest: %s rmsL=%.6f rmsR=%.6f\n", placements[p].name,
			sqrt( sum[0] / sfx->frames ), sqrt( sum[1] / sfx->frames ) );
	}

	SP_FreeVoice( &hrtf );
	SP_FreeBus( &bus );

	for ( i = 0; i < total * 2; i++ ) {
		float s = buf[i];
		if ( s > 1.0f ) s = 1.0f;
		else if ( s < -1.0f ) s = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( s * 32767.0f ) );
	}

	f = FS_FOpenFileWrite( Cmd_Argv( 2 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialTest: couldn't open %s for writing\n", Cmd_Argv( 2 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
		Com_Printf( "spatialtest: wrote %s (%i placements, %i Hz, distance %.0f, %s)\n", Cmd_Argv( 2 ), numPlacements, dma.speed, distance,
			( sp_renderer && s_spatialHRTF->integer ) ? "HRTF" : "stereo pan" );
	}

	free( pcm );
	free( buf );
}


// the pose of s_spatialSweepTest at a time in seconds
static void SP_SweepPose( qboolean yaw, float rate, float offset, double seconds, spListener_t *listener, vec3_t origin ) {
	VectorClear( listener->origin );
	if ( yaw ) {
		const float a = (float)DEG2RAD( rate * seconds );
		VectorSet( listener->axis[0], cosf( a ), sinf( a ), 0.0f );
		VectorSet( listener->axis[1], -sinf( a ), cosf( a ), 0.0f );
		VectorSet( listener->axis[2], 0.0f, 0.0f, 1.0f );
		VectorSet( origin, 200.0f, 0.0f, 0.0f );
	} else {
		VectorSet( listener->axis[0], 1.0f, 0.0f, 0.0f );
		VectorSet( listener->axis[1], 0.0f, 1.0f, 0.0f );
		VectorSet( listener->axis[2], 0.0f, 0.0f, 1.0f );
		VectorSet( origin, (float)( -640.0 + rate * seconds ), offset, 0.0f );
	}
}


/*
================
S_Spatial_SweepTest_f

s_spatialSweepTest <output.wav> <yaw|pass> <rate> <updateHz> [chunk] [frame|device] [radius] [offset]

Renders pink noise through SP_Spatialize and SP_MixVoice with the timing of
live play, so the harness can measure how the interaural cues follow
movement:
  yaw   the listener at the origin turns left at <rate> degrees per second,
        the source 200 units ahead at the start; two turns, at least 2 s
  pass  the listener faces +X; the source passes <offset> units (default 32,
        1 m) to its left at <rate> units per second, from x = -640 to +640
The voice's parameters are set <updateHz> times per second from the pose at
that time. The noise plays as a one-shot that starts with the render, so
with s_dopplerOneShot 1 it has its Doppler (#15). The device position advances <chunk> frames at a time (default
SP_DEVICE_FRAMES), and blocks are mixed up to SP_MixAhead() past it:
after each update with "frame" (mixing on the game thread, the default), or
at each device step with "device" (the mixer thread). With a radius (game
units, #88) the source is that size: its width grows as it comes closer, and
its diffuse share plays through a spread bus of the test's own, so the harness can check that the width brings no steps. Reports
the largest change from one block to the next in the pose the renderer gets,
its direction and its width. The WAV
starts at mix position 0. Independent of live sound state: the same
arguments write the same file.
================
*/
static void S_Spatial_SweepTest_f( void ) {
	spListener_t listener;
	spSpatial_t sp;
	spOcclState_t os;
	spSfx_t noise;
	srBus_t *bus;
	sprBus_t *spread = NULL;
	sndPinkNoise_t pink;
	fileHandle_t f;
	vec3_t origin;
	qboolean yaw, deviceMix, diffuse;
	srPose_t prev;
	float dirStep = 0.0f, widthStep = 0.0f;
	float rate, updateHz, radius, offset, seconds, tmp[SP_MAX_BLOCK], *buf;
	double updateStep, phase = 0.0;
	int chunk, lead, total, cursor, soundtime, update, savedGlideSpan, savedUpdateSpan, i, j;
	short *pcm;

	if ( Cmd_Argc() < 5 ) {
		Com_Printf( "usage: s_spatialSweepTest <output.wav> <yaw|pass> <rate> <updateHz> [chunk] [frame|device] [radius] [offset]\n" );
		return;
	}
	if ( !sp_started ) {
		Com_Printf( "s_spatialSweepTest: sound system not started\n" );
		return;
	}
	yaw = !Q_stricmp( Cmd_Argv( 2 ), "yaw" );
	if ( !yaw && Q_stricmp( Cmd_Argv( 2 ), "pass" ) ) {
		Com_Printf( "s_spatialSweepTest: mode must be yaw or pass\n" );
		return;
	}
	rate = atof( Cmd_Argv( 3 ) );
	updateHz = atof( Cmd_Argv( 4 ) );
	chunk = ( Cmd_Argc() > 5 ) ? atoi( Cmd_Argv( 5 ) ) : SP_DEVICE_FRAMES;
	deviceMix = ( Cmd_Argc() > 6 && !Q_stricmp( Cmd_Argv( 6 ), "device" ) );
	radius = ( Cmd_Argc() > 7 ) ? atof( Cmd_Argv( 7 ) ) : 0.0f;
	offset = ( Cmd_Argc() > 8 ) ? atof( Cmd_Argv( 8 ) ) : 32.0f;
	// a "set s_hrtfInterpolation" in the same frame has not reached S_Spatial_Update yet
	if ( s_hrtfInterpolation->modified )
		SP_ApplyHRTFInterpolation();
	if ( rate <= 0.0f || updateHz <= 0.0f || chunk <= 0 || radius < 0.0f || offset <= 0.0f ) {
		Com_Printf( "s_spatialSweepTest: rate, updateHz, chunk and offset must be positive, and radius not negative\n" );
		return;
	}

	seconds = yaw ? MAX( 2.0f, 720.0f / rate ) : 1280.0f / rate;
	total = ( (int)( seconds * dma.speed ) + sp_block - 1 ) / sp_block * sp_block;
	lead = SP_TestBegin();
	updateStep = dma.speed / (double)updateHz;

	// mono pink noise as a sound, one block longer than the render
	Com_Memset( &noise, 0, sizeof( noise ) );
	Q_strncpyz( noise.name, "*pinknoise", sizeof( noise.name ) );
	noise.channels = 1;
	noise.frames = total + sp_block;
	noise.data = malloc( noise.frames * sizeof( short ) );
	SND_PinkNoiseInit( &pink, 1 );
	for ( i = 0; i < noise.frames; i += sp_block ) {
		const int n = MIN( sp_block, noise.frames - i );
		SND_PinkNoiseFill( &pink, tmp, n );
		for ( j = 0; j < n; j++ )
			noise.data[i + j] = (short)lrintf( Com_Clamp( -1.0f, 1.0f, tmp[j] ) * 32767.0f );
	}

	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	Com_Memset( &sp, 0, sizeof( sp ) );
	Com_Memset( &os, 0, sizeof( os ) );
	bus = SP_NewBus();
	sp.hrtf = SP_NewVoice( bus );
	sp.doppler = sp_rs.dopplerOneShot;		// as a one-shot starting now (#15)
	// a wide source's diffuse share, as the main mix plays it
	if ( radius > 0.0f && sp_renderer )
		spread = SPR_CreateBus( sp_renderer );
	diffuse = spread != NULL;

	cursor = 0;
	soundtime = 0;
	update = 0;
	// the updates are updateStep frames apart, as S_Spatial_Respatialize would measure
	savedGlideSpan = sp_glideSpan;
	savedUpdateSpan = sp_updateSpan;
	sp_glideSpan = ( sp_rs.glide && updateStep <= SP_GLIDE_SNAP_MS * dma.speed / 1000 ) ? (int)updateStep : 0;
	sp_updateSpan = (int)updateStep;
	while ( cursor < total ) {
		if ( deviceMix ) {
			// the mixer thread mixes when the device position moves; every
			// update made before then has set the voice's targets
			while ( update * updateStep <= soundtime ) {
				SP_SweepPose( yaw, rate, offset, update * updateStep / dma.speed, &listener, origin );
				SP_TestSpatialize( &sp, &os, &listener, origin, SP_MASTER_VOL, radius );
				update++;
			}
		} else {
			// the game thread mixes right after each update, up to the lead
			// past the last device position
			const double t = update * updateStep;
			SP_SweepPose( yaw, rate, offset, t / dma.speed, &listener, origin );
			SP_TestSpatialize( &sp, &os, &listener, origin, SP_MASTER_VOL, radius );
			soundtime = (int)( t / chunk ) * chunk;
			update++;
		}
		while ( cursor < total && cursor < soundtime + lead ) {
			SP_MixVoice( &noise, &phase, 1.0, qfalse, &sp, spread, buf + cursor * 2 );
			SP_MixBus( bus, buf + cursor * 2 );
			SP_MixSpread( spread, buf + cursor * 2 );
			// the pose's largest change between blocks, after the first
			if ( cursor > 0 ) {
				dirStep = MAX( dirStep, RAD2DEG( acosf( Com_Clamp( -1.0f, 1.0f, DotProduct( prev.dir, sp.endPose.dir ) ) ) ) );
				widthStep = MAX( widthStep, RAD2DEG( fabsf( sp.endPose.width - prev.width ) ) );
			}
			prev = sp.endPose;
			cursor += sp_block;
		}
		if ( deviceMix )
			soundtime += chunk;
	}

	sp_glideSpan = savedGlideSpan;
	sp_updateSpan = savedUpdateSpan;
	SP_FreeVoice( &sp.hrtf );
	SP_FreeBus( &bus );
	SPR_FreeBus( &spread );

	for ( i = 0; i < total * 2; i++ ) {
		float s = buf[i];
		if ( s > 1.0f ) s = 1.0f;
		else if ( s < -1.0f ) s = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( s * 32767.0f ) );
	}

	f = FS_FOpenFileWrite( Cmd_Argv( 1 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialSweepTest: couldn't open %s for writing\n", Cmd_Argv( 1 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
		Com_Printf( "sweeptest: wrote %s (%s, rate %g, %g updates/s, chunk %i, %s, lead %i%s, glide %i, %i frames at %i Hz, %s)\n",
			Cmd_Argv( 1 ), yaw ? "yaw" : "pass", rate, updateHz, chunk, deviceMix ? "device" : "frame", lead,
			radius > 0.0f ? va( ", radius %g %s", radius, diffuse ? "with the spread bus" : "through the renderer alone" ) : "",
			s_spatialGlide->integer, total, dma.speed, SP_HRTFMode() );
		Com_Printf( "sweeptest: %s: largest change per block: direction %.2f deg, width %.2f deg\n", Cmd_Argv( 1 ), dirStep, widthStep );
	}

	free( pcm );
	free( buf );
	free( noise.data );
}


// a mono sine as a sound, at dma.speed, for the near field's test
static void SP_TestTone( spSfx_t *s, const char *name, float hz, int frames ) {
	int i;
	Com_Memset( s, 0, sizeof( *s ) );
	Q_strncpyz( s->name, name, sizeof( s->name ) );
	s->channels = 1;
	s->frames = frames;
	s->data = malloc( frames * sizeof( short ) );
	for ( i = 0; i < frames; i++ )
		s->data[i] = (short)lrintf( 0.5f * 32767.0f * sinf( (float)( 2.0 * M_PI * hz * i / dma.speed ) ) );
}


#define SP_NF_TEST_SECONDS	2.0f		// each render
#define SP_NF_TEST_SWITCH	0.5f		// s, between toggle's switches
#define SP_NF_TEST_UPDATES	125.0f		// updates a second, as at com_maxfps 125

/*
================
S_Spatial_NearFieldTest_f

s_nearFieldTest <output.wav> <toggle|on|off|mix|near|far>

The near field's cases that a pass alone can't show (#163), with the timing
of live play: the voices updated 125 times a second, each update mixed on
the game thread up to SP_MixAhead() past the device position. Sines, so a
step shows as energy far above them. The listener is at the origin facing
+X; each render is 2 s, and the same arguments write the same file.
  toggle  250 Hz 16 units (0.5 m) to the left, s_nearField switched on, off,
          on and off every 0.5 s as a change of the cvar reaches the render
          side; on and off hold it, as each half second should end up
  mix     in one bus: 250 Hz moving from 8 to 96 units to the left and back,
          so it crosses the set's distance twice, and 700 Hz 90 units ahead
          to the right, past it; near and far play each alone, and mix should
          be their sum, as one renderer's buses must sum
Needs the near field: s_hrtfRenderer voice or hoa5, with tables cooked since #13.
================
*/
static void S_Spatial_NearFieldTest_f( void ) {
	static const char *modes[] = { "toggle", "on", "off", "mix", "near", "far" };
	spListener_t listener;
	spSpatial_t sp[2];
	spOcclState_t os[2];
	spSfx_t tone[2];
	double phase[2] = { 0.0, 0.0 }, updateStep;
	qboolean play[2], savedNearField = sp_rs.nearField;
	vec3_t origin[2];
	srBus_t *bus;
	fileHandle_t f;
	float *buf;
	short *pcm;
	int mode, total, lead, cursor, soundtime, update, savedGlideSpan, savedUpdateSpan, v, i;

	if ( Cmd_Argc() < 3 ) {
		Com_Printf( "usage: s_nearFieldTest <output.wav> <toggle|on|off|mix|near|far>\n" );
		return;
	}
	if ( !sp_started ) {
		Com_Printf( "s_nearFieldTest: sound system not started\n" );
		return;
	}
	for ( mode = 0; mode < ARRAY_LEN( modes ) && Q_stricmp( Cmd_Argv( 2 ), modes[mode] ); mode++ )
		;
	if ( mode == ARRAY_LEN( modes ) ) {
		Com_Printf( "s_nearFieldTest: mode must be toggle, on, off, mix, near or far\n" );
		return;
	}

	total = ( (int)( SP_NF_TEST_SECONDS * dma.speed ) + sp_block - 1 ) / sp_block * sp_block;
	lead = SP_TestBegin();
	updateStep = dma.speed / (double)SP_NF_TEST_UPDATES;
	// toggle, on, off: the near voice alone; mix: both; near and far: each alone
	play[0] = mode != 5;
	play[1] = mode == 3 || mode == 5;
	SP_TestTone( &tone[0], "*tone250", 250.0f, total + sp_block );
	SP_TestTone( &tone[1], "*tone700", 700.0f, total + sp_block );
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	VectorSet( listener.axis[0], 1.0f, 0.0f, 0.0f );
	VectorSet( listener.axis[1], 0.0f, 1.0f, 0.0f );
	VectorSet( listener.axis[2], 0.0f, 0.0f, 1.0f );
	Com_Memset( sp, 0, sizeof( sp ) );
	Com_Memset( os, 0, sizeof( os ) );
	bus = SP_NewBus();
	for ( v = 0; v < 2; v++ )
		sp[v].hrtf = play[v] ? SP_NewVoice( bus ) : NULL;
	VectorSet( origin[1], 64.0f, -64.0f, 0.0f );

	savedGlideSpan = sp_glideSpan;
	savedUpdateSpan = sp_updateSpan;
	sp_glideSpan = ( sp_rs.glide && updateStep <= SP_GLIDE_SNAP_MS * dma.speed / 1000 ) ? (int)updateStep : 0;
	sp_updateSpan = (int)updateStep;
	cursor = 0;
	update = 0;
	while ( cursor < total ) {
		// the game thread mixes right after each update, up to the lead past the device position
		const double t = update * updateStep / dma.speed;
		if ( mode == 0 )
			sp_rs.nearField = ( (int)( t / SP_NF_TEST_SWITCH ) & 1 ) == 0;
		else
			sp_rs.nearField = mode != 2;
		if ( mode >= 3 ) {
			const double u = 2.0 * t / SP_NF_TEST_SECONDS;
			VectorSet( origin[0], 0.0f, (float)( 8.0 + 88.0 * ( 1.0 - fabs( u - 1.0 ) ) ), 0.0f );
		} else {
			VectorSet( origin[0], 0.0f, 16.0f, 0.0f );
		}
		for ( v = 0; v < 2; v++ )
			if ( play[v] )
				SP_TestSpatialize( &sp[v], &os[v], &listener, origin[v], SP_MASTER_VOL, 0.0f );
		soundtime = (int)( update * updateStep / SP_DEVICE_FRAMES ) * SP_DEVICE_FRAMES;
		update++;
		while ( cursor < total && cursor < soundtime + lead ) {
			for ( v = 0; v < 2; v++ )
				if ( play[v] )
					SP_MixVoice( &tone[v], &phase[v], 1.0, qfalse, &sp[v], NULL, buf + cursor * 2 );
			SP_MixBus( bus, buf + cursor * 2 );
			cursor += sp_block;
		}
	}

	sp_rs.nearField = savedNearField;
	sp_glideSpan = savedGlideSpan;
	sp_updateSpan = savedUpdateSpan;
	for ( v = 0; v < 2; v++ ) {
		SP_FreeVoice( &sp[v].hrtf );
		free( tone[v].data );
	}
	SP_FreeBus( &bus );

	for ( i = 0; i < total * 2; i++ )
		pcm[i] = LittleShort( (short)lrintf( Com_Clamp( -1.0f, 1.0f, buf[i] ) * 32767.0f ) );
	f = FS_FOpenFileWrite( Cmd_Argv( 1 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_nearFieldTest: couldn't open %s for writing\n", Cmd_Argv( 1 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
		Com_Printf( "nearfieldtest: wrote %s (%s, %i frames at %i Hz, block %i, lead %i, %s)\n",
			Cmd_Argv( 1 ), modes[mode], total, dma.speed, sp_block, lead, SP_HRTFMode() );
	}
	free( pcm );
	free( buf );
}

/*
================
S_Spatial_OcclusionTest_f

s_occlusionTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz>

Needs a loaded map. Renders <sound> at source position s heard from l
twice: first with occlusion off, then with it on. Prints the occlusion
amount. Uses the current HRTF/pan mode and occlusion cvars.
================
*/
static void S_Spatial_OcclusionTest_f( void ) {
	spListener_t listener;
	vec3_t source;
	spSfx_t *sfx;
	fileHandle_t f;
	float *buf, occl = 0.0f, loss[SP_OCCL_BANDS] = { 0.0f, 0.0f, 0.0f }, usec, worldLoss[SP_OCCL_BANDS];
	short *pcm;
	void *hrtf;
	srBus_t *bus;
	int segment, total, p, i;
	const int saved = s_occlusion->integer;

	if ( Cmd_Argc() < 9 ) {
		Com_Printf( "usage: s_occlusionTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz>\n" );
		return;
	}
	if ( !sp_started ) {
		Com_Printf( "s_occlusionTest: sound system not started\n" );
		return;
	}
	if ( CM_NumInlineModels() <= 0 ) {
		Com_Printf( "s_occlusionTest: no map loaded\n" );
		return;
	}
	sfx = SP_FindSfx( Cmd_Argv( 1 ) );
	if ( !sfx || sfx->defaultSound || !sfx->data ) {
		Com_Printf( S_COLOR_YELLOW "s_occlusionTest: couldn't load %s\n", Cmd_Argv( 1 ) );
		return;
	}

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	listener.axis[0][0] = listener.axis[1][1] = listener.axis[2][2] = 1.0f;
	for ( i = 0; i < 3; i++ ) {
		listener.origin[i] = atof( Cmd_Argv( 3 + i ) );
		source[i] = atof( Cmd_Argv( 6 + i ) );
	}

	SP_TestBegin();
	// movers as of now, and what the world alone does
	i = SP_UpdateMovers();
	Com_Printf( "occlusiontest: brush entities in the snapshot: %i, that block sound: %i\n", i, sp_numMovers );
	for ( i = 0; i < sp_numMovers; i++ ) {
		Com_DPrintf( "occlusiontest: mover %i at %.0f %.0f %.0f, bounds %.0f %.0f %.0f to %.0f %.0f %.0f\n", i,
			sp_movers[i].origin[0], sp_movers[i].origin[1], sp_movers[i].origin[2],
			sp_movers[i].absmin[0], sp_movers[i].absmin[1], sp_movers[i].absmin[2],
			sp_movers[i].absmax[0], sp_movers[i].absmax[1], sp_movers[i].absmax[2] );
	}
	{
		const int savedMovers = s_occlusionMovers->integer;
		Cvar_Set( "s_occlusionMovers", "0" );
		SP_Occlusion( listener.origin, source, worldLoss );
		Cvar_Set( "s_occlusionMovers", va( "%i", savedMovers ) );
	}

	segment = ( ( sfx->frames + dma.speed / 4 + sp_block - 1 ) / sp_block ) * sp_block;
	total = segment * 2;
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );
	bus = SP_NewBus();
	hrtf = SP_NewVoice( bus );

	for ( p = 0; p < 2; p++ ) {
		spSpatial_t sp;
		spOcclState_t os;
		double phase = 0.0;
		int b;

		Cvar_Set( "s_occlusion", p ? "1" : "0" );
		Com_Memset( &sp, 0, sizeof( sp ) );
		Com_Memset( &os, 0, sizeof( os ) );
		sp.hrtf = hrtf;
		SP_ClearVoice( hrtf );
		SP_TestSpatialize( &sp, &os, &listener, source, SP_MASTER_VOL, 0.0f );
		if ( p ) {
			occl = sp.occlAmount;
			VectorCopy( sp.occlTarget, loss );
		}
		for ( b = 0; b < segment; b += sp_block ) {
			SP_MixVoice( sfx, &phase, 1.0, qfalse, &sp, NULL, buf + ( p * segment + b ) * 2 );
			SP_MixBus( bus, buf + ( p * segment + b ) * 2 );
		}
	}
	Cvar_Set( "s_occlusion", va( "%i", saved ) );
	SP_FreeVoice( &hrtf );
	SP_FreeBus( &bus );

	{	// cost of one occlusion update for this pair
		float scratch[SP_OCCL_BANDS];
		const int start = Sys_Milliseconds();
		for ( i = 0; i < 2000; i++ )
			SP_Occlusion( listener.origin, source, scratch );
		usec = ( Sys_Milliseconds() - start ) * 1000.0f / 2000;
	}

	for ( i = 0; i < total * 2; i++ ) {
		float s = buf[i];
		if ( s > 1.0f ) s = 1.0f;
		else if ( s < -1.0f ) s = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( s * 32767.0f ) );
	}

	f = FS_FOpenFileWrite( Cmd_Argv( 2 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_occlusionTest: couldn't open %s for writing\n", Cmd_Argv( 2 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
	}
	Com_Printf( "occlusiontest: occlusion=%.3f loss=%.1f/%.1f/%.1f trace=%.1fus movers=%i worldloss=%.1f/%.1f/%.1f wrote %s (%s)\n",
		occl, loss[0], loss[1], loss[2], usec, sp_numMovers, worldLoss[0], worldLoss[1], worldLoss[2], Cmd_Argv( 2 ),
		( sp_renderer && s_spatialHRTF->integer ) ? "HRTF" : "stereo pan" );

	free( pcm );
	free( buf );
}

/*
================
S_Spatial_ReflectionTest_f

s_reflectionTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz> [listener yaw]

Needs a loaded map and reflections. Renders <sound> at source position s
heard from l (facing +x, or turned left by the yaw in degrees, #344) three times, each followed by time for the reverb
to ring out: direct only, direct plus reflections, reflections only.
Simulates synchronously, so the output is repeatable. Also prints the
energy fields (#17, SP_FieldTest): the engine's tracer's, and Steam Audio's
response's when it is active, as decay times and energy per band in 10 ms
bins, with what each cost. With s_reflectionEarly
imagesource the image sources (#16) play the early part, validated every
block on a level of the test's own.
================
*/
static void S_Spatial_ReflectionTest_f( void ) {
	const int slot = SP_REFL_SLOTS - 1;
	spListener_t listener;
	vec3_t source, origins[SP_REFL_SLOTS];
	qboolean active[SP_REFL_SLOTS];
	spSfx_t *sfx;
	fileHandle_t f;
	float *buf;
	short *pcm;
	void *hrtf;
	srBus_t *bus;
	spReflDecode_t refl;
	rvbTail_t *tail = NULL;
	spRoomParams_t room;
	rvbParams_t tuned;
	float coupling = 1.0f;
	isLevel_t *images = NULL;
	spLane_t *lane = NULL;
	spLaneState_t laneState;
	const spListener_t liveListener = sp_listener;
	const int64_t tapsBefore = sp_stats.imageTaps;
	const int blocksBefore = sp_stats.imageBlocks;
	qboolean hadImages;
	static spFillField_t fillField;
	qboolean fill = qfalse;
	qboolean fillBus = qfalse;		// the fill at order 3 on the test's hoa5 bus (#344)
	static spPoseSet_t poses;
	int segment, total, p, i;

	if ( Cmd_Argc() < 9 ) {
		Com_Printf( "usage: s_reflectionTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz> [listener yaw]\n" );
		return;
	}
	if ( !sp_started || ( !sp_reflActive && !sp_tailActive ) ) {
		Com_Printf( "s_reflectionTest: reflections not active (needs s_backend spatial, s_reflections 1, and Steam Audio or s_reflectionEngine engine)\n" );
		return;
	}
	if ( sp_reflActive ) {
		// the client may not have the map yet when run straight after +map
		SP_ReflUpdateLevel( cl.mapname[0] ? cl.mapname
			: Cvar_VariableString( "mapname" )[0] ? va( "maps/%s.bsp", Cvar_VariableString( "mapname" ) ) : NULL );
		if ( !sp_reflMap[0] ) {
			Com_Printf( "s_reflectionTest: no map loaded\n" );
			return;
		}
	} else if ( !Cvar_VariableString( "mapname" )[0] && !cl.mapname[0] ) {
		Com_Printf( "s_reflectionTest: no map loaded\n" );
		return;
	}
	sfx = SP_FindSfx( Cmd_Argv( 1 ) );
	if ( !sfx || sfx->defaultSound || !sfx->data ) {
		Com_Printf( S_COLOR_YELLOW "s_reflectionTest: couldn't load %s\n", Cmd_Argv( 1 ) );
		return;
	}

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	if ( Cmd_Argc() > 9 ) {
		vec3_t angles = { 0.0f, 0.0f, 0.0f };
		angles[YAW] = atof( Cmd_Argv( 9 ) );
		AnglesToAxis( angles, listener.axis );
	} else {
		listener.axis[0][0] = listener.axis[1][1] = listener.axis[2][2] = 1.0f;
	}
	for ( i = 0; i < 3; i++ ) {
		listener.origin[i] = atof( Cmd_Argv( 3 + i ) );
		source[i] = atof( Cmd_Argv( 6 + i ) );
	}

	SP_TestBegin();
	if ( sp_tailActive ) {
		// the engine's tail (#17): the room estimated at the source
		char map[MAX_QPATH];
		spRoomParams_t alone;
		float aloneHeard;
		tail = sp_refl[slot].tail;
		SP_LoadedMap( map, sizeof( map ) );
		SP_TailModel();
		coupling = SP_TailHeard( SP_RoomEstimateHeard( map, SP_LevelKeyOf( map ), source, listener.origin, &room, &alone, &aloneHeard ) );
		SP_TailRoom( &room, &tuned );
		Com_Printf( "reflectiontest: room at the source: decay %.2f %.2f %.2f s, level %.3f %.3f %.3f; heard %.2f; "
			"the tail's decay %.2f %.2f %.2f s, level %.3f %.3f %.3f\n",
			room.room.decay[0], room.room.decay[1], room.room.decay[2], room.room.level[0], room.room.level[1], room.room.level[2], coupling,
			tuned.decay[0], tuned.decay[1], tuned.decay[2], tuned.level[0], tuned.level[1], tuned.level[2] );
		if ( alone.room.level[1] > 0.0f )
			Com_Printf( "reflectiontest: room at the source without the movers (#273): decay %.2f %.2f %.2f s, level %.3f %.3f %.3f; heard %.2f\n",
				alone.room.decay[0], alone.room.decay[1], alone.room.decay[2], alone.room.level[0], alone.room.level[1], alone.room.level[2],
				SP_TailHeard( aloneHeard ) );
	} else {
		// simulate just this position, in step with the test
		Com_Memset( active, 0, sizeof( active ) );
		Com_Memset( origins, 0, sizeof( origins ) );
		active[slot] = qtrue;
		VectorCopy( source, origins[slot] );
		SPH_ReflectionsSetSync( qtrue );
		SPH_ReflectionsUpdate( listener.origin, listener.axis, (const vec3_t *)origins, active );
	}
	if ( sp_rs.imageDest ) {
		char map[MAX_QPATH];
		spGeometry_t *geom;
		SP_LoadedMap( map, sizeof( map ) );
		geom = map[0] ? SP_LoadMapGeometry( map ) : NULL;
		images = geom ? IS_BuildLevel( geom, s_imageSourceMinArea->value * SND_UNITS_PER_METRE * SND_UNITS_PER_METRE ) : NULL;
		SP_FreeGeometry( geom );
		// the movers where they are now (#229), for the paths and the fill;
		// the render side's taps place their faces by the same poses
		SP_UpdateMovers();
		SP_MoverPoses( &poses );
		SP_SetMoverPoses( &poses );
		if ( images ) {
			isPlaced_t placed;
			isCounts_t counts;
			int numPaths;
			IS_PlaceMovers( images, &poses, &placed );
			Com_Printf( "reflectiontest: image sources, %s, %s\n", sp_rs.imageDest == SP_IMAGE_HOA5 ? "order 5 on hoa5's bus" : "order 3 early part",
				IS_DescribeLevel( images ) );
			numPaths = SP_ImageTestPaths( images, listener.origin, source, &counts );
			Com_Printf( "reflectiontest: image sources: %i movers placed with %i faces that reflect and %i triangles; %i paths, %i of them off movers\n",
				placed.movers, placed.faces, placed.tris, numPaths, counts.moverPaths );
		}
		// the early fill (#212): its field at this place, now
		if ( images && tail && sp_rs.fill && SP_FillTestField( map, listener.origin, source, &poses, &fillField ) ) {
			int b, k;
			fill = qtrue;
			for ( b = 0; b < SND_BANDS; b++ ) {
				char line[1024];
				int len = 0;
				line[0] = '\0';
				for ( k = 0; k < fillField.bins; k++ )
					len += Com_sprintf( line + len, sizeof( line ) - len, " %.1f", fillField.energy[b][k] > 1e-30f ? 10.0f * log10f( fillField.energy[b][k] ) : -300.0f );
				Com_Printf( "reflectiontest: early fill band %i (dB per 10 ms):%s\n", b, line );
			}
			Com_Printf( "reflectiontest: early fill, the tail starting %.0f ms later\n", SP_FillTailDelay() * 1000.0f );
			fillBus = sp_rs.fillOrder3 && sp_rs.imageDest == SP_IMAGE_HOA5 && sp_renderer == &sr_hoa5;
			if ( sp_rs.fillOrder3 )
				Com_Printf( "reflectiontest: early fill at order 3 on %s\n", fillBus ? "hoa5's bus" : sp_rs.imageDest == SP_IMAGE_EARLY3 ? "the order-3 early bus" : "no bus: as s_reflectionFillDirection 1" );
		}
	}

	segment = ( ( sfx->frames + (int)( 2.0f * dma.speed ) + sp_block - 1 ) / sp_block ) * sp_block;
	total = segment * 3;
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );
	bus = SP_NewBus();
	hrtf = SP_NewVoice( bus );
	SP_NewReflDecode( &refl );

	for ( p = 0; p < 3; p++ ) {
		spSpatial_t sp;
		spOcclState_t os;
		double phase = 0.0, sendPhase = 0.0;
		float *out;
		int b;

		Com_Memset( &sp, 0, sizeof( sp ) );
		Com_Memset( &os, 0, sizeof( os ) );
		sp.hrtf = hrtf;
		SP_ClearVoice( hrtf );
		if ( tail ) {
			RVB_Reset( tail );
			RVB_Set( tail, &tuned );
			if ( fill )
				SP_FillTestSet( slot, &fillField );
		} else {
			SPH_ReflectionsReset( slot );
			SPH_ReflectionsSimulate();		// also picks up the level if it is new
		}
		if ( sp_lane && p > 0 ) {
			// the reflections through a lane of the test's own, as the main
			// mix plays them (#14), processed as each block completes
			SP_LaneFree( &lane );
			lane = SP_LaneCreate( SPH_ReflectionsFrame(), sp_block, SP_LaneDelay( sp_lane ) );
			Com_Memset( &laneState, 0, sizeof( laneState ) );
			VectorCopy( listener.origin, laneState.origin );
			for ( i = 0; i < 3; i++ )
				VectorCopy( listener.axis[i], laneState.axis[i] );
			VectorCopy( source, laneState.origins[slot] );
			laneState.active[slot] = qtrue;
			laneState.bounces = sp_rs.reflBounces;
			laneState.intervalMs = sp_rs.reflInterval;
			laneState.imageMode = images ? sp_rs.imageHandOver : SPH_IMAGES_OFF;
			laneState.hrtf = sp_rs.hrtf;
			laneState.magls = sp_rs.reflMagLS;
		}
		SP_TestSpatialize( &sp, &os, &listener, source, SP_MASTER_VOL, 0.0f );
		if ( p == 2 )
			sp.monoTarget = sp.monoCurrent = sp.target[0] = sp.target[1] = sp.current[0] = sp.current[1] = 0.0f;
		// the image sources from the second pass, afresh each pass
		sp_imageSend = images && p > 0;
		if ( images ) {
			SP_ImageSync( images, NULL );
			if ( sp_reflActive )
				SPH_ReflectionsSetImageSources( p > 0 ? sp_rs.imageHandOver : SPH_IMAGES_OFF );
		}

		for ( b = 0; b < segment; b += sp_block ) {
			float mono[SP_MAX_BLOCK];
			int n = 0;
			out = buf + ( p * segment + b ) * 2;
			sp_listener = listener;		// the taps are rendered from it
			SP_MixVoice( sfx, &phase, 1.0, qfalse, &sp, NULL, out );
			if ( sp_imageSend )
				SP_MixImages( sp_rs.imageDest == SP_IMAGE_HOA5 ? bus : NULL );
			if ( p > 0 ) {
				n = SP_Read( sfx, &sendPhase, 1.0, qfalse, mono, NULL );
				for ( i = 0; i < sp_block; i++ )
					mono[i] *= sp.reflTarget;
				if ( fillBus ) {
					// the order-3 fill onto the bus before it is decoded, as the mix has it (#344)
					float *ch[SND_SH_CHANNELS( 3 )];
					for ( i = 0; i < SND_SH_CHANNELS( 3 ); i++ )
						ch[i] = AMB_BusInput( HOA_FarBus( bus ), i );
					SP_FillSend( slot, qtrue, n > 0 ? mono : NULL );
					SP_FillMixBus( ch, sp_hrtfGain, listener.axis );
				}
			}
			SP_MixBus( bus, out );
			if ( p > 0 ) {
				float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
				if ( tail ) {
					float field[RVB_OUTPUTS][SP_MAX_BLOCK], *fieldp[RVB_OUTPUTS];
					for ( i = 0; i < RVB_OUTPUTS; i++ ) {
						Com_Memset( field[i], 0, sp_block * sizeof( float ) );
						fieldp[i] = field[i];
					}
					if ( fill ) {
						if ( !fillBus )
							SP_FillSend( slot, qtrue, n > 0 ? mono : NULL );
						RVB_Process( tail, SP_FillTailIn( slot, n > 0 ? mono : NULL ), sp_block, fieldp );
					} else {
						RVB_Process( tail, n > 0 ? mono : NULL, sp_block, fieldp );
					}
					for ( i = 0; i < RVB_OUTPUTS; i++ ) {
						int k;
						for ( k = 0; k < sp_block; k++ )
							field[i][k] *= coupling;
					}
					if ( fillBus ) {
						SP_FillAdvance();
					} else if ( fill && sp_rs.fillOrder3 && sp_imageSend && sp_rs.imageDest == SP_IMAGE_EARLY3 ) {
						float *early[SND_SH_CHANNELS( 3 )];
						for ( i = 0; i < SND_SH_CHANNELS( 3 ); i++ )
							early[i] = sp_imageEarly[i];
						SP_FillMixBus( early, 1.0f, NULL );
						SP_FillAdvance();
					} else if ( fill ) {
						SP_FillMix( fieldp );
					}
					SP_TailsOut( &refl, fieldp, l, r );
					if ( sp_imageSend )
						SP_TailImagesOut( &refl, listener.axis, l, r );
				} else if ( lane ) {
					SP_LaneSend( lane, slot, n > 0 ? mono : NULL );
					SP_LaneEnd( lane, &laneState );
					SP_LaneOut( lane, l, r );
					if ( sp_imageSend && sp_rs.imageDest == SP_IMAGE_EARLY3 )
						SP_TailImagesOut( &refl, listener.axis, l, r );
				} else if ( !SPH_ReflectionsSplit() ) {
					SPH_ReflectionsProcess( slot, n > 0 ? mono : NULL, NULL );
					SP_ReflectionsOut( &refl, listener.axis, l, r, sp_imageSend );
				} else {
					// split with no lane of the test's (out of memory): the
					// reflections work in the lane's blocks, too big here
					Com_Memset( l, 0, sp_block * sizeof( float ) );
					Com_Memset( r, 0, sp_block * sizeof( float ) );
				}
				for ( i = 0; i < sp_block; i++ ) {
					out[i * 2] += l[i];
					out[i * 2 + 1] += r[i];
				}
			}
		}
	}
	SP_FreeVoice( &hrtf );
	SP_FreeBus( &bus );
	SP_FreeReflDecode( &refl );
	SP_LaneFree( &lane );
	if ( tail )
		RVB_Reset( tail );
	else
		SPH_ReflectionsReset( slot );
	sp_refl[slot].used = qfalse;
	hadImages = images != NULL;
	{
		// the energy fields (#17): the engine's tracer, and Steam Audio's response, at these places
		char map[MAX_QPATH];
		SP_LoadedMap( map, sizeof( map ) );
		SP_FieldTest( map, listener.origin, listener.axis, source, s_reflectionRays->integer, s_reflectionBounces->integer,
			s_reflectionDuration->value, s_reflectionOrder->integer );
	}
	if ( images ) {
		SP_ImageSync( NULL, NULL );
		IS_FreeLevel( &images );
		if ( sp_reflActive )
			SPH_ReflectionsSetImageSources( SPH_IMAGES_OFF );
	}
	sp_imageSend = qfalse;
	sp_listener = liveListener;
	if ( fill )
		SP_FillIdle();		// the live slots' lines start afresh

	for ( i = 0; i < total * 2; i++ ) {
		float v = buf[i];
		if ( v > 1.0f ) v = 1.0f;
		else if ( v < -1.0f ) v = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( v * 32767.0f ) );
	}
	f = FS_FOpenFileWrite( Cmd_Argv( 2 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_reflectionTest: couldn't open %s for writing\n", Cmd_Argv( 2 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
	}
	if ( hadImages )
		Com_Printf( "reflectiontest: image sources: %.2f taps a block over %i blocks\n",
			sp_stats.imageBlocks > blocksBefore ? (double)( sp_stats.imageTaps - tapsBefore ) / ( sp_stats.imageBlocks - blocksBefore ) : 0.0,
			sp_stats.imageBlocks - blocksBefore );
	Com_Printf( "reflectiontest: wrote %s (%s, %s%s%s)\n", Cmd_Argv( 2 ),
		( sp_renderer && s_spatialHRTF->integer ) ? "HRTF" : "stereo pan", tail ? "the engine's late tail" : SPH_ReflectionsDescribe(),
		hadImages ? ( fill ? ", the image sources' early part, the early fill" : ", the image sources' early part" ) : "",
		!tail && sp_lane ? va( ", in a lane of %i-frame blocks %i frames late", SPH_ReflectionsFrame(), SP_LaneDelay( sp_lane ) ) : "" );

	free( pcm );
	free( buf );
}

/*
================
S_Spatial_ReflectionOrderTest_f

s_reflectionOrderTest <lx> <ly> <lz> <sx> <sy> <sz>

Needs a loaded map and reflections at s_reflectionOrder 3 (#12). Simulates
the response from source s to listener l, then checks the order-3 split
(order 3 for s_reflectionEarlyTime, order 1 after) against single effects,
and prints how much of the response's energy is in orders 2 and 3, per
10 ms and after early times of 0.05, 0.1 and 0.2 s.
================
*/
static void S_Spatial_ReflectionOrderTest_f( void ) {
	static const float earlyTimes[] = { 0.05f, 0.1f, 0.2f };
	static sphOrderTest_t t;
	const int slot = SP_REFL_SLOTS - 1;
	vec3_t listenerOrigin, source, origins[SP_REFL_SLOTS], axis[3];
	qboolean active[SP_REFL_SLOTS];
	float highSum = 0.0f, totalMax = 0.0f;
	char line[1024];
	int i, b;

	if ( Cmd_Argc() < 7 ) {
		Com_Printf( "usage: s_reflectionOrderTest <lx> <ly> <lz> <sx> <sy> <sz>\n" );
		return;
	}
	if ( !sp_started || !sp_reflActive || SPH_ReflectionsEarlyOrder() != 3 ) {
		Com_Printf( "s_reflectionOrderTest: needs reflections at s_reflectionOrder 3, with s_reflectionEarlyTime between 0 and s_reflectionDuration\n" );
		return;
	}
	SP_ReflUpdateLevel( cl.mapname[0] ? cl.mapname
		: Cvar_VariableString( "mapname" )[0] ? va( "maps/%s.bsp", Cvar_VariableString( "mapname" ) ) : NULL );
	if ( !sp_reflMap[0] ) {
		Com_Printf( "s_reflectionOrderTest: no map loaded\n" );
		return;
	}
	for ( i = 0; i < 3; i++ ) {
		listenerOrigin[i] = atof( Cmd_Argv( 1 + i ) );
		source[i] = atof( Cmd_Argv( 4 + i ) );
	}
	AxisClear( axis );

	SP_TestBegin();
	Com_Memset( active, 0, sizeof( active ) );
	Com_Memset( origins, 0, sizeof( origins ) );
	// the place goes through the live slot's conversion; the test simulates
	// on simulators of its own (SPH_ReflectionsOrderTest)
	active[slot] = qtrue;
	VectorCopy( source, origins[slot] );
	SPH_ReflectionsSetSync( qtrue );
	SPH_ReflectionsUpdate( listenerOrigin, axis, (const vec3_t *)origins, active );
	SPH_ReflectionsSimulate();		// a normal step: builds the level's scene if it's new
	b = SPH_ReflectionsOrderTest( slot, &t );
	if ( !b ) {
		Com_Printf( "s_reflectionOrderTest: no response for that position\n" );
		return;
	}

	Com_Printf( "reflectionordertest: early %.3f s; largest differences relative to the order-3 peak %g: "
		"split at the early time, orders 0-1, against order 1 %.3g, orders 2-3 against order 3 for the early time %.3g; "
		"no early part against order 1 %.3g; early part the whole response against order 3 %.3g\n",
		t.earlySeconds, t.peak, t.diffLow / t.peak, t.diffHigh / t.peak, t.diffZero / t.peak, t.diffFull / t.peak );
	Com_Printf( "reflectionordertest: the early simulation's orders 0-1 against the main one's over the early time: "
		"largest difference %.3g of their peak %g\n", t.peakEarly > 0.0f ? t.diffSims / t.peakEarly : 0.0f, t.peakEarly );
	for ( b = 0; b < t.bins; b++ ) {
		highSum += t.high[b];
		totalMax = MAX( totalMax, t.total[b] );
	}
	for ( i = 0; i < ARRAY_LEN( earlyTimes ); i++ ) {
		const int first = (int)( earlyTimes[i] / t.binSeconds + 0.5f );
		float high = 0.0f, total = 0.0f;
		for ( b = first; b < t.bins; b++ ) {
			high += t.high[b];
			total += t.total[b];
		}
		Com_Printf( "reflectionordertest: after %.2f s: %.1f%% of the orders 2-3 energy, which is %.1f%% of the energy there\n",
			earlyTimes[i], highSum > 0.0f ? 100.0f * high / highSum : 0.0f, total > 0.0f ? 100.0f * high / total : 0.0f );
	}
	// per bin: the level in dB against the loudest bin, and the share in orders 2 and 3
	line[0] = '\0';
	for ( b = 0; b < t.bins && b < 50; b++ )
		Q_strcat( line, sizeof( line ), va( " %.0f/%.0f", t.total[b] > 0.0f && totalMax > 0.0f ? 10.0f * log10f( t.total[b] / totalMax ) : -999.0f,
			t.total[b] > 0.0f ? 100.0f * t.high[b] / t.total[b] : 0.0f ) );
	Com_Printf( "reflectionordertest: per %.0f ms, dB/%%orders 2-3:%s\n", t.binSeconds * 1000.0f, line );
}

/*
================
S_Spatial_ReflectionBorrowTest_f

s_reflectionBorrowTest <lx> <ly> <lz> <sx> <sy> <sz> [rounds]

Needs a loaded map and Steam Audio's reflections (#105). A response from
the simulation reaches only the first effect that runs with it: Steam
Audio's convolution effect swaps it in, and effects that run with it later
see nothing new. Slot A plays at s, heard from l (facing +x), and slot B
SP_BORROW_DIST units further along x. Each round, one simulation gives both
a new response; then B starts a new sound (SPH_ReflectionsReset), whose
position isn't simulated yet, and runs a block before A; then A's effect is
probed with an impulse. A received the round's response if its impulse
response changed. Then B starts a short sound (one block) at a new place,
followed by silence for longer than a response, and then its simulation: B
must be kept all along, so that the next sounds there can join it (Kris's
review). Prints how many rounds' responses A received, and whether B was
kept. Simulates synchronously. Runs the effects directly, in the mixer's
blocks, so it needs s_reflectionBlock 0 (no reflection lane, #14).
================
*/
#define SP_BORROW_DIST		64.0f		// units between the two slots
#define SP_BORROW_BLOCKS	4			// blocks of the impulse response compared
#define SP_BORROW_MAX		32			// rounds

// the reflections' response to an impulse into slot, after its history has rung out
static void SP_BorrowProbe( int slot, spReflDecode_t *refl, vec3_t axis[3], int flush, float *sig ) {
	float in[SP_MAX_BLOCK], l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	int b, i;

	for ( b = 0; b < flush; b++ ) {
		SPH_ReflectionsProcess( slot, NULL, NULL );
		SP_ReflectionsOut( refl, axis, l, r, qfalse );
	}
	for ( b = 0; b < SP_BORROW_BLOCKS; b++ ) {
		Com_Memset( in, 0, sizeof( in ) );
		in[0] = ( b == 0 ) ? 1.0f : 0.0f;
		SPH_ReflectionsProcess( slot, in, NULL );
		SP_ReflectionsOut( refl, axis, l, r, qfalse );
		for ( i = 0; i < sp_block; i++ ) {
			sig[( b * sp_block + i ) * 2] = l[i];
			sig[( b * sp_block + i ) * 2 + 1] = r[i];
		}
	}
}


static void S_Spatial_ReflectionBorrowTest_f( void ) {
	const int a = SP_REFL_SLOTS - 1, b = SP_REFL_SLOTS - 2;
	spListener_t listener;
	vec3_t origins[SP_REFL_SLOTS];
	qboolean active[SP_REFL_SLOTS];
	spReflDecode_t refl;
	float in[SP_MAX_BLOCK], l[SP_MAX_BLOCK], r[SP_MAX_BLOCK], *prev, *cur, *swap;
	qboolean kept;
	int rounds, received = 0, flush, size, k, i;

	if ( Cmd_Argc() < 7 ) {
		Com_Printf( "usage: s_reflectionBorrowTest <lx> <ly> <lz> <sx> <sy> <sz> [rounds]\n" );
		return;
	}
	if ( !sp_started || !sp_reflActive ) {
		Com_Printf( "s_reflectionBorrowTest: Steam Audio's reflections not active\n" );
		return;
	}
	if ( SPH_ReflectionsFrame() != sp_block ) {
		Com_Printf( "s_reflectionBorrowTest: the reflections run in %i-frame blocks and the mixer in %i: needs s_reflectionBlock 0\n",
			SPH_ReflectionsFrame(), sp_block );
		return;
	}
	// the client may not have the map yet when run straight after +map
	SP_ReflUpdateLevel( cl.mapname[0] ? cl.mapname
		: Cvar_VariableString( "mapname" )[0] ? va( "maps/%s.bsp", Cvar_VariableString( "mapname" ) ) : NULL );
	if ( !sp_reflMap[0] ) {
		Com_Printf( "s_reflectionBorrowTest: no map loaded\n" );
		return;
	}
	rounds = ( Cmd_Argc() > 7 ) ? atoi( Cmd_Argv( 7 ) ) : 4;
	rounds = MAX( 1, MIN( SP_BORROW_MAX, rounds ) );

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	listener.axis[0][0] = listener.axis[1][1] = listener.axis[2][2] = 1.0f;
	Com_Memset( active, 0, sizeof( active ) );
	Com_Memset( origins, 0, sizeof( origins ) );
	for ( i = 0; i < 3; i++ ) {
		listener.origin[i] = atof( Cmd_Argv( 1 + i ) );
		origins[a][i] = origins[b][i] = atof( Cmd_Argv( 4 + i ) );
	}
	origins[b][0] += SP_BORROW_DIST;
	active[a] = active[b] = qtrue;
	// the response rings for s_reflectionDuration, the diffusion a little longer
	flush = (int)( ( s_reflectionDuration->value + 0.5f ) * dma.speed / sp_block ) + 2;
	size = SP_BORROW_BLOCKS * sp_block * 2;

	SP_TestBegin();
	SPH_ReflectionsSetSync( qtrue );
	SPH_ReflectionsUpdate( listener.origin, listener.axis, (const vec3_t *)origins, active );
	SPH_ReflectionsReset( a );
	SPH_ReflectionsReset( b );
	SP_NewReflDecode( &refl );
	prev = calloc( size, sizeof( float ) );
	cur = calloc( size, sizeof( float ) );

	SPH_ReflectionsSimulate();
	SP_BorrowProbe( a, &refl, listener.axis, flush, prev );
	for ( k = 0; k < rounds; k++ ) {
		SPH_ReflectionsSimulate();		// new responses for both, waiting for their effects
		SPH_ReflectionsReset( b );		// a new sound at B: its position isn't simulated yet
		Com_Memset( in, 0, sizeof( in ) );
		in[0] = 1.0f;
		SPH_ReflectionsProcess( b, in, NULL );
		SP_ReflectionsOut( &refl, listener.axis, l, r, qfalse );
		SP_BorrowProbe( a, &refl, listener.axis, flush, cur );
		if ( memcmp( cur, prev, size * sizeof( float ) ) )
			received++;
		swap = prev;
		prev = cur;
		cur = swap;
	}
	// a short sound at a new place at B, then silence until its simulation: B is kept
	SPH_ReflectionsReset( b );
	Com_Memset( in, 0, sizeof( in ) );
	in[0] = 1.0f;
	kept = SPH_ReflectionsProcess( b, in, NULL );
	SP_ReflectionsOut( &refl, listener.axis, l, r, qfalse );
	for ( k = 0; k < flush && kept; k++ ) {
		kept = SPH_ReflectionsProcess( b, NULL, NULL );
		SP_ReflectionsOut( &refl, listener.axis, l, r, qfalse );
	}
	SPH_ReflectionsSimulate();

	SPH_ReflectionsReset( a );
	SPH_ReflectionsReset( b );
	SP_FreeReflDecode( &refl );
	free( prev );
	free( cur );
	Com_Printf( "borrowtest: slot A received %i of %i responses while slot B started new sounds beside it; "
		"B, a short sound at a new place, kept through %i silent blocks until its simulation: %s (%s)\n",
		received, rounds, flush, kept ? "yes" : "no", SPH_ReflectionsDescribe() );
}


/*
================
S_Spatial_LocalSoundTest_f

s_localSoundTest <sound>: starts <sound> through the game side as the
cgame and the UI do (#155), and reports whether it plays as a local sound
and how many reflection slots its voice feeds in SP_LOCAL_TEST_BLOCKS
blocks: by S_StartLocalSound, on CHAN_ANNOUNCER, on CHAN_LOCAL_SOUND, and
on the listener's own CHAN_BODY, and on its own CHAN_AUTO, where the game
plays the global speakers' sounds (#159). Run with no level loaded (the
menus), all five are local and feed no slot; with a level, the last two feed
a slot, unless the sound is a global speaker's that plays local
(SP_GlobalSpeakerSound). Stops every sound.
================
*/
#define SP_LOCAL_TEST_BLOCKS	8

static void S_Spatial_LocalSoundTest_f( void ) {
	static const char *const names[] = { "S_StartLocalSound", "CHAN_ANNOUNCER", "CHAN_LOCAL_SOUND", "own CHAN_BODY", "own CHAN_AUTO" };
	static const int chans[] = { CHAN_LOCAL_SOUND, CHAN_ANNOUNCER, CHAN_LOCAL_SOUND, CHAN_BODY, CHAN_AUTO };
	float buf[SP_MAX_BLOCK * 2];
	sfxHandle_t sfx;
	int k, i, b;

	if ( Cmd_Argc() < 2 ) {
		Com_Printf( "usage: s_localSoundTest <sound>\n" );
		return;
	}
	if ( !sp_started ) {
		Com_Printf( "s_localSoundTest: sound system not started\n" );
		return;
	}
	sfx = S_Spatial_RegisterSound( Cmd_Argv( 1 ), qfalse );
	SP_TestBegin();
	for ( k = 0; k < (int)ARRAY_LEN( names ); k++ ) {
		spChannel_t *ch = NULL;
		double phase = 0.0;
		int fed = 0;

		S_Spatial_ClearSoundBuffer();
		if ( k == 0 )
			S_Spatial_StartLocalSound( sfx, chans[k] );
		else
			S_Spatial_StartSound( NULL, sp_gameListener.entnum, chans[k], sfx );
		SP_Drain();		// the START reaches the render side
		for ( i = 0; i < MAX_CHANNELS; i++ ) {
			if ( sp_channels[i].sfx && sp_channels[i].seq == sp_startSeq )
				ch = &sp_channels[i];
		}
		if ( !ch ) {
			Com_Printf( "localsoundtest: %s: didn't start\n", names[k] );
			continue;
		}
		// what its voice feeds; the slots' own processing doesn't run here
		for ( i = 0; i < SP_REFL_SLOTS; i++ )
			sp_refl[i].fed = qfalse;
		for ( b = 0; b < SP_LOCAL_TEST_BLOCKS; b++ ) {
			Com_Memset( buf, 0, sizeof( buf ) );
			SP_MixVoice( ch->sfx, &phase, 1.0, qfalse, &ch->spatial, NULL, buf );
		}
		for ( i = 0; i < SP_REFL_SLOTS; i++ )
			fed += sp_refl[i].fed ? 1 : 0;
		Com_Printf( "localsoundtest: %s: local %i, head-locked %i, reflection slots fed %i (level %s, slots %s)\n",
			names[k], ch->spatial.reflKey == 0, ch->spatial.headLocked, fed,
			SP_LevelName()[0] ? SP_LevelName() : "none", sp_rs.slotsActive ? "running" : "off" );
	}
	S_Spatial_ClearSoundBuffer();
	SP_Drain();
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		sp_refl[i].fed = qfalse;
}

/*
================
S_Spatial_ImageSourceTest_f

s_imageSourceTest box <x> <y> <z> <sx> <sy> <sz> <lx> <ly> <lz>
s_imageSourceTest air <height> <output.wav>
s_imageSourceTest mover
s_imageSourceTest faces

box: the image sources (#16) in a shoebox room [0, x] x [0, y] x [0, z]
built in code, with the source at s and the listener at l: the paths of
orders 1 and 2 against Allen and Berkley's images (IS_BoxTest). Needs no
level.
air: one tap's render (SP_ImageAirTest), off a floor height units under the
listener and the source, so its path is 2 * height units, with air
absorption off (left) and on (right), SP_IMAGE_AIR_TEST_SECONDS of white
noise, both scaled by one factor (#218). Needs the image sources.
mover: a panel as an inline model, placed by poses, against the same panel
built in place (IS_MoverTest, #229). Needs no level.
faces: the faces the image sources reflect off, merged across a T-junction
and kept on their planes on a curved wall (IS_FacesTest, #273). Needs no
level.
================
*/
#define SP_IMAGE_AIR_TEST_SECONDS	2.0f
static void S_Spatial_ImageSourceTest_f( void ) {
	vec3_t v[3];
	int i;

	if ( Cmd_Argc() == 11 && !Q_stricmp( Cmd_Argv( 1 ), "box" ) ) {
		for ( i = 0; i < 9; i++ )
			v[i / 3][i % 3] = atof( Cmd_Argv( 2 + i ) );
		IS_BoxTest( v[0], v[1], v[2], dma.speed );
		return;
	}
	if ( Cmd_Argc() == 2 && !Q_stricmp( Cmd_Argv( 1 ), "mover" ) ) {
		IS_MoverTest();
		return;
	}
	if ( Cmd_Argc() == 2 && !Q_stricmp( Cmd_Argv( 1 ), "faces" ) ) {
		IS_FacesTest();
		return;
	}
	if ( Cmd_Argc() == 4 && !Q_stricmp( Cmd_Argv( 1 ), "air" ) ) {
		const float height = atof( Cmd_Argv( 2 ) );
		const int frames = (int)( SP_IMAGE_AIR_TEST_SECONDS * dma.speed ) / sp_block * sp_block;
		float *off, *on, peak = 0.0f, scale;
		short *pcm;
		fileHandle_t f;

		if ( !sp_started || !SP_ImageActive() ) {
			Com_Printf( "s_imageSourceTest air: needs the image sources (s_backend spatial, with s_hrtfRenderer hoa5 or MagLS tables)\n" );
			return;
		}
		off = calloc( frames, sizeof( float ) );
		on = calloc( frames, sizeof( float ) );
		pcm = calloc( frames * 2, sizeof( short ) );
		if ( !off || !on || !pcm ) {
			free( off ); free( on ); free( pcm );
			return;
		}
		SP_TestBegin();
		if ( !SP_ImageAirTest( height, frames, off, on ) ) {
			Com_Printf( "s_imageSourceTest air: no render\n" );
		} else {
			for ( i = 0; i < frames; i++ )
				peak = MAX( peak, MAX( fabsf( off[i] ), fabsf( on[i] ) ) );
			scale = peak > 0.0f ? 0.5f / peak : 1.0f;
			for ( i = 0; i < frames; i++ ) {
				pcm[i * 2] = LittleShort( (short)lrintf( off[i] * scale * 32767.0f ) );
				pcm[i * 2 + 1] = LittleShort( (short)lrintf( on[i] * scale * 32767.0f ) );
			}
			f = FS_FOpenFileWrite( Cmd_Argv( 3 ) );
			if ( f == FS_INVALID_HANDLE ) {
				Com_Printf( S_COLOR_YELLOW "s_imageSourceTest air: couldn't open %s for writing\n", Cmd_Argv( 3 ) );
			} else {
				SP_WriteWavHeader( f, frames, dma.speed );
				FS_Write( pcm, frames * 2 * sizeof( short ), f );
				FS_FCloseFile( f );
				Com_Printf( "imagesourcetest: air: wrote %s, a tap's path of %.0f units (%.1f m), off left and on right, %i Hz\n",
					Cmd_Argv( 3 ), 2.0f * height, 2.0f * height / SP_UNITS_PER_METRE, dma.speed );
			}
		}
		free( off );
		free( on );
		free( pcm );
		return;
	}
	Com_Printf( "usage: s_imageSourceTest box <x> <y> <z> <sx> <sy> <sz> <lx> <ly> <lz>\n"
		"       s_imageSourceTest air <height> <output.wav>\n"
		"       s_imageSourceTest mover\n"
		"       s_imageSourceTest faces\n" );
}

/*
================
S_Spatial_PathingDoorTest_f

s_pathingDoorTest <lx> <ly> <lz> <sx> <sy> <sz>

The engine's paths from s to l with the doors and platforms as they stand,
and raised clear (PTH_MoverTest, #277). Needs s_pathingEngine engine and a
level; bakes the level first if needed.
================
*/
static void S_Spatial_PathingDoorTest_f( void ) {
	static spPoseSet_t standing;
	vec3_t listener, source;
	char map[MAX_QPATH];
	int i;

	if ( Cmd_Argc() < 7 ) {
		Com_Printf( "usage: s_pathingDoorTest <lx> <ly> <lz> <sx> <sy> <sz>\n" );
		return;
	}
	if ( !sp_started || !SP_EnginePathing() ) {
		Com_Printf( "s_pathingDoorTest: needs s_backend spatial and s_pathingEngine engine\n" );
		return;
	}
	SP_LoadedMap( map, sizeof( map ) );
	if ( !map[0] ) {
		Com_Printf( "s_pathingDoorTest: no map loaded\n" );
		return;
	}
	SP_PathGraphForLevel( map );
	if ( !PTH_Ready() ) {
		Com_Printf( "s_pathingDoorTest: pathing not ready (%s)\n", PTH_Describe() );
		return;
	}
	for ( i = 0; i < 3; i++ ) {
		listener[i] = atof( Cmd_Argv( 1 + i ) );
		source[i] = atof( Cmd_Argv( 4 + i ) );
	}
	SP_UpdateMovers();
	SP_MoverPoses( &standing );
	PTH_MoverTest( &standing, listener, source );
}

/*
================
S_Spatial_PathingTest_f

s_pathingTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz>

Needs a loaded map, reflections and pathing. Renders <sound> at s heard
from l (facing +x) three times: the direct sound (with occlusion), direct
plus what comes round obstacles, and only what comes round. Bakes the
level first if needed. Simulates synchronously, so it is repeatable.
================
*/
static void S_Spatial_PathingTest_f( void ) {
	const int slot = SP_REFL_SLOTS - 1;
	spListener_t listener;
	vec3_t source, origins[SP_REFL_SLOTS];
	qboolean active[SP_REFL_SLOTS];
	spSfx_t *sfx;
	fileHandle_t f;
	float *buf, sendLevel = 0.0f, occl = 0.0f, loss[SP_OCCL_BANDS];
	vec3_t arrival = { 0, 0, 0 }, angles = { 0, 0, 0 };
	float spread = 0.0f, pathGain = 0.0f, pathEq[3] = { 0, 0, 0 };
	qboolean haveArrival = qfalse;
	short *pcm;
	void *hrtf;
	srBus_t *bus;
	spReflDecode_t refl;
	pthPath_t paths[PTH_MAX_PATHS];
	pthVoices_t pathVoices;
	const qboolean engine = SP_EnginePathing();
	char map[MAX_QPATH];
	int numPaths = 0;
	int segment, total, p, i;

	if ( Cmd_Argc() < 9 ) {
		Com_Printf( "usage: s_pathingTest <sound> <output.wav> <lx> <ly> <lz> <sx> <sy> <sz> [listener yaw]\n" );
		return;
	}
	if ( !sp_started || !SP_SlotsActive() ) {
		Com_Printf( "s_pathingTest: no pathing (needs s_backend spatial, and Steam Audio's reflections or s_pathingEngine engine)\n" );
		return;
	}
	SP_LoadedMap( map, sizeof( map ) );
	if ( !map[0] ) {
		Com_Printf( "s_pathingTest: no map loaded\n" );
		return;
	}
	SP_ReflUpdateLevel( map );
	sfx = SP_FindSfx( Cmd_Argv( 1 ) );
	if ( !sfx || sfx->defaultSound || !sfx->data ) {
		Com_Printf( S_COLOR_YELLOW "s_pathingTest: couldn't load %s\n", Cmd_Argv( 1 ) );
		return;
	}

	Com_Memset( &listener, 0, sizeof( listener ) );
	listener.entnum = ENTITYNUM_NONE;
	angles[YAW] = Cmd_Argc() > 9 ? atof( Cmd_Argv( 9 ) ) : 0.0f;
	AnglesToAxis( angles, listener.axis );
	for ( i = 0; i < 3; i++ ) {
		listener.origin[i] = atof( Cmd_Argv( 3 + i ) );
		source[i] = atof( Cmd_Argv( 6 + i ) );
	}

	SP_TestBegin();
	Com_Memset( active, 0, sizeof( active ) );
	Com_Memset( origins, 0, sizeof( origins ) );
	active[slot] = qtrue;
	VectorCopy( source, origins[slot] );
	if ( sp_reflActive ) {
		SPH_ReflectionsSetSync( qtrue );
		SPH_PathingSetEnabled( s_pathing->integer != 0 );
		SPH_PathingSetRender( sp_rs.pathSource ? 1 : 0 );
		SPH_ReflectionsUpdate( listener.origin, listener.axis, (const vec3_t *)origins, active );
		SPH_PathsSetListener( listener.axis );		// with the lane (#14), the paths' own
		SPH_ReflectionsReset( slot );
		SPH_ReflectionsSimulate();		// picks up the level, baking its paths if needed
		SP_PathingSaveBakes();
	}
	if ( engine ) {
		SP_PathGraphForLevel( map );
		numPaths = PTH_FindPaths( listener.origin, source, paths, PTH_MAX_PATHS );
	}
	SP_SyncSettings();				// with the level's pathing ready
	SP_Drain();
	if ( engine ? !PTH_Ready() : !sp_pathReady ) {
		Com_Printf( "s_pathingTest: pathing not ready (%s)\n", engine ? PTH_Describe() : SPH_ReflectionsDescribe() );
		return;
	}

	segment = ( ( sfx->frames + (int)( 0.5f * dma.speed ) + sp_block - 1 ) / sp_block ) * sp_block;
	total = segment * 3;
	buf = calloc( total * 2, sizeof( float ) );
	pcm = malloc( total * 2 * sizeof( short ) );
	bus = SP_NewBus();
	hrtf = SP_NewVoice( bus );
	SP_NewReflDecode( &refl );

	for ( p = 0; p < 3; p++ ) {
		spSpatial_t sp;
		spOcclState_t os;
		double phase = 0.0, sendPhase = 0.0;
		float *out;
		int b;

		Com_Memset( &sp, 0, sizeof( sp ) );
		Com_Memset( &os, 0, sizeof( os ) );
		sp.hrtf = hrtf;
		SP_ClearVoice( hrtf );
		if ( sp_reflActive ) {
			SPH_ReflectionsReset( slot );
			SPH_ReflectionsSimulate();
		}
		SP_TestSpatialize( &sp, &os, &listener, source, SP_MASTER_VOL, 0.0f );
		if ( engine ) {
			// each run from silence, as Steam Audio's slot is reset above
			PTHV_Init( &pathVoices, sp_renderer, bus, (float)dma.speed );
			PTHV_CreateVoices( &pathVoices );
			PTHV_SetPaths( &pathVoices, paths, numPaths );
		}
		if ( p == 0 && engine && numPaths ) {
			// the paths' mean arrival in the listener's frame, weighted by the middle band, as Steam Audio reports it
			vec3_t mean = { 0, 0, 0 };
			int k;
			pathGain = 0.0f;
			for ( k = 0; k < numPaths; k++ ) {
				VectorMA( mean, paths[k].gain[1], paths[k].arrival, mean );
				pathGain += paths[k].gain[1];
				for ( i = 0; i < 3; i++ )
					pathEq[i] += paths[k].gain[i];
			}
			for ( i = 0; i < 3; i++ )
				pathEq[i] /= pathGain;
			spread = VectorLength( mean ) / pathGain;
			VectorNormalize( mean );
			for ( i = 0; i < 3; i++ )
				arrival[i] = DotProduct( mean, listener.axis[i] );
			haveArrival = qtrue;
		} else if ( p == 0 && !engine ) {
			haveArrival = SPH_PathingArrival( slot, arrival, &spread, &pathGain, pathEq );
		}
		occl = sp.occlAmount;
		VectorCopy( sp.occlTarget, loss );
		sendLevel = sp.pathTarget;
		if ( p == 2 )
			sp.monoTarget = sp.monoCurrent = sp.target[0] = sp.target[1] = sp.current[0] = sp.current[1] = 0.0f;

		for ( b = 0; b < segment; b += sp_block ) {
			float mono[SP_MAX_BLOCK], l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
			int n = 0;
			out = buf + ( p * segment + b ) * 2;
			SP_MixVoice( sfx, &phase, 1.0, qfalse, &sp, NULL, out );
			if ( p > 0 ) {
				n = SP_Read( sfx, &sendPhase, 1.0, qfalse, mono, NULL );
				for ( i = 0; i < sp_block; i++ )
					mono[i] *= sendLevel;
			}
			if ( p > 0 && engine ) {
				// the engine's paths go into the bus before it is mixed
				Com_Memset( l, 0, sizeof( l ) );
				Com_Memset( r, 0, sizeof( r ) );
				PTHV_Render( &pathVoices, n > 0 ? mono : NULL, listener.axis, sp_block, l, r );
				for ( i = 0; i < sp_block; i++ ) {
					out[i * 2] += l[i];
					out[i * 2 + 1] += r[i];
				}
			}
			SP_MixBus( bus, out );
			if ( p > 0 && !engine && SPH_ReflectionsSplit() ) {
				// the lane (#14) leaves the paths here, and the slot has no reflections to play
				SPH_PathsProcess( slot, n > 0 ? mono : NULL );
				Com_Memset( l, 0, sizeof( l ) );
				Com_Memset( r, 0, sizeof( r ) );
				SP_PathsOut( &refl, listener.axis, l, r );
				for ( i = 0; i < sp_block; i++ ) {
					out[i * 2] += l[i];
					out[i * 2 + 1] += r[i];
				}
			} else if ( p > 0 && !engine ) {
				SPH_ReflectionsProcess( slot, NULL, n > 0 ? mono : NULL );
				SP_ReflectionsOut( &refl, listener.axis, l, r, qfalse );
				for ( i = 0; i < sp_block; i++ ) {
					out[i * 2] += l[i];
					out[i * 2 + 1] += r[i];
				}
			}
		}
		if ( engine )
			PTHV_Free( &pathVoices );
	}
	SP_FreeVoice( &hrtf );
	SP_FreeBus( &bus );
	SP_FreeReflDecode( &refl );
	SPH_ReflectionsReset( slot );
	sp_refl[slot].used = qfalse;

	for ( i = 0; i < total * 2; i++ ) {
		float v = buf[i];
		if ( v > 1.0f ) v = 1.0f;
		else if ( v < -1.0f ) v = -1.0f;
		pcm[i] = LittleShort( (short)lrintf( v * 32767.0f ) );
	}
	f = FS_FOpenFileWrite( Cmd_Argv( 2 ) );
	if ( f == FS_INVALID_HANDLE ) {
		Com_Printf( S_COLOR_YELLOW "s_pathingTest: couldn't open %s for writing\n", Cmd_Argv( 2 ) );
	} else {
		SP_WriteWavHeader( f, total, dma.speed );
		FS_Write( pcm, total * 2 * sizeof( short ), f );
		FS_FCloseFile( f );
	}
	if ( haveArrival ) {
		// arrival as azimuth (degrees, + to the left) and elevation, in the listener's frame;
		// clear: how far the listener can see along it (a path comes in through open space)
		vec3_t world, end;
		trace_t tr;
		for ( i = 0; i < 3; i++ )
			world[i] = arrival[0] * listener.axis[0][i] + arrival[1] * listener.axis[1][i] + arrival[2] * listener.axis[2][i];
		VectorMA( listener.origin, 4096.0f, world, end );
		CM_BoxTrace( &tr, listener.origin, end, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
		Com_Printf( "pathingtest: arrival=%.3f/%.3f/%.3f azimuth=%.1f elevation=%.1f spread=%.3f pathgain=%.4f eq=%.3f/%.3f/%.3f clear=%.0f\n",
			arrival[0], arrival[1], arrival[2], RAD2DEG( atan2f( arrival[1], arrival[0] ) ),
			RAD2DEG( asinf( Com_Clamp( -1.0f, 1.0f, arrival[2] ) ) ), spread, pathGain, pathEq[0], pathEq[1], pathEq[2], tr.fraction * 4096.0f );
	}
	Com_Printf( "pathingtest: occlusion=%.3f loss=%.1f/%.1f/%.1f send=%.4f wrote %s (%s)\n", occl, loss[0], loss[1], loss[2],
		sendLevel, Cmd_Argv( 2 ), engine ? va( "engine pathing: %s, %i paths", PTH_Describe(), numPaths ) : SPH_ReflectionsDescribe() );

	free( pcm );
	free( buf );
}

// =======================================================================
// Init
// =======================================================================

/*
================
S_Spatial_MapSpeakers_f

s_mapSpeakers [check]: the looping speakers of the map's entities (#92),
then how many of the loops playing now are map speakers: those that
S_AddRealLoopingSound added and, of them, how many the entities match (all,
when the cgame is baseq3's), and how many that S_AddLoopingSound added the
entities match (CPMA's speakers); then the one-shot and global speakers
(#159). With check:
- a loop of S_AddLoopingSound's kind is put at each looping speaker's
  origin, playing its sound, and then SP_SPEAKER_CHECK_OFF units off on x:
  it must match at the origin and not off it;
- each one-shot speaker's sound, at its origin, must take the width with
  s_ambientOneShots on and not off, and not SP_SPEAKER_CHECK_OFF units off;
  a loop's sound at a loop's origin isn't a one-shot;
- each global speaker's sound on the listener's CHAN_AUTO must play local
  with s_globalSpeakersLocal on, and off only when it is narration; never on
  another channel or entity; the one-shot and looping speakers' sounds there
  aren't global.
The checks call the decisions SP_StartSound makes (SP_MatchSpeaker,
SP_OneShotSpeaker, SP_GlobalSpeakerSound).
================
*/
#define SP_SPEAKER_CHECK_OFF	( SPK_MATCH_DIST + 1.0f )	// just past the match's reach

static const char *SP_SizeFromName( spkSizeFrom_t from ) {
	return from == SPK_SIZE_KEY ? "key" : from == SPK_SIZE_TABLE ? "table" : "none";
}

// s_mapSpeakers check's sizes (#159 item 3): SPK_SizeOf's order on made-up
// speakers, a radius key over the table over none, for a sound in the table
// and one that isn't; the table's own first sound and a wind
static void S_Spatial_SpeakerSizesCheck( void ) {
	static const struct {
		const char	*sound;		// NULL: the table's first sound
		float		key;
	} cases[] = { { NULL, 100.0f }, { NULL, 0.0f }, { "sound/world/wind1.wav", 72.0f }, { "sound/world/wind1.wav", 0.0f } };
	float tableSize;
	const char *inTable = SPK_TableSize( 0, &tableSize );
	int i;

	for ( i = 0; i < (int)ARRAY_LEN( cases ); i++ ) {
		const char *sound = cases[i].sound ? cases[i].sound : inTable;
		spkSizeFrom_t from;
		const float size = SPK_SizeOf( sound, cases[i].key, &from );
		Com_Printf( "mapspeakers: check sizes: %s with radius key %g: %g from %s (the table has %g)\n", sound, cases[i].key, size,
			SP_SizeFromName( from ), cases[i].sound ? 0.0f : tableSize );
	}
}

// s_mapSpeakers check's one-shot and global speakers (#159)
static void S_Spatial_SpeakerKindsCheck( void ) {
	const int listener = sp_gameListener.entnum;
	int i, tried = 0, wide = 0, off = 0, offAway = 0, loops = 0, loopsTried = 0;
	int gTried = 0, gLocal = 0, gOff = 0, gChannel = 0, gEntity = 0, others = 0, othersTried = 0, narration = 0, narrationOff = 0;
	spkKind_t kind;

	for ( i = 0; i < SPK_NumSpeakers( SPK_ONESHOT ); i++ ) {
		const spkSpeaker_t *s = SPK_Speaker( SPK_ONESHOT, i );
		const spSfx_t *sfx = SP_FindSfx( s->sound );
		vec3_t away;
		if ( !sfx || sfx->defaultSound )
			continue;
		tried++;
		wide += SP_OneShotSpeaker( s->origin, sfx, qtrue ) ? 1 : 0;
		off += SP_OneShotSpeaker( s->origin, sfx, qfalse ) ? 1 : 0;
		VectorCopy( s->origin, away );
		away[0] += SP_SPEAKER_CHECK_OFF;
		offAway += SP_OneShotSpeaker( away, sfx, qtrue ) ? 1 : 0;
	}
	for ( i = 0; i < SPK_NumSpeakers( SPK_LOOP ); i++ ) {
		const spkSpeaker_t *s = SPK_Speaker( SPK_LOOP, i );
		const spSfx_t *sfx = SP_FindSfx( s->sound );
		if ( !sfx || sfx->defaultSound )
			continue;
		loopsTried++;
		loops += SP_OneShotSpeaker( s->origin, sfx, qtrue ) ? 1 : 0;
	}
	Com_Printf( "mapspeakers: check one-shots: of %i speakers, %i wide at their origin, %i with s_ambientOneShots 0, %i %g units off; %i of %i loops\n",
		tried, wide, off, offAway, SP_SPEAKER_CHECK_OFF, loops, loopsTried );

	for ( i = 0; i < SPK_NumSpeakers( SPK_GLOBAL ); i++ ) {
		const spkSpeaker_t *s = SPK_Speaker( SPK_GLOBAL, i );
		const spSfx_t *sfx = SP_FindSfx( s->sound );
		if ( !sfx || sfx->defaultSound )
			continue;
		gTried++;
		gLocal += SP_GlobalSpeakerSound( listener, CHAN_AUTO, NULL, sfx, qtrue ) ? 1 : 0;
		if ( !Q_stricmpn( s->sound, SP_NARRATION, (int)strlen( SP_NARRATION ) ) ) {
			narration++;
			narrationOff += SP_GlobalSpeakerSound( listener, CHAN_AUTO, NULL, sfx, qfalse ) ? 1 : 0;
		} else {
			gOff += SP_GlobalSpeakerSound( listener, CHAN_AUTO, NULL, sfx, qfalse ) ? 1 : 0;
		}
		gChannel += SP_GlobalSpeakerSound( listener, CHAN_VOICE, NULL, sfx, qtrue ) ? 1 : 0;
		gEntity += SP_GlobalSpeakerSound( ENTITYNUM_WORLD, CHAN_AUTO, NULL, sfx, qtrue ) ? 1 : 0;
	}
	for ( kind = SPK_LOOP; kind <= SPK_ONESHOT; kind++ ) {
		for ( i = 0; i < SPK_NumSpeakers( kind ); i++ ) {
			const spkSpeaker_t *s = SPK_Speaker( kind, i );
			const spSfx_t *sfx = SP_FindSfx( s->sound );
			if ( !sfx || sfx->defaultSound || SPK_HasSound( SPK_GLOBAL, s->sound ) )
				continue;		// a sound that a global speaker plays too is global wherever it plays
			othersTried++;
			others += SP_GlobalSpeakerSound( listener, CHAN_AUTO, NULL, sfx, qtrue ) ? 1 : 0;
		}
	}
	Com_Printf( "mapspeakers: check globals: of %i speakers, %i local on the listener's CHAN_AUTO, %i of the %i atmosphere with s_globalSpeakersLocal 0, "
		"%i of the %i narration, %i on CHAN_VOICE, %i on the world; %i of %i other speakers' sounds\n",
		gTried, gLocal, gOff, gTried - narration, narrationOff, narration, gChannel, gEntity, others, othersTried );
}

/*
================
S_Spatial_SurfaceMaterials_f

s_surfaceMaterials [map]: the material each shader of the level loaded (or
maps/<map>.bsp) gives its surfaces in the sound geometry, and where from:
the level's own (#257) or the guess from flags and name.
================
*/
static void S_Spatial_SurfaceMaterials_f( void ) {
	char map[MAX_QPATH];
	if ( Cmd_Argc() > 1 ) {
		const char *arg = Cmd_Argv( 1 );
		if ( strchr( arg, '/' ) )
			Q_strncpyz( map, arg, sizeof( map ) );
		else
			Com_sprintf( map, sizeof( map ), "maps/%s.bsp", arg );
	} else {
		SP_LoadedMap( map, sizeof( map ) );
	}
	if ( !map[0] ) {
		Com_Printf( "usage: s_surfaceMaterials [map]; with no map, the level loaded\n" );
		return;
	}
	SP_PrintSurfaceMaterials( map );
}

static void S_Spatial_MapSpeakers_f( void ) {
	int i, n, real = 0, realMatched = 0, other = 0, otherMatched = 0;

	SPK_SetMap( SP_LevelName(), SP_LevelKey() );
	n = SPK_NumSpeakers( SPK_LOOP );
	Com_Printf( "mapspeakers: %s: %i looping speakers\n", SPK_MapName()[0] ? SPK_MapName() : "no map", n );
	for ( i = 0; i < n; i++ ) {
		const spkSpeaker_t *s = SPK_Speaker( SPK_LOOP, i );
		Com_Printf( "speaker %i: %.0f %.0f %.0f %s %s\n", i, s->origin[0], s->origin[1], s->origin[2],
			( s->spawnflags & 1 ) ? "looped-on" : "looped-off", s->sound );
	}
	Com_Printf( "mapspeakers: %i one-shot speakers, %i global speakers\n", SPK_NumSpeakers( SPK_ONESHOT ), SPK_NumSpeakers( SPK_GLOBAL ) );
	for ( i = 0; i < SPK_NumSpeakers( SPK_ONESHOT ); i++ ) {
		const spkSpeaker_t *s = SPK_Speaker( SPK_ONESHOT, i );
		Com_Printf( "one-shot speaker %i: %.0f %.0f %.0f %s\n", i, s->origin[0], s->origin[1], s->origin[2], s->sound );
	}
	for ( i = 0; i < SPK_NumSpeakers( SPK_GLOBAL ); i++ ) {
		const spkSpeaker_t *s = SPK_Speaker( SPK_GLOBAL, i );
		Com_Printf( "global speaker %i: %.0f %.0f %.0f %s\n", i, s->origin[0], s->origin[1], s->origin[2], s->sound );
	}
	// the sizes (#159 item 3): the table, and each looping speaker's with where it came from
	for ( i = 0; ; i++ ) {
		float size;
		const char *sound = SPK_TableSize( i, &size );
		if ( !sound )
			break;
		Com_Printf( "speaker size table %i: %s %g\n", i, sound, size );
	}
	for ( i = 0; i < n; i++ ) {
		const spkSpeaker_t *s = SPK_Speaker( SPK_LOOP, i );
		Com_Printf( "speaker size %i: %.0f %.0f %.0f %s %g %s\n", i, s->origin[0], s->origin[1], s->origin[2], s->sound, s->size,
			SP_SizeFromName( s->sizeFrom ) );
	}
	for ( i = 0; i < sp_gameLoopsHigh; i++ ) {
		spGameEntity_t *ent = &sp_gameEntities[i];
		if ( !ent->active || !ent->sfx )
			continue;
		if ( ent->kill ) {
			other++;
			otherMatched += SP_MatchSpeaker( ent ) ? 1 : 0;
		} else {
			real++;
			realMatched += SP_MatchSpeaker( ent ) ? 1 : 0;
		}
	}
	Com_Printf( "mapspeakers: loops now: %i from S_AddRealLoopingSound, %i of them matched; %i from S_AddLoopingSound, %i of them matched\n",
		real, realMatched, other, otherMatched );

	if ( Cmd_Argc() > 1 && !Q_stricmp( Cmd_Argv( 1 ), "check" ) ) {
		int tried = 0, at = 0, off = 0, sized = 0;
		for ( i = 0; i < n; i++ ) {
			const spkSpeaker_t *s = SPK_Speaker( SPK_LOOP, i );
			spGameEntity_t ent;
			Com_Memset( &ent, 0, sizeof( ent ) );
			ent.kill = qtrue;		// as S_AddLoopingSound adds it
			ent.sfx = SP_FindSfx( s->sound );
			if ( !ent.sfx || ent.sfx->defaultSound )
				continue;
			tried++;
			VectorCopy( s->origin, ent.origin );
			at += SP_MatchSpeaker( &ent ) ? 1 : 0;
			sized += ( ent.matched && ent.matchSize == s->size ) ? 1 : 0;
			ent.origin[0] += SP_SPEAKER_CHECK_OFF;
			off += SP_MatchSpeaker( &ent ) ? 1 : 0;
		}
		Com_Printf( "mapspeakers: check: of %i speakers, %i matched by a loop at their origin, %i by one %g units off; %i with their own size\n",
			tried, at, off, SP_SPEAKER_CHECK_OFF, sized );
		S_Spatial_SpeakerSizesCheck();
		S_Spatial_SpeakerKindsCheck();
	}
}


/*
================
S_Spatial_LevelKeyTest_f

s_levelKeyTest: as if a new gamestate had brought another build of the
level's map under the same name (#159), the map's checksum seen as changed
(sp_levelSalt), with the level-change paths run as each frame runs them.
Every user that builds for the level must rebuild: the speaker list, the
reflections and image sources, the engine tail's rooms, and the engine's
pathing graph. Prints which did, n/a for those not running. The next frame rebuilds them for the real
level. Needs a level.
================
*/
static void S_Spatial_LevelKeyTest_f( void ) {
	char before[MAX_QPATH + 16], after[MAX_QPATH + 16];
	const char *name = SP_LevelName();
	int gen0, gen1;

	if ( !sp_started || !name[0] ) {
		Com_Printf( "s_levelKeyTest: needs a level\n" );
		return;
	}
	Q_strncpyz( before, SP_LevelKey(), sizeof( before ) );
	gen0 = SPK_SetMap( name, before );
	sp_levelSalt++;
	Q_strncpyz( after, SP_LevelKey(), sizeof( after ) );
	gen1 = SPK_SetMap( name, after );
	SP_ReflUpdateLevel( NULL );
	SP_PathUpdateLevel();
	Com_Printf( "levelkeytest: %s -> %s: speakers %s, reflections %s, image sources %s, rooms %s, pathing %s\n", before, after,
		gen1 != gen0 ? "rebuilt" : "kept",
		!sp_reflActive ? "n/a" : Q_stricmp( sp_reflKey, after ) ? "kept" : "rebuilt",
		!SP_ImageWanted() ? "n/a" : Q_stricmp( sp_imageKey, after ) ? "kept" : "rebuilt",
		!sp_tailActive ? "n/a" : Q_stricmp( SP_RoomLevel(), after ) ? "kept" : "rebuilt",
		!SP_EnginePathing() ? "n/a" : Q_stricmp( sp_pathKey, after ) ? "kept" : "rebuilt" );
	sp_levelSalt--;
}


/*
================
S_Spatial_WidthTest_f

s_spatialWidthTest [step]: for widths (half-angles) from 0 to 180 degrees in
steps of step degrees (default 15), the level for pink noise from sources
all over the sphere, in dB relative to point sources, and the interaural
cross-correlation of one source straight ahead (SPR_WidthResponse, #88),
through the HRTF renderer and the spread bus. Needs the spread bus.
================
*/
static void S_Spatial_WidthTest_f( void ) {
	const int step = Cmd_Argc() > 1 ? atoi( Cmd_Argv( 1 ) ) : 15;
	float level0 = 0.0f;
	int deg;

	if ( !sp_started || !sp_renderer ) {
		Com_Printf( "s_spatialWidthTest: no HRTF renderer\n" );
		return;
	}
	if ( step < 1 || step > 180 ) {
		Com_Printf( "usage: s_spatialWidthTest [step in degrees, 1 to 180]\n" );
		return;
	}
	if ( !sp_spread ) {
		Com_Printf( "widthtest: no spread bus (%s)\n", SPR_Describe() );
		return;
	}
	SP_TestBegin();
	for ( deg = 0; deg <= 180; deg += step ) {
		float level, iacc;
		if ( !SPR_WidthResponse( sp_renderer, dma.speed, sp_block, DEG2RAD( deg ), &level, &iacc ) ) {
			Com_Printf( "s_spatialWidthTest: the renderer made no voices\n" );
			return;
		}
		if ( deg == 0 )
			level0 = level;
		Com_Printf( "widthtest: %s renderer, width %i: level %+.2f dB, iacc %.3f\n", sp_renderer->name, deg,
			( level0 > 0.0f && level > 0.0f ) ? 20.0f * log10f( level / level0 ) : 0.0f, iacc );
	}
}


/*
================
S_Spatial_CostTest_f

s_spatialCostTest <voices> [seconds] [width]: the HRTF renderer's time for
that many voices at once (#10 compares the renderers at 8, 32 and 96). Each
voice plays its own pink noise and circles the listener at its own speed (60
to 360 degrees per second) and elevation, so every voice moves in every
block. Only the renderer is timed: every voice's Process, then its bus if it
has one. With a width in degrees (#88), every voice is that wide and the
spread bus's split and mix are timed with it.
================
*/
#define SP_COST_MAX_VOICES	256

static void S_Spatial_CostTest_f( void ) {
	static float in[SP_COST_MAX_VOICES][SP_MAX_BLOCK];
	static sndPinkNoise_t pink[SP_COST_MAX_VOICES];
	void *voices[SP_COST_MAX_VOICES];
	srPose_t poses[SP_COST_MAX_VOICES];
	static sprVoice_t split[SP_COST_MAX_VOICES];
	float direct[SP_MAX_BLOCK];
	sprBus_t *spread = NULL;
	float width = 0.0f;
	float l[SP_MAX_BLOCK], r[SP_MAX_BLOCK];
	srBus_t *bus;
	int numVoices, blocks, timed = 0, b, v;
	int64_t us = 0;

	if ( Cmd_Argc() < 2 ) {
		Com_Printf( "usage: s_spatialCostTest <voices> [seconds] [width in degrees]\n" );
		return;
	}
	if ( !sp_started || !sp_renderer ) {
		Com_Printf( "s_spatialCostTest: no HRTF renderer\n" );
		return;
	}
	numVoices = atoi( Cmd_Argv( 1 ) );
	if ( numVoices < 1 || numVoices > SP_COST_MAX_VOICES ) {
		Com_Printf( "s_spatialCostTest: 1 to %i voices\n", SP_COST_MAX_VOICES );
		return;
	}
	blocks = (int)( ( Cmd_Argc() > 2 ? atof( Cmd_Argv( 2 ) ) : 10.0 ) * dma.speed / sp_block );
	if ( blocks < 8 )
		blocks = 8;

	SP_TestBegin();
	if ( Cmd_Argc() > 3 ) {
		width = DEG2RAD( Com_Clamp( 0.0f, 180.0f, atof( Cmd_Argv( 3 ) ) ) );
		if ( width > 0.0f && !( spread = SPR_CreateBus( sp_renderer ) ) ) {
			Com_Printf( "s_spatialCostTest: no spread bus (%s)\n", SPR_Describe() );
			return;
		}
		Com_Memset( split, 0, sizeof( split ) );
	}

	bus = SP_NewBus();
	for ( v = 0; v < numVoices; v++ ) {
		voices[v] = SP_NewVoice( bus );
		if ( !voices[v] ) {
			Com_Printf( "s_spatialCostTest: the renderer made %i voices\n", v );
			numVoices = v;
			break;
		}
		SND_PinkNoiseInit( &pink[v], 1000 + v );
		VectorSet( poses[v].dir, 1.0f, 0.0f, 0.0f );
		poses[v].width = width;
		poses[v].distance = 0.0f;
	}

	for ( b = 0; b < blocks && numVoices; b++ ) {
		const double t = (double)( b + 1 ) * sp_block / dma.speed;
		srPose_t ends[SP_COST_MAX_VOICES];
		int64_t t0;
		for ( v = 0; v < numVoices; v++ ) {
			const double speed = 60.0 + 300.0 * v / MAX( numVoices - 1, 1 );
			const double az = DEG2RAD( 360.0 * v / numVoices + speed * t );
			const double el = DEG2RAD( -60.0 + 120.0 * ( ( v * 7 ) % numVoices ) / numVoices );
			SND_PinkNoiseFill( &pink[v], in[v], sp_block );
			VectorSet( ends[v].dir, (float)( cos( el ) * cos( az ) ), (float)( cos( el ) * sin( az ) ), (float)sin( el ) );
			ends[v].width = width;
			ends[v].distance = 0.0f;
		}
		t0 = Sys_Microseconds();
		for ( v = 0; v < numVoices; v++ ) {
			if ( spread ) {
				srPose_t from, to;
				SPR_Split( spread, &split[v], in[v], &poses[v], &ends[v], direct, &from, &to );
				sp_renderer->Process( voices[v], direct, &from, &to, l, r );
			} else {
				sp_renderer->Process( voices[v], in[v], &poses[v], &ends[v], l, r );
			}
		}
		if ( bus )
			sp_renderer->MixBus( bus, l, r );
		if ( spread )
			SPR_Mix( spread, l, r );
		if ( b >= 4 ) {		// after the caches warm up
			us += Sys_Microseconds() - t0;
			timed++;
		}
		for ( v = 0; v < numVoices; v++ )
			poses[v] = ends[v];
	}

	if ( timed )
		Com_Printf( "costtest: %s renderer, %i voices, %i blocks of %i frames: %.1f us per block (%.2f us per voice), %.2f%% of a core%s\n",
			sp_renderer->name, numVoices, timed, sp_block, (double)us / timed, (double)us / timed / numVoices,
			(double)us / timed * dma.speed / sp_block * 1e-4, spread ? va( ", width %.0f with the spread bus", RAD2DEG( width ) ) : "" );
	for ( v = 0; v < numVoices; v++ )
		SP_FreeVoice( &voices[v] );
	SP_FreeBus( &bus );
	SPR_FreeBus( &spread );
}

/*
================
S_Spatial_PathingCompare_f

s_pathingCompare <lx> <ly> <lz> <sx> <sy> <sz>: the paths the engine's
pathing (#87) finds from the source to the listener, beside where Steam
Audio's pathing says they arrive from, on the level loaded, in one line.
Directions are in the world frame: azimuth from +x towards +y, elevation
up. The engine's graph is baked now if it isn't saved.
================
*/
static void S_Spatial_PathingCompare_f( void ) {
	const int slot = SP_REFL_SLOTS - 1;
	pthPath_t paths[PTH_MAX_PATHS];
	vec3_t listener, source, axis[3], origins[SP_REFL_SLOTS], arrival;
	qboolean active[SP_REFL_SLOTS];
	char line[1024], map[MAX_QPATH];
	float spread = 0.0f, gain = 0.0f, eq[3] = { 0.0f, 0.0f, 0.0f };
	trace_t tr;
	int n, i;

	if ( Cmd_Argc() < 7 ) {
		Com_Printf( "usage: s_pathingCompare <lx> <ly> <lz> <sx> <sy> <sz>\n" );
		return;
	}
	SP_LoadedMap( map, sizeof( map ) );
	if ( !sp_started || !map[0] ) {
		Com_Printf( "s_pathingCompare: no level loaded\n" );
		return;
	}
	for ( i = 0; i < 3; i++ ) {
		listener[i] = atof( Cmd_Argv( 1 + i ) );
		source[i] = atof( Cmd_Argv( 4 + i ) );
	}

	SP_TestBegin();
	SP_PathGraphForLevel( map );
	n = PTH_FindPaths( listener, source, paths, PTH_MAX_PATHS );
	CM_BoxTrace( &tr, listener, source, vec3_origin, vec3_origin, 0, CONTENTS_SOLID, qfalse );
	Com_sprintf( line, sizeof( line ), "pathcompare: straight %.0f blocked %i; engine %i:", Distance( listener, source ),
		tr.fraction < 1.0f || tr.startsolid, n );
	for ( i = 0; i < n; i++ ) {
		const float *d = paths[i].arrival;
		Q_strcat( line, sizeof( line ), va( " %.0f %.1f %.1f %i %.1f %.5f %.5f %.5f", paths[i].length, RAD2DEG( atan2( d[1], d[0] ) ),
			RAD2DEG( asin( Com_Clamp( -1.0f, 1.0f, d[2] ) ) ), paths[i].numPoints - 2, RAD2DEG( paths[i].turn ),
			paths[i].gain[0], paths[i].gain[1], paths[i].gain[2] ) );
	}

	// Steam Audio's pathing for the same two points, as s_pathingTest asks it
	if ( !sp_reflActive ) {
		Q_strcat( line, sizeof( line ), "; steamaudio: off" );
	} else {
		SP_ReflUpdateLevel( map );
		Com_Memset( active, 0, sizeof( active ) );
		Com_Memset( origins, 0, sizeof( origins ) );
		active[slot] = qtrue;
		VectorCopy( source, origins[slot] );
		AxisClear( axis );
		SPH_ReflectionsSetSync( qtrue );
		SPH_PathingSetEnabled( qtrue );
		SPH_PathingSetRender( sp_rs.pathSource ? 1 : 0 );
		SPH_ReflectionsUpdate( listener, axis, (const vec3_t *)origins, active );
		SPH_PathsSetListener( axis );		// the lane leaves the paths' listener to the render side (#14)
		SPH_ReflectionsReset( slot );
		SPH_ReflectionsSimulate();
		SP_PathingSaveBakes();
		if ( sp_pathReady && SPH_PathingArrival( slot, arrival, &spread, &gain, eq ) && gain > 0.0f )
			Q_strcat( line, sizeof( line ), va( "; steamaudio: %.1f %.1f %.2f %.5f %.5f %.5f", RAD2DEG( atan2( arrival[1], arrival[0] ) ),
				RAD2DEG( asin( Com_Clamp( -1.0f, 1.0f, arrival[2] ) ) ), spread, gain * eq[0], gain * eq[1], gain * eq[2] ) );
		else
			Q_strcat( line, sizeof( line ), sp_pathReady ? "; steamaudio: none" : "; steamaudio: not ready" );
		SPH_ReflectionsReset( slot );
		sp_refl[slot].used = qfalse;
	}
	Com_Printf( "%s\n", line );
}


// the drivers whose buffer calls never restart the device or shut sound
// down (other drivers' must stay on the main thread), and whose callback
// rendering is measured (#6, #7; dma.threadSafe): the mixer thread and
// s_spatialDriver auto
static qboolean SP_DriverMeasured( void ) {
	return dma.threadSafe != 0;
}


qboolean S_Spatial_Init( soundInterface_t *si ) {
	if ( !si )
		return qfalse;

	s_khz = Cvar_Get( "s_khz", "22", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_khz, "0", "48", CV_INTEGER );
	Cvar_SetDescription( s_khz, "Specifies the sound sampling rate, (8, 11, 22, 44, 48) in kHz. Default value is 22. The spatial backend always uses at least 44 kHz." );

	s_show = Cvar_Get( "s_show", "0", CVAR_CHEAT );
	Cvar_SetDescription( s_show, "Debugging output (used sound files)." );
	s_testsound = Cvar_Get( "s_testsound", "0", CVAR_CHEAT );
	Cvar_SetDescription( s_testsound, "Debugging tool that plays a simple sine wave tone to test the sound system." );

	sp_capturing = qfalse;
	sp_underrunsShown = 0;
	s_spatialThread = Cvar_Get( "s_spatialThread", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_spatialThread, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_spatialThread, "Spatial backend: with s_spatialDriver push, mix on a thread of its own (SDL sound driver only), so frame hitches don't cause crackles. Needs snd_restart." );
	s_spatialMixAhead = Cvar_Get( "s_spatialMixAhead", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_spatialMixAhead, "0", "0.25", CV_FLOAT );
	Cvar_SetDescription( s_spatialMixAhead, "Spatial backend: seconds of audio mixed ahead of the playback position. 0 picks 0.02 with the mixer thread (s_spatialThread) and 0.04 without it, or when s_spatialDriver auto mixes ahead because the device callback would be late. Lower values cut latency; if crackling is heard, raise it and check s_info for underruns." );
	s_spatialBlock = Cvar_Get( "s_spatialBlock", "256", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_spatialBlock, "Spatial backend: frames per mix block, 64, 128 or 256. Smaller blocks follow movement and reach the device sooner, at more cost per frame. Requires snd_restart." );
	sp_block = s_spatialBlock->integer;
	if ( sp_block != 64 && sp_block != 128 && sp_block != 256 ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialBlock: %i is not 64, 128 or 256, using 256\n", sp_block );
		sp_block = 256;
	}
	s_spatialDriver = Cvar_Get( "s_spatialDriver", "auto", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_spatialDriver, "Spatial backend: how audio reaches the device.\n"
		" auto - rendered in the device's callback where that is measured to work (SDL, PipeWire, Core Audio), otherwise push; push also with\n"
		"        reflections heavier than s_profile reflections with no lane (s_reflectionBlock 0), or after the callback runs late repeatedly (until snd_restart)\n"
		" pull - rendered in the device's callback with any driver that can (SDL; WASAPI, experimental: not yet tested on Windows)\n"
		" push - mixed ahead into the device's buffer, on the mixer thread (s_spatialThread) or the main thread\n"
		"Requires snd_restart." );
	s_spatialTestLateCallback = Cvar_Get( "s_spatialTestLateCallback", "0", CVAR_CHEAT );
	Cvar_SetDescription( s_spatialTestLateCallback, "Spatial backend, tests only: microseconds each device callback busy-waits, to make it run late." );
	s_spatialPeriod = Cvar_Get( "s_spatialPeriod", "0", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_spatialPeriod, "Spatial backend: the device period in frames when rendering in the device's callback (s_spatialDriver), 64 to 1024, a power of two; 0 picks 128, or 256 with Steam Audio's reflections (s_reflections). The mix block is made no larger. Requires snd_restart." );
	sp_pullWanted = Q_stricmp( s_spatialDriver->string, "push" ) != 0;
	if ( sp_pullWanted && Q_stricmp( s_spatialDriver->string, "auto" ) && Q_stricmp( s_spatialDriver->string, "pull" ) ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialDriver: \"%s\" is not auto, pull or push, using push\n", s_spatialDriver->string );
		sp_pullWanted = qfalse;
	}
	sp_pullRunning = qfalse;
	sp_pullSuspended = qfalse;
	sp_autoPush = SP_AUTO_PULL;
	sp_lateCount = sp_lateGapsSeen = 0;
	s_spatialShow = Cvar_Get( "s_spatialShow", "0", 0 );
	Cvar_SetDescription( s_spatialShow, "Spatial backend: print underruns as they happen." );
	s_spatialHRTF = Cvar_Get( "s_spatialHRTF", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_spatialHRTF, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_spatialHRTF, "Spatial backend: 1 = 3D sound with HRTF (headphones, needs Steam Audio), 0 = classic left/right panning." );
	s_steamAudioLib = Cvar_Get( "s_steamAudioLib", SP_STEAMAUDIO_LIB, CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_steamAudioLib, "Spatial backend: Steam Audio library to load for HRTF, a file name (searched by the system and next to the executable) or a full path. Requires snd_restart." );
	s_occlusion = Cvar_Get( "s_occlusion", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_occlusion, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_occlusion, "Spatial backend: muffle sounds hidden behind world geometry." );
	s_occlusionStrength = Cvar_Get( "s_occlusionStrength", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_occlusionStrength, "0", "3", CV_FLOAT );
	Cvar_SetDescription( s_occlusionStrength, "Spatial backend: scales how much sound walls block (1 = mass law: thicker walls block more, highs more than lows)." );
	s_occlusionMovers = Cvar_Get( "s_occlusionMovers", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_occlusionMovers, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_occlusionMovers, "Spatial backend: doors, platforms and other moving brushes block sound too, and with the engine's pathing (s_pathingEngine engine) shut the paths round corners through them." );
	s_occlusionMaxLoss = Cvar_Get( "s_occlusionMaxLoss", "30", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_occlusionMaxLoss, "0", "100", CV_FLOAT );
	Cvar_SetDescription( s_occlusionMaxLoss, "Spatial backend: most a sound can lose through walls, in dB (highest band; lower bands are scaled down with it), so sounds behind thick walls stay audible." );
	s_reflections = Cvar_Get( "s_reflections", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflections, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_reflections, "Spatial backend: sound reflections and reverb from the level's geometry (Steam Audio's or the engine's, s_reflectionEngine), the image sources' early reflections (s_reflectionEarly) included. Requires snd_restart." );
	s_pathing = Cvar_Get( "s_pathing", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_pathing, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_pathing, "Spatial backend: sound blocked by walls finds its way round them and is heard from the doorway or corner it comes through (s_pathingEngine; Steam Audio's needs its reflections, s_reflections). Each level is baked once (saved in spatial/)." );
	s_pathingGain = Cvar_Get( "s_pathingGain", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_pathingGain, "0", "4", CV_FLOAT );
	Cvar_SetDescription( s_pathingGain, "Spatial backend: level of sound that comes round obstacles (pathing)." );
	s_limiter = Cvar_Get( "s_limiter", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_limiter, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_limiter, "Spatial backend: turn the output down smoothly when it would go over full scale, instead of clipping (which is heard as pops)." );
	// the distance cues of #15: off by default, as they change how the game sounds
	s_airAbsorption = Cvar_Get( "s_airAbsorption", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_airAbsorption, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_airAbsorption, "Spatial backend: sounds lose their highs with distance as the air takes them, by ISO 9613-1 at 20 C and 50% humidity: "
		"at 1,000 units (31 m) 3.3 dB at 8 kHz and 0.9 dB at 4 kHz. The image sources' reflections (s_reflectionEarly imagesource) lose it over their own, longer paths. "
		"Takes effect at once." );
	s_dopplerOneShot = Cvar_Get( "s_dopplerOneShot", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_dopplerOneShot, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_dopplerOneShot, "Spatial backend: Doppler shift for one-shot sounds. A sound that starts with this on plays higher while its distance falls "
		"and lower while it grows, by the speed at which the distance changes over the speed of sound (a player running past at 320 units/s: 3%, half a semitone). "
		"Adds no delay. Looping sounds keep the game's own Doppler (s_doppler)." );
	s_nearField = Cvar_Get( "s_nearField", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_nearField, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_nearField, "Spatial backend: a sound nearer than the HRTF set's measurement distance (1.2 m, 38 units, for SADIE II) "
		"changes each ear as it does near a head: the near ear louder, most at low frequencies, and the far ear quieter, most at high ones. "
		"With the engine's renderers (s_hrtfRenderer voice and hoa5) and tables cooked since #13. Takes effect at once." );
	s_nearFieldMaxBoost = Cvar_Get( "s_nearFieldMaxBoost", "9", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_nearFieldMaxBoost, "0", "24", CV_FLOAT );
	Cvar_SetDescription( s_nearFieldMaxBoost, "Spatial backend, with s_nearField 1: the most the near field may raise an ear, in dB. "
		"With SADIE II the near ear gains at most 6.3 dB, for a sound 0.2 m away or nearer. Takes effect at once." );
	s_pathingRender = Cvar_Get( "s_pathingRender", "ambisonic", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_pathingRender, "Spatial backend, with pathing: \"ambisonic\" renders sound that comes round obstacles at order 1 with the reflections; \"source\" renders it through the HRTF from the direction it arrives from (needs s_spatialHRTF 1)." );
	// engine by default, chosen by ear over Steam Audio's pathing (#87); it needs no Steam Audio
	s_pathingEngine = Cvar_Get( "s_pathingEngine", "engine", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_pathingEngine, "Spatial backend, with pathing: what finds the way round obstacles and plays it.\n"
		" steamaudio - Steam Audio's pathing, played with the reflections (s_pathingRender)\n"
		" engine     - the engine's own graph of the probes (baked a slice per frame, saved in spatial/), its paths played through the HRTF renderer, each from its own direction; needs no Steam Audio (default)\n"
		"Takes effect at once." );
	s_pathingSpacing = Cvar_Get( "s_pathingSpacing", "96", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_pathingSpacing, "48", "256", CV_FLOAT );
	Cvar_SetDescription( s_pathingSpacing, "Spatial backend: distance between pathing probes in game units. Smaller is more precise but bakes for longer. Applies from the next level." );
	s_reflectionGain = Cvar_Get( "s_reflectionGain", "0.5", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionGain, "0", "4", CV_FLOAT );
	Cvar_SetDescription( s_reflectionGain, "Spatial backend: level of reflections and reverb. 1 is physically based relative to a sound 1 m away; the default is quieter so nearby sounds stay clear." );
	// magls by default, chosen by ear over Steam Audio's decoder (#11)
	s_reflectionDecoder = Cvar_Get( "s_reflectionDecoder", "magls", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_reflectionDecoder, "Spatial backend: what turns the reflections (Ambisonics) into the two ears.\n"
		" steamaudio - Steam Audio's decoder, with the HRTF of s_hrtfFile\n"
		" magls      - the engine's MagLS decoder from s_hrtfData (tools/audio/hrtf_cook.py), rotated to the listener every block; Steam Audio's if the tables have none (default)\n"
		"Takes effect at once." );
	// engine by default (#340): its tail, with the image sources and the
	// early fill before it, chosen by ear on #17, #261, #267 and #275
	s_reflectionEngine = Cvar_Get( "s_reflectionEngine", "engine", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_reflectionEngine, "Spatial backend, with s_reflections: what makes the reflections and reverb.\n"
		" steamaudio - Steam Audio's ray tracing and convolution (needs s_steamAudioLib)\n"
		" engine     - the engine's own late reverb (#17): a delay network for each sound position, playing the room round it, from the level's triangles (s_reflectionTail); needs no Steam Audio; its early reflections come from the image sources and the early fill (s_reflectionEarly imagesource, s_reflectionFill) (default)\n"
		"Requires snd_restart." );
	// 0.2: about Steam Audio's reverb in q3dm1's halls (#17)
	s_reflectionDecayScale = Cvar_Get( "s_reflectionDecayScale", "0.2", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionDecayScale, "0.05", "2", CV_FLOAT );
	Cvar_SetDescription( s_reflectionDecayScale, "Spatial backend, with s_reflectionEngine engine and s_reflectionTail estimate: the reverb's decay times over those the room estimate gives; 1 is the estimate's own. The reverb keeps its energy, so a shorter one starts louder. 0.2 (the default) is about as long as Steam Audio's. Takes effect at once." );
	// field by default, chosen by ear over the estimate on q3dm1, q3dm6, q3dm7 and cpm22 (#267)
	s_reflectionTail = Cvar_Get( "s_reflectionTail", "field", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_reflectionTail, "Spatial backend, with s_reflectionEngine engine: where the late reverb's room comes from, at each sound position (#216).\n"
		" estimate - estimated from rays round the position: its volume, the mean path between reflections and the surfaces' absorption (Eyring), its decay times scaled by s_reflectionDecayScale. About 0.3 ms a room on the sound worker\n"
		" field    - the engine's ray tracer's energy field at the position, with s_reflectionRays (2048 at most, #348), s_reflectionBounces and s_reflectionDuration: the decay per band by Schroeder's backward integration, played as traced (s_reflectionDecayScale doesn't apply), and the level of its late part. "
		"About 7 ms a room on the sound worker, 9 to 14% of a core on the four and cpma65 demos, and nothing on the audio callback (default)\n"
		"Takes effect at once: each position's room is made again." );
	// 0.2 and 0 by default, chosen by ear on q3dm1 (#275); 1 and 0 are the tail
	// as calibrated against Steam Audio's (#261)
	s_reflectionTailHighDecay = Cvar_Get( "s_reflectionTailHighDecay", "0.2", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionTailHighDecay, "0.1", "1", CV_FLOAT );
	Cvar_SetDescription( s_reflectionTailHighDecay, "Spatial backend, with s_reflectionEngine engine: the late reverb's tone (#261). Its decay time above 8 kHz as a share of the room's; "
		"from 800 Hz to 8 kHz the share's square root, and below 800 Hz as the room gives, as air and soft surfaces take more of the highs. "
		"Each band starts as loud and dies sooner, so lower is duller. 1 is the room's; 0.2 (the default) was chosen by ear (#275). With either s_reflectionTail; the image sources and the early fill have their own, s_reflectionEarlyTone. Takes effect at once." );
	s_reflectionTailLevel = Cvar_Get( "s_reflectionTailLevel", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionTailLevel, "-12", "12", CV_FLOAT );
	Cvar_SetDescription( s_reflectionTailLevel, "Spatial backend, with s_reflectionEngine engine: the late reverb's strength (#261), its level in dB, apart from its length. "
		"0 (the default) is as calibrated against Steam Audio's. With either s_reflectionTail; the image sources and the early fill have their own, s_reflectionEarlyLevel (s_reflectionGain sets all of them). Takes effect at once." );
	s_reflectionType = Cvar_Get( "s_reflectionType", "convolution", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_reflectionType, "Spatial backend: \"convolution\" convolves each whole reflection response; \"hybrid\" convolves the first 0.2 s and models the rest (usually slower with few positions). Requires snd_restart." );
	s_reflectionRays = Cvar_Get( "s_reflectionRays", "2048", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflectionRays, "256", "16384", CV_INTEGER );
	Cvar_SetDescription( s_reflectionRays, "Spatial backend: rays traced per reflection simulation (more = smoother, slower). Requires snd_restart." );
	s_reflectionDuration = Cvar_Get( "s_reflectionDuration", "1.0", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflectionDuration, "0.2", "3", CV_FLOAT );
	Cvar_SetDescription( s_reflectionDuration, "Spatial backend: seconds of each reflection response simulated. Requires snd_restart." );
	s_reflectionOrder = Cvar_Get( "s_reflectionOrder", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflectionOrder, "1", "3", CV_INTEGER );
	Cvar_SetDescription( s_reflectionOrder, "Spatial backend: Ambisonics order of the early reflections, 1 or 3 (2 counts as 1). At 3, the first s_reflectionEarlyTime seconds of each response are rendered at order 3 (sharper directions) and the rest at order 1, from a second, short simulation at order 3. On the bots demo with the reflections profile it took the reflections' mixing from 16% to 28% of a core and each simulation step from 12 to 20 ms; memory after loading q3dm6 with the reflections profile was 509 MB at order 1 and 612 MB at order 3 (1224 MB with s_reflectionEarlyTime covering the whole response). Needs s_reflectionType convolution. Requires snd_restart." );
	s_reflectionEarlyTime = Cvar_Get( "s_reflectionEarlyTime", "0.1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflectionEarlyTime, "0", "3", CV_FLOAT );
	Cvar_SetDescription( s_reflectionEarlyTime, "Spatial backend: with s_reflectionOrder 3, seconds of each reflection response rendered at order 3, rounded up to the reflections' block (the mix block, or s_reflectionBlock's lane); 0 renders it all at order 1. At s_reflectionDuration or more it is all at order 3 from one simulation, whose responses take about 8 times the memory of order 1's (1224 MB against 509 MB after loading q3dm6 with the reflections profile). Requires snd_restart." );
	s_reflectionBlock = Cvar_Get( "s_reflectionBlock", "512", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_reflectionBlock, "Spatial backend, with Steam Audio's reflections: frames in each block of their convolution, which runs in a lane of its own, off the device callback (#14).\n"
		" 0       - no lane: the reflections are convolved in the mix block, with the rest of the mix\n"
		" 256/512 - a lane of that block (512, the default, costs least); the reflections then play the block plus two device periods less a mix block later than the direct sound "
		"(16 ms at 512 with a 256-frame period and mix block), and Steam Audio's paths, the image sources and the engine's tail stay in the mix block with no added delay\n"
		"Requires snd_restart." );
	// imagesource by default (#340), with the engine's tail and early fill
	s_reflectionEarly = Cvar_Get( "s_reflectionEarly", "imagesource", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_reflectionEarly, "Spatial backend, with s_reflections: what plays the early reflections, the first s_reflectionEarlyTime seconds after the sound starts (#16).\n"
		" none        - no image sources: with the engine's tail, no early part apart from the tail's own start, and no early fill; with Steam Audio's reflections, its own early part\n"
		" steamaudio  - with Steam Audio's reflections, its own early part, convolved in blocks; with the engine's tail, as none\n"
		" imagesource - the engine's image sources: mirror images of each sound across the level's flat faces, checked for a clear path and played as delayed taps of the sound with no added latency, at order 5 with s_hrtfRenderer hoa5, else at order 3 through the MagLS decoder (with Steam Audio's reflections, s_reflectionOrder 3 and s_reflectionDecoder magls). On top of Steam Audio's reflections as s_imageSourceHandOver says, or of the engine's tail (s_reflectionEngine engine). The level's faces are read only while this is set (default)\n"
		"Takes effect at once." );
	s_imageSourceMaxPaths = Cvar_Get( "s_imageSourceMaxPaths", "8", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_imageSourceMaxPaths, "0", va( "%i", IS_MAX_PATHS ), CV_INTEGER );
	Cvar_SetDescription( s_imageSourceMaxPaths, "Spatial backend: with s_reflectionEarly imagesource, the most reflection paths each sound plays; the strongest are kept." );
	s_imageSourceEdge = Cvar_Get( "s_imageSourceEdge", "8", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_imageSourceEdge, "0", "64", CV_FLOAT );
	Cvar_SetDescription( s_imageSourceEdge, "Spatial backend: with s_reflectionEarly imagesource, game units of hysteresis at a face's edges: a reflection starts when it lands this far inside the face and stops when it lands this far outside, so it doesn't flicker on the edge. s_info counts the paths that come and go a second (on cpma65, 16 at 8 against 27 at 0)." );
	s_imageSourceFade = Cvar_Get( "s_imageSourceFade", "20", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_imageSourceFade, "1", "500", CV_FLOAT );
	Cvar_SetDescription( s_imageSourceFade, "Spatial backend: with s_reflectionEarly imagesource, milliseconds over which a reflection fades in or out when it appears or disappears. A new sound's reflections don't fade in: they start with it, as its direct sound does (#212)." );
	s_imageSourceMaxTaps = Cvar_Get( "s_imageSourceMaxTaps", "128", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_imageSourceMaxTaps, "0", "2048", CV_INTEGER );
	Cvar_SetDescription( s_imageSourceMaxTaps, "Spatial backend: with s_reflectionEarly imagesource, the most reflections rendered in a mix block, over all sounds; 0 for no limit. "
		"A block's cost goes with them, so this bounds it. The loudest play; one over the limit fades out over s_imageSourceFade, and a new one starts only when one has finished. Takes effect at once." );
	s_imageSourceOrder = Cvar_Get( "s_imageSourceOrder", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_imageSourceOrder, "1", va( "%i", IS_MAX_ORDER ), CV_INTEGER );
	Cvar_SetDescription( s_imageSourceOrder, "Spatial backend: with s_reflectionEarly imagesource, the most reflections in a path: 1, off one face, or 2, off two in turn (#154). "
		"The strongest s_imageSourceMaxPaths of either order play. Order 2 costs the checks of the paths (on their own thread) more; the rendering stays within s_imageSourceMaxTaps. Takes effect at the next check." );
	s_imageSourceMinArea = Cvar_Get( "s_imageSourceMinArea", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_imageSourceMinArea, "0", "100", CV_FLOAT );
	Cvar_SetDescription( s_imageSourceMinArea, "Spatial backend: with s_reflectionEarly imagesource, square metres a flat face needs to reflect (1 m is 32 game units). Applies from the next level." );
	s_reflectionFill = Cvar_Get( "s_reflectionFill", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionFill, "0", "2", CV_INTEGER );
	Cvar_SetDescription( s_reflectionFill, "Spatial backend: with s_reflectionEngine engine and s_reflectionEarly imagesource, the early fill (#212): "
		"the energy of the first s_reflectionEarlyTime that the image sources' specular paths leave out (higher orders and the walls' diffuse share), "
		"from the engine's tracer (traced on the sound worker every s_reflectionInterval ms, and at once for a new sound position) and played as sparse noise from all round, "
		"with no added latency; the engine's tail then starts at the early part's end. 0: the image sources and the tail alone; "
		"2: the whole field, the image sources' specular share too. Takes effect at the next trace." );
	s_reflectionFillMaxTaps = Cvar_Get( "s_reflectionFillMaxTaps", "1024", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionFillMaxTaps, "0", "8192", CV_INTEGER );
	Cvar_SetDescription( s_reflectionFillMaxTaps, "Spatial backend: with s_reflectionFill, the most taps of the early fill rendered in a mix block, over all sound positions "
		"(each takes about 140); 0 for no limit. The loudest positions play; one over the limit fades out over a block, and a new one starts only where there is room. "
		"The engine's tail starts after the early part for every position, its fill playing or not, so a position over the limit has the image sources alone until then. Takes effect at once." );
	s_reflectionFillDirection = Cvar_Get( "s_reflectionFillDirection", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionFillDirection, "0", "2", CV_INTEGER );
	Cvar_SetDescription( s_reflectionFillDirection, "Spatial backend: with s_reflectionFill, whether the early fill leans toward where the room's early energy comes from (#253). "
		"0: from all round, as the engine's tail (default). 1: the tracer's field is traced with its direction too, and each tap of the fill leans toward the energy's mean direction in its band and 10 ms bin, "
		"so a near wall's side gets more of it and the fill is less wide; it is turned to where the listener faces every block. Takes effect at the next trace: from 0 to 1 the taps glide to their directions over a block, "
		"from 1 to 0 they step back to all round in the next block, with no glide (#310). "
		"2: the field is traced at order 3 over the early part, and each tap comes from a direction drawn from that band's and bin's order-3 distribution of energy, "
		"rendered at order 3 onto hoa5's bus (s_hrtfRenderer hoa5) or the image sources' order-3 early bus, and turned to the listener every block (#344); "
		"without either bus it plays as 1. Takes effect at the next trace, the taps gliding to their new directions over a block." );
	// 0.1 and 0 by default, chosen by ear on q3dm1 (#275)
	s_reflectionEarlyTone = Cvar_Get( "s_reflectionEarlyTone", "0.1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionEarlyTone, "0.1", "1", CV_FLOAT );
	Cvar_SetDescription( s_reflectionEarlyTone, "Spatial backend: the tone of the engine's early reflections, the image sources (s_reflectionEarly imagesource) and the early fill (s_reflectionFill) alike (#275): "
		"their energy above 8 kHz as a share of what the surfaces and the air leave, 800 Hz to 8 kHz getting its square root and below 800 Hz unchanged, so lower is duller "
		"(0.5: -3 dB above 8 kHz and -1.5 dB from 800 Hz to 8 kHz). 1 is the room's; 0.1 (default, -10 dB and -5 dB) was chosen by ear (#275). Steam Audio's own early reflections don't change. Takes effect at once." );
	s_reflectionEarlyLevel = Cvar_Get( "s_reflectionEarlyLevel", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionEarlyLevel, "-12", "12", CV_FLOAT );
	Cvar_SetDescription( s_reflectionEarlyLevel, "Spatial backend: the strength in dB of the engine's early reflections, the image sources (s_reflectionEarly imagesource) and the early fill (s_reflectionFill) alike (#275), "
		"apart from the late reverb. 0 (default) is as the room gives them; s_reflectionGain sets all the reflections. Takes effect at once." );
	s_imageSourceInterval = Cvar_Get( "s_imageSourceInterval", "33", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_imageSourceInterval, "5", "500", CV_INTEGER );
	Cvar_SetDescription( s_imageSourceInterval, "Spatial backend: with s_reflectionEarly imagesource, milliseconds between checks of which reflection paths are clear (on a thread of their own). Between checks each path's delay, level and direction still follow the sound and the listener every mix block, and a new sound's paths are found within a few ms rather than at the next check (#212)." );
	s_imageSourceHandOver = Cvar_Get( "s_imageSourceHandOver", "keep", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_imageSourceHandOver, "Spatial backend: with s_reflectionEarly imagesource over Steam Audio's reflections, what Steam Audio keeps. "
		"keep: its whole response at order 1, with the image sources' paths sharp at the higher orders on top; "
		"cut: only its response after s_reflectionEarlyTime, the image sources alone before it (first-order paths only, so a sparser, quieter early part; "
		"for every sound, so one with no image sources, beyond the 64 at once or with s_imageSourceMaxPaths 0, has no early reflections). "
		"Takes effect at once." );
	s_reflectionBounces = Cvar_Get( "s_reflectionBounces", "8", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionBounces, "1", "64", CV_INTEGER );
	Cvar_SetDescription( s_reflectionBounces, "Spatial backend: bounces per ray (more = longer, more accurate reverb tails, slower)." );
	s_reflectionInterval = Cvar_Get( "s_reflectionInterval", "100", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionInterval, "10", "1000", CV_INTEGER );
	Cvar_SetDescription( s_reflectionInterval, "Spatial backend: milliseconds between reflection simulations (lower = follows movement faster, more CPU)." );
	s_reflectionEmbree = Cvar_Get( "s_reflectionEmbree", "1", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_CheckRange( s_reflectionEmbree, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_reflectionEmbree, "Spatial backend: trace reflections with Intel Embree (faster) instead of Steam Audio's own ray tracer. Requires snd_restart." );
	s_reflectionSources = Cvar_Get( "s_reflectionSources", "12", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_reflectionSources, "1", va( "%i", SP_REFL_SLOTS ), CV_INTEGER );
	Cvar_SetDescription( s_reflectionSources, "Spatial backend: most sound positions with their own reflections (each costs CPU); further sounds share the nearest one." );
	s_hrtfFile = Cvar_Get( "s_hrtfFile", "", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_hrtfFile, "Spatial backend: path to an HRTF in SOFA format (SimpleFreeFieldHRIR), e.g. a full-sphere dataset such as SADIE II. Empty uses Steam Audio's built-in HRTF, which has no data below about 45 degrees down. Requires snd_restart." );
	// hoa5 by default, chosen by ear over steamaudio and voice (#10); it costs least from about 14 voices
	s_hrtfRenderer = Cvar_Get( "s_hrtfRenderer", "hoa5", CVAR_ARCHIVE_ND | CVAR_LATCH );
	Cvar_SetDescription( s_hrtfRenderer, va( "Spatial backend: what renders the direct sound's HRTF (%s).\n"
		" steamaudio - Steam Audio's binaural effect with the SOFA file of s_hrtfFile (s_steamAudioLib)\n"
		" voice      - the engine's own, with the tables of s_hrtfData (tools/audio/hrtf_cook.py): blends the three measured directions around each sound and moves each ear's delay per sample\n"
		" hoa5       - the engine's order-5 Ambisonics: every sound into one 36-channel bus, decoded once per block by the order-5 decoder of s_hrtfData; costs less per sound than voice\n"
		"If the one chosen can't run (voice and hoa5 need s_hrtfData), another that can is used. Requires snd_restart.", SR_Names() ) );
	s_hrtfInterpolation = Cvar_Get( "s_hrtfInterpolation", "nearest", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( s_hrtfInterpolation, "Spatial backend: how the HRTF is taken between measured directions.\n"
		" nearest  - the nearest measured direction; keeps the time difference between the ears and steps between directions (small steps with dense sets such as SADIE II; tools/audio/hrtf_cook.py smooths their spectra)\n"
		" bilinear - blend of the four nearest; Steam Audio 4.8.1 then keeps little of the time difference between the ears\n"
		"Takes effect at once." );
	s_spatialProfile = Cvar_Get( "s_spatialProfile", "0", 0 );
	Cvar_CheckRange( s_spatialProfile, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_spatialProfile, "Spatial backend: time each stage of the mix (the voices' reading, sends, filters and renderer, "
		"the bus, the reflections and the rest) and of the game side's work each frame, and print the times with s_info, "
		"since the last s_info. Off, each stage costs one test. Takes effect at once." );
	// 2 by default: as smooth as 1 in #4's motion test and ahead of 0 instead of behind (quake3e-engine-plan.md)
	s_spatialGlide = Cvar_Get( "s_spatialGlide", "2", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_spatialGlide, "0", "2", CV_INTEGER );
	Cvar_SetDescription( s_spatialGlide, "Spatial backend: how a sound's direction and gains move between the game's updates.\n"
		" 0 - each update's values over the next mix block\n"
		" 1 - over the time to the next update, reaching each update's values one update later\n"
		" 2 - as 1, with the direction aimed where it will be at the next update if it keeps turning\n"
		"Gaps over 100 ms are not glided across." );
	s_ambientRadius = Cvar_Get( "s_ambientRadius", "192", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_ambientRadius, "0", "1024", CV_FLOAT );
	Cvar_SetDescription( s_ambientRadius, "Spatial backend: size, in game units, of the looping sounds that maps place (target_speaker): they fill the directions such a sphere covers, wider as the listener comes closer and all round inside it. Below 500 Hz, and for the share ((1 + cos w) / 2)^2 of the power above, a wide sound plays as a point at its direction; the rest is decorrelated over the directions its width w covers (snd_spread.c). Needs the HRTF tables (s_hrtfData); without them, and at 0, the sounds play as point sources. Takes effect at once." );
	s_ambientOneShots = Cvar_Get( "s_ambientOneShots", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_ambientOneShots, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_ambientOneShots, "Spatial backend: 1 gives the one-shot sounds of the map's target_speakers (growls, choirs, bubbles: triggered by the map, or on the speaker's timer) the width of s_ambientRadius, as the looping ones have; their level stays the classic one-shot level. 0 plays them as points, as before (#159). For sounds started after it is set." );
	s_ambientSizes = Cvar_Get( "s_ambientSizes", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_ambientSizes, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_ambientSizes, "Spatial backend: 1 sizes each of the map's speakers by its own source (#159): the entity's radius key when the map sets one, else the measured size of its sound's source (fires 24 to 40 units, lava 64), else s_ambientRadius (wind, drones and other areas). 0 gives every speaker s_ambientRadius, as before. Takes effect at once for the loops, and for one-shots started after it is set." );
	s_globalSpeakersLocal = Cvar_Get( "s_globalSpeakersLocal", "0", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( s_globalSpeakersLocal, "0", "1", CV_INTEGER );
	Cvar_SetDescription( s_globalSpeakersLocal, "Spatial backend: 1 plays the atmosphere of the map's global target_speakers (drones, klaxons, a gong), which the game plays as if from the player's head, as local sounds: nothing to the reflections. 0 lets it send reflections from the player's position, as before (#159). Their narration (q3dm0's, sound/feedback/) is always local, like the announcer; the powerups' global pickup and respawn sounds aren't changed. For sounds started after it is set." );

	// the device period for pull rendering: from the four demo's callbacks
	// (#6), Steam Audio's reflections need 256 frames, the rest fits in 128
	sp_pullPeriod = s_spatialPeriod->integer;
	if ( !sp_pullPeriod )
		sp_pullPeriod = SP_SteamReflections() ? SP_PULL_PERIOD_REFL : SP_PULL_PERIOD;
	if ( sp_pullPeriod < 64 || sp_pullPeriod > 1024 || ( sp_pullPeriod & ( sp_pullPeriod - 1 ) ) ) {
		Com_Printf( S_COLOR_YELLOW "s_spatialPeriod: %i is not a power of two from 64 to 1024, using %i\n", sp_pullPeriod, SP_PULL_PERIOD_REFL );
		sp_pullPeriod = SP_PULL_PERIOD_REFL;
	}
	// ask the device for a high rate and a small buffer; ignored by drivers that can't
	dmaHints.minSpeed = 48000;
	dmaHints.deviceSamples = sp_pullWanted ? sp_pullPeriod : SP_DEVICE_FRAMES;
	dmaHints.render = sp_pullWanted ? SP_PullRender : NULL;

	if ( !SNDDMA_Init() ) {
		Com_Memset( &dmaHints, 0, sizeof( dmaHints ) );
		return qfalse;
	}
	Com_Memset( &dmaHints, 0, sizeof( dmaHints ) );

	// pull rendering where the driver took the render hint; auto only where
	// it is measured (SDL). Decided before anything is sized by the block.
	if ( sp_pullWanted ) {
		const qboolean sdl = SP_DriverMeasured();
		if ( !dma.render ) {
			Com_Printf( "spatial: the %s sound driver can't render in its callback, mixing ahead\n", dma.driver ? dma.driver : "current" );
			sp_pullWanted = qfalse;
		} else if ( !sdl && Q_stricmp( s_spatialDriver->string, "pull" ) ) {
			Com_Printf( "spatial: s_spatialDriver auto renders in the callback with SDL, PipeWire and Core Audio only (s_spatialDriver pull for %s), mixing ahead\n", dma.driver );
			sp_pullWanted = qfalse;
		} else if ( Q_stricmp( s_spatialDriver->string, "pull" ) && SP_ReflectionsHeavy() ) {
			// reflections heavier than the reflections profile mix ahead (#90);
			// the device is open for the callback, and its ring holds the lead
			Com_Printf( "spatial: s_spatialDriver auto mixes ahead with reflections heavier than s_profile reflections "
				"(their fills can outlast a device period); s_spatialDriver pull to render in the callback anyway\n" );
			sp_pullWanted = qfalse;
			sp_autoPush = SP_AUTO_HEAVY;
		} else {
			// a period renders whole blocks, so it holds no partial block
			// between callbacks: the block is made no larger than the period
			// the device took (s_sdlDevSamps can override the one asked for)
			const int period = dma.period > 0 ? dma.period : sp_pullPeriod;
			while ( sp_block > 64 && sp_block > period )
				sp_block >>= 1;
			Com_Printf( "spatial: rendering in the device callback, period %i frames%s, block %i\n",
				period, dma.period > 0 ? "" : " asked for (the driver varies it)", sp_block );
		}
	}

	if ( dma.speed < SP_MIN_SPEED ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: spatial sound backend needs at least %i Hz, device gave %i Hz\n", SP_MIN_SPEED, dma.speed );
	}

	sp_started = qtrue;
	sp_muted = qtrue;
	sp_numSfx = 0;
	Com_Memset( sp_sfxHash, 0, sizeof( sp_sfxHash ) );

	// the link: empty queue, no snapshot, render clock at 0
	Snd_AtomicSet( &sp_cmdHead, 0 );
	Snd_AtomicSet( &sp_cmdTail, 0 );
	SP_TripleInit( &sp_snapLink, &sp_snapBufs[0], &sp_snapBufs[1], &sp_snapBufs[2] );
	SP_TripleInit( &sp_statsLink, &sp_statsBufs[0], &sp_statsBufs[1], &sp_statsBufs[2] );
	SP_TripleInit( &sp_slotLink, &sp_slotBufs[0], &sp_slotBufs[1], &sp_slotBufs[2] );
	Com_Memset( &sp_statsLatest, 0, sizeof( sp_statsLatest ) );
	SP_SlotViewReset();
	Snd_AtomicSet( &sp_pubMixtime, 0 );
	Snd_AtomicSet( &sp_pubSoundtime, 0 );
	Snd_AtomicSet( &sp_rawEnd, 0 );
	Snd_AtomicSet( &sp_rawStart, 0 );
	Snd_AtomicSet( &sp_resets, 0 );
	Snd_AtomicSet( &sp_statsResets, 0 );
	Snd_AtomicSet( &sp_clearRingAsks, 0 );
	Snd_AtomicSet( &sp_muteNow, 0 );
	Snd_AtomicSet( &sp_idleNow, 1 );
	{
		int i;
		for ( i = 0; i < MAX_CHANNELS; i++ )
			Snd_AtomicSet( &sp_chanDone[i], 0 );
		for ( i = 0; i < MAX_GENTITIES; i++ )
			Snd_AtomicSet( &sp_loopPlaying[i], 0 );
	}

	// game side
	Com_Memset( sp_gameChannels, 0, sizeof( sp_gameChannels ) );
	Com_Memset( sp_gameEntities, 0, sizeof( sp_gameEntities ) );
	Com_Memset( &sp_snapBuild, 0, sizeof( sp_snapBuild ) );
	Com_Memset( &sp_gameListener, 0, sizeof( sp_gameListener ) );
	sp_gameListener.axis[0][0] = sp_gameListener.axis[1][1] = sp_gameListener.axis[2][2] = 1.0f;
	sp_gameLoopsHigh = 0;
	sp_startSeq = sp_respatSeq = 0;
	sp_settingsValid = qfalse;
	sp_resetsSeen = sp_statsResetsSent = sp_clearRingAsked = 0;
	sp_pathReady = qfalse;

	// render side
	Com_Memset( sp_channels, 0, sizeof( sp_channels ) );
	Com_Memset( sp_entities, 0, sizeof( sp_entities ) );
	Com_Memset( sp_chanTail, 0, sizeof( sp_chanTail ) );
	Com_Memset( &sp_listener, 0, sizeof( sp_listener ) );
	sp_listener.axis[0][0] = sp_listener.axis[1][1] = sp_listener.axis[2][2] = 1.0f;
	Com_Memset( &sp_rs, 0, sizeof( sp_rs ) );
	sp_snapFront = NULL;
	sp_respatApplied = 0;
	sp_glideSpan = sp_updateSpan = 0;
	sp_fdKernel = SND_FracDelayKernel();
	sp_mixtime = sp_loopEpoch = 0;
	sp_clickLeft = 0;
	sp_stageStart = sp_stageEnd = 0;
	Com_Memset( &sp_stats, 0, sizeof( sp_stats ) );
	sp_stats.limMin = 1.0f;
	sp_statsResetsSeen = 0;
	SP_LimiterReset();

	// the drive
	sp_dmaBuffers = 0;
	sp_oldSamplePos = 0;
	sp_soundtime = sp_cursor = sp_clearedTo = 0;
	sp_clockValid = qfalse;
	sp_clearRingDone = 0;
	Com_Memset( &sp_lead, 0, sizeof( sp_lead ) );

	// before SR_FrontResponse, so the loudness calibration uses the chosen interpolation
	SP_ApplyHRTFInterpolation();
	sp_renderer = NULL;
	if ( dma.channels == 2 ) {
		int i;
		// Steam Audio, when it loads, gives the reflections and paths their
		// HRTF whichever renderer plays the direct sound
		if ( SPH_Init( s_steamAudioLib->string, s_hrtfFile->string, dma.speed, sp_block ) ) {
			const float response = SR_FrontResponse( &sr_steamAudio, sp_block );
			sp_saGain = ( response > 1e-6f ) ? SP_HRTF_FRONT_LEVEL / response : SP_HRTF_FRONT_LEVEL;
		}
		sp_renderer = SR_Start( s_hrtfRenderer->string, dma.speed, sp_block );
		if ( sp_renderer == &sr_steamAudio ) {
			sp_hrtfGain = sp_saGain;
			Com_Printf( "HRTF front response %.3f, gain %.3f\n", SP_HRTF_FRONT_LEVEL / sp_hrtfGain, sp_hrtfGain );
		} else if ( sp_renderer ) {
			const float response = SR_FrontResponse( sp_renderer, sp_block );
			sp_hrtfGain = ( response > 1e-6f ) ? SP_HRTF_FRONT_LEVEL / response : SP_HRTF_FRONT_LEVEL;
			Com_Printf( "HRTF %s: front response %.3f, gain %.3f\n", sp_renderer->name, response, sp_hrtfGain );
		}
		sp_bus = SP_NewBus();
		for ( i = 0; i < MAX_CHANNELS; i++ )
			sp_chanHRTF[i] = SP_NewVoice( sp_bus );
		// the diffuse share of wide sources, at the renderer's level (#88)
		if ( sp_renderer && SPR_Init( dma.speed, sp_block ) )
			sp_spread = SPR_CreateBus( sp_renderer );
	}
	if ( SPH_Active() ) {
		if ( SP_SteamReflections() ) {
			sphReflSettings_t rs;
			rs.numSlots = SP_REFL_SLOTS;
			rs.duration = s_reflectionDuration->value;
			rs.convolution = !Q_stricmp( s_reflectionType->string, "convolution" );
			rs.rays = s_reflectionRays->integer;
			rs.embree = s_reflectionEmbree->integer != 0;
			rs.order = s_reflectionOrder->integer;
			rs.earlyTime = s_reflectionEarlyTime->value;
			rs.frame = SP_LaneBlock();
			sp_reflActive = SPH_ReflectionsInit( &rs );
			if ( sp_reflActive )
				SP_ReflDecodeInit( qfalse );
			if ( sp_reflActive && SPH_ReflectionsSplit() ) {
				// the lane (#14): its block plus two device periods less a
				// render block, in render blocks (snd_sp_lane.c)
				const int period = dma.period > 0 ? dma.period : sp_pullPeriod;
				const int delay = SPH_ReflectionsFrame() + ( 2 * MAX( period, sp_block ) - sp_block + sp_block - 1 ) / sp_block * sp_block;
				sp_lane = SP_LaneCreate( SPH_ReflectionsFrame(), sp_block, delay );
				if ( sp_lane ) {
					SPH_ReflectionsSetLaneDelay( delay );
					Com_Printf( "reflections: a lane of their own, blocks of %i frames, %.1f ms after the direct sound\n",
						SPH_ReflectionsFrame(), delay * 1000.0f / dma.speed );
				} else {
					Com_Printf( S_COLOR_YELLOW "reflections: couldn't make their lane, no reflections (s_reflectionBlock 0 plays them without one)\n" );
					SP_ReflDecodeShutdown();
					SPH_ReflectionsShutdown();
					sp_reflActive = qfalse;
				}
			}
		}
	}
	Com_Memset( sp_refl, 0, sizeof( sp_refl ) );
	Com_Memset( sp_gamePathSearched, 0, sizeof( sp_gamePathSearched ) );
	Com_Memset( sp_gamePathOpens, 0, sizeof( sp_gamePathOpens ) );
	sp_gamePathNext = 0;
	sp_gameMoverClockSet = qfalse;
	sp_captureMoverSteps = 0;
	sp_captureMoverSeconds = 0.0;
	SP_PathVoicesInit();
	// the engine's late tail (#17): its tails now, with the mixer thread stopped
	sp_tailActive = SP_TailReflections();
	if ( sp_tailActive ) {
		SP_TailsInit();
		SP_RoomInit();
		SP_ReflDecodeInit( qtrue );
		Com_Printf( "reflections: the engine's late tail, %i slots\n", SP_REFL_SLOTS );
	}
	// the image sources (#16), where their taps can go: hoa5's bus, or the
	// reflections' order-3 early part decoded by MagLS (of
	// Steam Audio's reflections or the engine's tail)
	if ( dma.channels == 2 && ( sp_renderer == &sr_hoa5 || sp_reflEarlyDecoder.h ) )
		SP_ImageInit( dma.speed, s_reflectionEarlyTime->value );
	// the early fill (#212), over the engine's tail
	if ( sp_tailActive && SP_ImageActive() )
		SP_FillInit( dma.speed, s_reflectionEarlyTime->value );
	s_reflectionEarly->modified = qtrue;
	sp_reflMap[0] = '\0';
	sp_reflKey[0] = '\0';
	sp_imageMap[0] = '\0';
	sp_imageKey[0] = '\0';

	// other drivers may restart the device or shut sound down from inside
	// their buffer calls, which must stay on the main thread
	sp_threadWanted = s_spatialThread->integer != 0;
	if ( sp_threadWanted && !SP_DriverMeasured() ) {
		Com_Printf( "spatial: mixer thread needs a sound driver it can call from its thread (SDL, PipeWire, Core Audio), mixing on the main thread\n" );
		sp_threadWanted = qfalse;
	}
	Snd_AtomicSet( &sp_mixAheadFrames, SP_MixAhead() );

	S_Spatial_StopAllSounds();

	Cmd_AddCommand( "s_spatialTest", S_Spatial_Test_f );
	Cmd_AddCommand( "s_pathingCompare", S_Spatial_PathingCompare_f );
	Cmd_AddCommand( "s_spatialCostTest", S_Spatial_CostTest_f );
	Cmd_AddCommand( "s_spatialWidthTest", S_Spatial_WidthTest_f );
	Cmd_AddCommand( "s_mapSpeakers", S_Spatial_MapSpeakers_f );
	Cmd_AddCommand( "s_surfaceMaterials", S_Spatial_SurfaceMaterials_f );
	Cmd_AddCommand( "s_levelKeyTest", S_Spatial_LevelKeyTest_f );
	Cmd_AddCommand( "s_spatialSweepTest", S_Spatial_SweepTest_f );
	Cmd_AddCommand( "s_nearFieldTest", S_Spatial_NearFieldTest_f );
	Cmd_AddCommand( "s_occlusionTest", S_Spatial_OcclusionTest_f );
	Cmd_AddCommand( "s_reflectionTest", S_Spatial_ReflectionTest_f );
	Cmd_AddCommand( "s_reflectionOrderTest", S_Spatial_ReflectionOrderTest_f );
	Cmd_AddCommand( "s_reflectionBorrowTest", S_Spatial_ReflectionBorrowTest_f );
	Cmd_AddCommand( "s_localSoundTest", S_Spatial_LocalSoundTest_f );
	Cmd_AddCommand( "s_pathingTest", S_Spatial_PathingTest_f );
	Cmd_AddCommand( "s_pathingDoorTest", S_Spatial_PathingDoorTest_f );
	Cmd_AddCommand( "s_imageSourceTest", S_Spatial_ImageSourceTest_f );
	Cmd_AddCommand( "s_latencyTest", S_Spatial_LatencyTest_f );
	Cmd_AddCommand( "s_latencyClick", S_Spatial_LatencyClick_f );

	si->Shutdown = S_Spatial_Shutdown;
	si->StartSound = S_Spatial_StartSound;
	si->StartLocalSound = S_Spatial_StartLocalSound;
	si->StartBackgroundTrack = SP_StartBackgroundTrack;
	si->StopBackgroundTrack = SP_StopBackgroundTrack;
	si->RawSamples = SP_RawSamples;
	si->StopAllSounds = S_Spatial_StopAllSounds;
	si->ClearLoopingSounds = S_Spatial_ClearLoopingSounds;
	si->AddLoopingSound = S_Spatial_AddLoopingSound;
	si->AddRealLoopingSound = S_Spatial_AddRealLoopingSound;
	si->StopLoopingSound = S_Spatial_StopLoopingSound;
	si->Respatialize = S_Spatial_Respatialize;
	si->UpdateEntityPosition = S_Spatial_UpdateEntityPosition;
	si->Update = S_Spatial_Update;
	si->DisableSounds = S_Spatial_DisableSounds;
	si->BeginRegistration = S_Spatial_BeginRegistration;
	si->RegisterSound = S_Spatial_RegisterSound;
	si->ClearSoundBuffer = S_Spatial_ClearSoundBuffer;
	si->SoundInfo = S_Spatial_SoundInfo;
	si->SoundList = S_Spatial_SoundList;

	// the render side starts with the cvars' settings, as the mixer thread
	// may mix before the first S_Update (a level loaded from the command line)
	SP_SyncSettings();
	SP_Drain();
	SP_StartThread();

	return qtrue;
}
