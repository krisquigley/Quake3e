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
 * snd_steamaudio.c -- HRTF through Steam Audio, for the spatial backend
 *
 * The only file that knows about Steam Audio. The library is loaded at
 * runtime (s_steamAudioLib), so the engine builds and runs without it.
 * The mixer sees a small voice API (declared in snd_local.h): one binaural
 * filter state per playing sound, processed in fixed blocks of mono audio.
 *
 * Reflections: the level's triangles go into a Steam Audio scene, and a
 * worker thread keeps re-simulating how sound from each slot (a sound
 * position) bounces around it to the listener. Each slot's audio goes
 * through a hybrid reverb: convolution with the simulated impulse response
 * for the early part (first-order Ambisonics, so reflections keep their
 * direction), then a parametric tail matched to it. All slots are summed,
 * spread into a diffuse field and decoded once per block to headphones
 * with the same HRTF.
 *
 * Threads (#5). Three roles call in here:
 *  - The game side (the main thread): SPH_Init, SPH_Shutdown,
 *    SPH_SetInterpolation, SPH_Describe, creating and releasing voices,
 *    SPH_ReflectionsInit/Shutdown, SPH_ReflectionsDescribe,
 *    SPH_ReflectionsSetGeometry, SPH_PathingSetEnabled, SPH_PathingReady,
 *    SPH_PathingTakeCache, SPH_ReflectionsOrder and SPH_ReflectionsSetSync. Init and shutdown
 *    run only while the render side is stopped (no mixer thread yet, or
 *    joined).
 *  - The render side (the spatial mixer's thread, or the main thread in
 *    push mode, video capture and the test commands): processing voices,
 *    SPH_ReflectionsProcess/Output/Bus/Update/Reset, SPH_ReflectionsSetLive,
 *    SPH_PathingSetRender, SPH_PathingArrival, and SPH_ReflectionsSimulate
 *    when the simulation is synchronous (capture, tests). Process and
 *    Output own the mixing buffers (amb, ambTmp, path*, silence) and the
 *    mixing stats, which they publish with atomics for s_info.
 *  - The reflection worker (SA_Thread): one simulation step at a time
 *    under simLock, and the scene, mesh and probes it alone builds.
 * What the worker and the other two share goes under dataLock. A voice is
 * one Steam Audio effect, used by one side at a time: made on the game side
 * before the render side first sees it, and released only after the render
 * side has stopped using it.
 */

#include "snd_local.h"
#include "snd_renderer.h"
#include "snd_ambisonics.h"
#include "snd_pathing.h"
#include "../steamaudio/include/phonon.h"

#include "snd_thread.h"
#include "snd_tracer.h"

typedef IPLerror				(IPLCALL *pContextCreate_t)( IPLContextSettings*, IPLContext* );
typedef void					(IPLCALL *pContextRelease_t)( IPLContext* );
typedef IPLerror				(IPLCALL *pHRTFCreate_t)( IPLContext, IPLAudioSettings*, IPLHRTFSettings*, IPLHRTF* );
typedef void					(IPLCALL *pHRTFRelease_t)( IPLHRTF* );
typedef IPLerror				(IPLCALL *pBinauralCreate_t)( IPLContext, IPLAudioSettings*, IPLBinauralEffectSettings*, IPLBinauralEffect* );
typedef void					(IPLCALL *pBinauralRelease_t)( IPLBinauralEffect* );
typedef void					(IPLCALL *pBinauralReset_t)( IPLBinauralEffect );
typedef IPLAudioEffectState		(IPLCALL *pBinauralApply_t)( IPLBinauralEffect, IPLBinauralEffectParams*, IPLAudioBuffer*, IPLAudioBuffer* );
typedef IPLAudioEffectState		(IPLCALL *pBinauralGetTail_t)( IPLBinauralEffect, IPLAudioBuffer* );
typedef IPLerror				(IPLCALL *pEmbreeCreate_t)( IPLContext, void*, IPLEmbreeDevice* );
typedef void					(IPLCALL *pEmbreeRelease_t)( IPLEmbreeDevice* );
typedef IPLerror				(IPLCALL *pSceneCreate_t)( IPLContext, IPLSceneSettings*, IPLScene* );
typedef void					(IPLCALL *pSceneRelease_t)( IPLScene* );
typedef void					(IPLCALL *pSceneCommit_t)( IPLScene );
typedef IPLerror				(IPLCALL *pStaticMeshCreate_t)( IPLScene, IPLStaticMeshSettings*, IPLStaticMesh* );
typedef void					(IPLCALL *pStaticMeshRelease_t)( IPLStaticMesh* );
typedef void					(IPLCALL *pStaticMeshAdd_t)( IPLStaticMesh, IPLScene );
typedef IPLerror				(IPLCALL *pSimulatorCreate_t)( IPLContext, IPLSimulationSettings*, IPLSimulator* );
typedef void					(IPLCALL *pSimulatorRelease_t)( IPLSimulator* );
typedef void					(IPLCALL *pSimulatorSetScene_t)( IPLSimulator, IPLScene );
typedef void					(IPLCALL *pSimulatorSetSharedInputs_t)( IPLSimulator, IPLSimulationFlags, IPLSimulationSharedInputs* );
typedef void					(IPLCALL *pSimulatorCommit_t)( IPLSimulator );
typedef void					(IPLCALL *pSimulatorRunReflections_t)( IPLSimulator );
typedef IPLerror				(IPLCALL *pSourceCreate_t)( IPLSimulator, IPLSourceSettings*, IPLSource* );
typedef void					(IPLCALL *pSourceRelease_t)( IPLSource* );
typedef void					(IPLCALL *pSourceAdd_t)( IPLSource, IPLSimulator );
typedef void					(IPLCALL *pSourceSetInputs_t)( IPLSource, IPLSimulationFlags, IPLSimulationInputs* );
typedef void					(IPLCALL *pSourceGetOutputs_t)( IPLSource, IPLSimulationFlags, IPLSimulationOutputs* );
typedef IPLerror				(IPLCALL *pReflectionCreate_t)( IPLContext, IPLAudioSettings*, IPLReflectionEffectSettings*, IPLReflectionEffect* );
typedef void					(IPLCALL *pReflectionRelease_t)( IPLReflectionEffect* );
typedef void					(IPLCALL *pReflectionReset_t)( IPLReflectionEffect );
typedef IPLAudioEffectState		(IPLCALL *pReflectionApply_t)( IPLReflectionEffect, IPLReflectionEffectParams*, IPLAudioBuffer*, IPLAudioBuffer*, IPLReflectionMixer );
typedef IPLerror				(IPLCALL *pDecodeCreate_t)( IPLContext, IPLAudioSettings*, IPLAmbisonicsDecodeEffectSettings*, IPLAmbisonicsDecodeEffect* );
typedef void					(IPLCALL *pDecodeRelease_t)( IPLAmbisonicsDecodeEffect* );
typedef IPLAudioEffectState		(IPLCALL *pDecodeApply_t)( IPLAmbisonicsDecodeEffect, IPLAmbisonicsDecodeEffectParams*, IPLAudioBuffer*, IPLAudioBuffer* );
typedef IPLerror				(IPLCALL *pProbeBatchCreate_t)( IPLContext, IPLProbeBatch* );
typedef void					(IPLCALL *pProbeBatchRelease_t)( IPLProbeBatch* );
typedef void					(IPLCALL *pProbeBatchAddProbe_t)( IPLProbeBatch, IPLSphere );
typedef void					(IPLCALL *pProbeBatchCommit_t)( IPLProbeBatch );
typedef void					(IPLCALL *pProbeBatchSave_t)( IPLProbeBatch, IPLSerializedObject );
typedef IPLerror				(IPLCALL *pProbeBatchLoad_t)( IPLContext, IPLSerializedObject, IPLProbeBatch* );
typedef IPLint32				(IPLCALL *pProbeBatchGetNumProbes_t)( IPLProbeBatch );
typedef IPLerror				(IPLCALL *pSerializedObjectCreate_t)( IPLContext, IPLSerializedObjectSettings*, IPLSerializedObject* );
typedef void					(IPLCALL *pSerializedObjectRelease_t)( IPLSerializedObject* );
typedef IPLsize					(IPLCALL *pSerializedObjectGetSize_t)( IPLSerializedObject );
typedef IPLbyte*				(IPLCALL *pSerializedObjectGetData_t)( IPLSerializedObject );
typedef void					(IPLCALL *pPathBakerBake_t)( IPLContext, IPLPathBakeParams*, IPLProgressCallback, void* );
typedef void					(IPLCALL *pPathBakerCancelBake_t)( IPLContext );
typedef void					(IPLCALL *pSimulatorProbeBatch_t)( IPLSimulator, IPLProbeBatch );
typedef void					(IPLCALL *pSimulatorRunPathing_t)( IPLSimulator );
typedef IPLerror				(IPLCALL *pPathEffectCreate_t)( IPLContext, IPLAudioSettings*, IPLPathEffectSettings*, IPLPathEffect* );
typedef void					(IPLCALL *pPathEffectRelease_t)( IPLPathEffect* );
typedef void					(IPLCALL *pPathEffectReset_t)( IPLPathEffect );
typedef IPLAudioEffectState		(IPLCALL *pPathEffectApply_t)( IPLPathEffect, IPLPathEffectParams*, IPLAudioBuffer*, IPLAudioBuffer* );

static struct {
	void				*lib;
	IPLContext			context;
	IPLHRTF				hrtf;
	IPLAudioSettings	audio;
	char				desc[MAX_OSPATH + 64];

	pContextCreate_t	ContextCreate;
	pContextRelease_t	ContextRelease;
	pHRTFCreate_t		HRTFCreate;
	pHRTFRelease_t		HRTFRelease;
	pBinauralCreate_t	BinauralCreate;
	pBinauralRelease_t	BinauralRelease;
	pBinauralReset_t	BinauralReset;
	pBinauralApply_t	BinauralApply;
	pBinauralGetTail_t	BinauralGetTail;

	pEmbreeCreate_t				EmbreeCreate;
	pEmbreeRelease_t			EmbreeRelease;
	pSceneCreate_t				SceneCreate;
	pSceneRelease_t				SceneRelease;
	pSceneCommit_t				SceneCommit;
	pStaticMeshCreate_t			StaticMeshCreate;
	pStaticMeshRelease_t		StaticMeshRelease;
	pStaticMeshAdd_t			StaticMeshAdd;
	pSimulatorCreate_t			SimulatorCreate;
	pSimulatorRelease_t			SimulatorRelease;
	pSimulatorSetScene_t		SimulatorSetScene;
	pSimulatorSetSharedInputs_t	SimulatorSetSharedInputs;
	pSimulatorCommit_t			SimulatorCommit;
	pSimulatorRunReflections_t	SimulatorRunReflections;
	pSourceCreate_t				SourceCreate;
	pSourceRelease_t			SourceRelease;
	pSourceAdd_t				SourceAdd;
	pSourceSetInputs_t			SourceSetInputs;
	pSourceGetOutputs_t			SourceGetOutputs;
	pReflectionCreate_t			ReflectionCreate;
	pReflectionRelease_t		ReflectionRelease;
	pReflectionReset_t			ReflectionReset;
	pReflectionApply_t			ReflectionApply;
	pDecodeCreate_t				DecodeCreate;
	pDecodeRelease_t			DecodeRelease;
	pDecodeApply_t				DecodeApply;

	pProbeBatchCreate_t			ProbeBatchCreate;
	pProbeBatchRelease_t		ProbeBatchRelease;
	pProbeBatchAddProbe_t		ProbeBatchAddProbe;
	pProbeBatchCommit_t			ProbeBatchCommit;
	pProbeBatchSave_t			ProbeBatchSave;
	pProbeBatchLoad_t			ProbeBatchLoad;
	pProbeBatchGetNumProbes_t	ProbeBatchGetNumProbes;
	pSerializedObjectCreate_t	SerializedObjectCreate;
	pSerializedObjectRelease_t	SerializedObjectRelease;
	pSerializedObjectGetSize_t	SerializedObjectGetSize;
	pSerializedObjectGetData_t	SerializedObjectGetData;
	pPathBakerBake_t			PathBakerBake;
	pPathBakerCancelBake_t		PathBakerCancelBake;
	pSimulatorProbeBatch_t		SimulatorAddProbeBatch;
	pSimulatorProbeBatch_t		SimulatorRemoveProbeBatch;
	pSimulatorRunPathing_t		SimulatorRunPathing;
	pPathEffectCreate_t			PathEffectCreate;
	pPathEffectRelease_t		PathEffectRelease;
	pPathEffectReset_t			PathEffectReset;
	pPathEffectApply_t			PathEffectApply;
} sa;


static void *SA_Load( const char *name ) {
	void *lib = Sys_LoadLibrary( name );
	if ( !lib && !strchr( name, '/' ) && !strchr( name, '\\' ) ) {
		// also look next to the executable
		lib = Sys_LoadLibrary( va( "%s%c%s", Sys_Pwd(), PATH_SEP, name ) );
	}
	return lib;
}


static qboolean SA_FileExists( const char *path ) {
	FILE *f = Sys_FOpen( path, "rb" );
	if ( !f )
		return qfalse;
	fclose( f );
	return qtrue;
}


/*
================
SPH_Init

Loads Steam Audio and creates an HRTF for the given output rate and block
size: from sofaPath (an OS path to a SimpleFreeFieldHRIR .sofa file) when
given, otherwise Steam Audio's built-in one. Returns qfalse (and leaves
HRTF disabled) on any failure.
================
*/
qboolean SPH_Init( const char *libName, const char *sofaPath, int rate, int frameSize ) {
	IPLContextSettings cs;
	IPLHRTFSettings hs;
	IPLerror err;

	SPH_Shutdown();

	if ( !libName || !libName[0] )
		return qfalse;

	sa.lib = SA_Load( libName );
	if ( !sa.lib ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't load %s, HRTF disabled (set s_steamAudioLib)\n", libName );
		return qfalse;
	}

	sa.ContextCreate = (pContextCreate_t)Sys_LoadFunction( sa.lib, "iplContextCreate" );
	sa.ContextRelease = (pContextRelease_t)Sys_LoadFunction( sa.lib, "iplContextRelease" );
	sa.HRTFCreate = (pHRTFCreate_t)Sys_LoadFunction( sa.lib, "iplHRTFCreate" );
	sa.HRTFRelease = (pHRTFRelease_t)Sys_LoadFunction( sa.lib, "iplHRTFRelease" );
	sa.BinauralCreate = (pBinauralCreate_t)Sys_LoadFunction( sa.lib, "iplBinauralEffectCreate" );
	sa.BinauralRelease = (pBinauralRelease_t)Sys_LoadFunction( sa.lib, "iplBinauralEffectRelease" );
	sa.BinauralReset = (pBinauralReset_t)Sys_LoadFunction( sa.lib, "iplBinauralEffectReset" );
	sa.BinauralApply = (pBinauralApply_t)Sys_LoadFunction( sa.lib, "iplBinauralEffectApply" );
	sa.BinauralGetTail = (pBinauralGetTail_t)Sys_LoadFunction( sa.lib, "iplBinauralEffectGetTail" );

	// reflections (optional: checked in SPH_ReflectionsInit)
	sa.EmbreeCreate = (pEmbreeCreate_t)Sys_LoadFunction( sa.lib, "iplEmbreeDeviceCreate" );
	sa.EmbreeRelease = (pEmbreeRelease_t)Sys_LoadFunction( sa.lib, "iplEmbreeDeviceRelease" );
	sa.SceneCreate = (pSceneCreate_t)Sys_LoadFunction( sa.lib, "iplSceneCreate" );
	sa.SceneRelease = (pSceneRelease_t)Sys_LoadFunction( sa.lib, "iplSceneRelease" );
	sa.SceneCommit = (pSceneCommit_t)Sys_LoadFunction( sa.lib, "iplSceneCommit" );
	sa.StaticMeshCreate = (pStaticMeshCreate_t)Sys_LoadFunction( sa.lib, "iplStaticMeshCreate" );
	sa.StaticMeshRelease = (pStaticMeshRelease_t)Sys_LoadFunction( sa.lib, "iplStaticMeshRelease" );
	sa.StaticMeshAdd = (pStaticMeshAdd_t)Sys_LoadFunction( sa.lib, "iplStaticMeshAdd" );
	sa.SimulatorCreate = (pSimulatorCreate_t)Sys_LoadFunction( sa.lib, "iplSimulatorCreate" );
	sa.SimulatorRelease = (pSimulatorRelease_t)Sys_LoadFunction( sa.lib, "iplSimulatorRelease" );
	sa.SimulatorSetScene = (pSimulatorSetScene_t)Sys_LoadFunction( sa.lib, "iplSimulatorSetScene" );
	sa.SimulatorSetSharedInputs = (pSimulatorSetSharedInputs_t)Sys_LoadFunction( sa.lib, "iplSimulatorSetSharedInputs" );
	sa.SimulatorCommit = (pSimulatorCommit_t)Sys_LoadFunction( sa.lib, "iplSimulatorCommit" );
	sa.SimulatorRunReflections = (pSimulatorRunReflections_t)Sys_LoadFunction( sa.lib, "iplSimulatorRunReflections" );
	sa.SourceCreate = (pSourceCreate_t)Sys_LoadFunction( sa.lib, "iplSourceCreate" );
	sa.SourceRelease = (pSourceRelease_t)Sys_LoadFunction( sa.lib, "iplSourceRelease" );
	sa.SourceAdd = (pSourceAdd_t)Sys_LoadFunction( sa.lib, "iplSourceAdd" );
	sa.SourceSetInputs = (pSourceSetInputs_t)Sys_LoadFunction( sa.lib, "iplSourceSetInputs" );
	sa.SourceGetOutputs = (pSourceGetOutputs_t)Sys_LoadFunction( sa.lib, "iplSourceGetOutputs" );
	sa.ReflectionCreate = (pReflectionCreate_t)Sys_LoadFunction( sa.lib, "iplReflectionEffectCreate" );
	sa.ReflectionRelease = (pReflectionRelease_t)Sys_LoadFunction( sa.lib, "iplReflectionEffectRelease" );
	sa.ReflectionReset = (pReflectionReset_t)Sys_LoadFunction( sa.lib, "iplReflectionEffectReset" );
	sa.ReflectionApply = (pReflectionApply_t)Sys_LoadFunction( sa.lib, "iplReflectionEffectApply" );
	sa.DecodeCreate = (pDecodeCreate_t)Sys_LoadFunction( sa.lib, "iplAmbisonicsDecodeEffectCreate" );
	sa.DecodeRelease = (pDecodeRelease_t)Sys_LoadFunction( sa.lib, "iplAmbisonicsDecodeEffectRelease" );
	sa.DecodeApply = (pDecodeApply_t)Sys_LoadFunction( sa.lib, "iplAmbisonicsDecodeEffectApply" );
	sa.ProbeBatchCreate = (pProbeBatchCreate_t)Sys_LoadFunction( sa.lib, "iplProbeBatchCreate" );
	sa.ProbeBatchRelease = (pProbeBatchRelease_t)Sys_LoadFunction( sa.lib, "iplProbeBatchRelease" );
	sa.ProbeBatchAddProbe = (pProbeBatchAddProbe_t)Sys_LoadFunction( sa.lib, "iplProbeBatchAddProbe" );
	sa.ProbeBatchCommit = (pProbeBatchCommit_t)Sys_LoadFunction( sa.lib, "iplProbeBatchCommit" );
	sa.ProbeBatchSave = (pProbeBatchSave_t)Sys_LoadFunction( sa.lib, "iplProbeBatchSave" );
	sa.ProbeBatchLoad = (pProbeBatchLoad_t)Sys_LoadFunction( sa.lib, "iplProbeBatchLoad" );
	sa.ProbeBatchGetNumProbes = (pProbeBatchGetNumProbes_t)Sys_LoadFunction( sa.lib, "iplProbeBatchGetNumProbes" );
	sa.SerializedObjectCreate = (pSerializedObjectCreate_t)Sys_LoadFunction( sa.lib, "iplSerializedObjectCreate" );
	sa.SerializedObjectRelease = (pSerializedObjectRelease_t)Sys_LoadFunction( sa.lib, "iplSerializedObjectRelease" );
	sa.SerializedObjectGetSize = (pSerializedObjectGetSize_t)Sys_LoadFunction( sa.lib, "iplSerializedObjectGetSize" );
	sa.SerializedObjectGetData = (pSerializedObjectGetData_t)Sys_LoadFunction( sa.lib, "iplSerializedObjectGetData" );
	sa.PathBakerBake = (pPathBakerBake_t)Sys_LoadFunction( sa.lib, "iplPathBakerBake" );
	sa.PathBakerCancelBake = (pPathBakerCancelBake_t)Sys_LoadFunction( sa.lib, "iplPathBakerCancelBake" );
	sa.SimulatorAddProbeBatch = (pSimulatorProbeBatch_t)Sys_LoadFunction( sa.lib, "iplSimulatorAddProbeBatch" );
	sa.SimulatorRemoveProbeBatch = (pSimulatorProbeBatch_t)Sys_LoadFunction( sa.lib, "iplSimulatorRemoveProbeBatch" );
	sa.SimulatorRunPathing = (pSimulatorRunPathing_t)Sys_LoadFunction( sa.lib, "iplSimulatorRunPathing" );
	sa.PathEffectCreate = (pPathEffectCreate_t)Sys_LoadFunction( sa.lib, "iplPathEffectCreate" );
	sa.PathEffectRelease = (pPathEffectRelease_t)Sys_LoadFunction( sa.lib, "iplPathEffectRelease" );
	sa.PathEffectReset = (pPathEffectReset_t)Sys_LoadFunction( sa.lib, "iplPathEffectReset" );
	sa.PathEffectApply = (pPathEffectApply_t)Sys_LoadFunction( sa.lib, "iplPathEffectApply" );

	if ( !sa.ContextCreate || !sa.ContextRelease || !sa.HRTFCreate || !sa.HRTFRelease || !sa.BinauralCreate
		|| !sa.BinauralRelease || !sa.BinauralReset || !sa.BinauralApply || !sa.BinauralGetTail ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: %s is missing functions, HRTF disabled\n", libName );
		SPH_Shutdown();
		return qfalse;
	}

	Com_Memset( &cs, 0, sizeof( cs ) );
	cs.version = STEAMAUDIO_VERSION;
	cs.simdLevel = IPL_SIMDLEVEL_AVX2;
	err = sa.ContextCreate( &cs, &sa.context );
	if ( err != IPL_STATUS_SUCCESS ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: context creation failed (%i); library version may not match headers %i.%i.%i\n",
			err, STEAMAUDIO_VERSION_MAJOR, STEAMAUDIO_VERSION_MINOR, STEAMAUDIO_VERSION_PATCH );
		SPH_Shutdown();
		return qfalse;
	}

	sa.audio.samplingRate = rate;
	sa.audio.frameSize = frameSize;

	Com_Memset( &hs, 0, sizeof( hs ) );
	hs.volume = 1.0f;
	hs.normType = IPL_HRTFNORMTYPE_RMS;		// similar loudness from every direction

	err = IPL_STATUS_FAILURE;
	if ( sofaPath && sofaPath[0] ) {
		if ( !SA_FileExists( sofaPath ) ) {
			Com_Printf( S_COLOR_YELLOW "Steam Audio: HRTF file %s not found, using the built-in HRTF\n", sofaPath );
		} else {
			hs.type = IPL_HRTFTYPE_SOFA;
			hs.sofaFileName = sofaPath;
			err = sa.HRTFCreate( sa.context, &sa.audio, &hs, &sa.hrtf );
			if ( err != IPL_STATUS_SUCCESS ) {
				Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't load HRTF file %s (%i), using the built-in HRTF\n", sofaPath, err );
				sa.hrtf = NULL;
			}
		}
	}
	if ( err != IPL_STATUS_SUCCESS ) {
		hs.type = IPL_HRTFTYPE_DEFAULT;
		hs.sofaFileName = NULL;
		sofaPath = NULL;
		err = sa.HRTFCreate( sa.context, &sa.audio, &hs, &sa.hrtf );
	}
	if ( err != IPL_STATUS_SUCCESS ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: HRTF creation failed (%i)\n", err );
		SPH_Shutdown();
		return qfalse;
	}

	Com_sprintf( sa.desc, sizeof( sa.desc ), "Steam Audio %i.%i.%i, %s HRTF, %i Hz, %i-frame blocks",
		STEAMAUDIO_VERSION_MAJOR, STEAMAUDIO_VERSION_MINOR, STEAMAUDIO_VERSION_PATCH,
		sofaPath ? COM_SkipPath( (char *)sofaPath ) : "built-in", rate, frameSize );
	Com_Printf( "%s\n", sa.desc );
	return qtrue;
}


void SPH_Shutdown( void ) {
	SPH_ReflectionsShutdown();
	if ( sa.hrtf && sa.HRTFRelease )
		sa.HRTFRelease( &sa.hrtf );
	if ( sa.context && sa.ContextRelease )
		sa.ContextRelease( &sa.context );
	if ( sa.lib )
		Sys_UnloadLibrary( sa.lib );
	Com_Memset( &sa, 0, sizeof( sa ) );
}


qboolean SPH_Active( void ) {
	return sa.hrtf != NULL;
}


const char *SPH_Describe( void ) {
	return sa.hrtf ? sa.desc : "off";
}


/*
================
SPH_SetInterpolation

How the binaural effect picks the HRTF between measured directions.
Bilinear blends the four nearest; in Steam Audio 4.8.1 that removes most of
the interaural time difference (SADIE II D1, 90 degrees: about 50 us left
of 790 us; #3's motion test). Nearest keeps it and steps between measured
directions. Read on every SA_Process, so it can change while sound plays.
================
*/
// a setting, not library state: kept out of sa, which SPH_Shutdown clears
// (and SPH_Init calls SPH_Shutdown first). Set on the game side, read on
// the render side.
static sndAtomic_t sa_nearest;

void SPH_SetInterpolation( qboolean nearest ) {
	Snd_AtomicSet( &sa_nearest, nearest ? 1 : 0 );
}


static void *SA_CreateVoice( srBus_t *bus ) {
	IPLBinauralEffectSettings es;
	IPLBinauralEffect effect = NULL;
	if ( !sa.hrtf )
		return NULL;
	es.hrtf = sa.hrtf;
	if ( sa.BinauralCreate( sa.context, &sa.audio, &es, &effect ) != IPL_STATUS_SUCCESS )
		return NULL;
	return effect;
}


static void SA_ReleaseVoice( void **voice ) {
	if ( *voice && sa.BinauralRelease ) {
		IPLBinauralEffect effect = (IPLBinauralEffect)*voice;
		sa.BinauralRelease( &effect );
	}
	*voice = NULL;
}


static void SA_ResetVoice( void *voice ) {
	if ( voice )
		sa.BinauralReset( (IPLBinauralEffect)voice );
}


/*
================
SA_Process

Spatializes one block of mono audio. start and end are the poses at the
block's start and end (snd_renderer.h). Steam Audio's binaural effect takes
one direction per block, so this uses end's, and it has no width. Writes
(not adds) frameSize samples to outL and outR.
================
*/
static void SA_Process( void *voice, const float *mono, const srPose_t *start, const srPose_t *end, float *outL, float *outR ) {
	const float *dirEnd = end->dir;
	IPLBinauralEffectParams params;
	IPLAudioBuffer in, out;
	float *inData[1], *outData[2];

	inData[0] = (float *)mono;	// Steam Audio reads it
	outData[0] = outL;
	outData[1] = outR;
	in.numChannels = 1;
	in.numSamples = sa.audio.frameSize;
	in.data = inData;
	out.numChannels = 2;
	out.numSamples = sa.audio.frameSize;
	out.data = outData;

	// Steam Audio: right-handed, +x right, +y up, -z ahead
	Com_Memset( &params, 0, sizeof( params ) );
	(void)start;
	params.direction.x = -dirEnd[1];
	params.direction.y = dirEnd[2];
	params.direction.z = -dirEnd[0];
	params.interpolation = Snd_AtomicGet( &sa_nearest ) ? IPL_HRTFINTERPOLATION_NEAREST : IPL_HRTFINTERPOLATION_BILINEAR;
	params.spatialBlend = 1.0f;
	params.hrtf = sa.hrtf;
	params.peakDelays = NULL;

	sa.BinauralApply( (IPLBinauralEffect)voice, &params, &in, &out );
}


/*
================
SA_Tail

Writes the next block of the effect's remaining output after its input
stopped. Returns qtrue while more tail remains after this block.
================
*/
static qboolean SA_Tail( void *voice, float *outL, float *outR ) {
	IPLAudioBuffer out;
	float *outData[2];
	outData[0] = outL;
	outData[1] = outR;
	out.numChannels = 2;
	out.numSamples = sa.audio.frameSize;
	out.data = outData;
	return sa.BinauralGetTail( (IPLBinauralEffect)voice, &out ) == IPL_AUDIOEFFECTSTATE_TAILREMAINING;
}


/*
================
sr_steamAudio

Steam Audio's binaural effect as a renderer of the direct sound. SPH_Init
loads the library and the HRTF (the reflections use them too), so Init only
checks that it did, at the same block size.
================
*/
static qboolean SA_RendererInit( int rate, int frameSize ) {
	if ( !sa.hrtf ) {
		Com_Printf( "HRTF renderer steamaudio: Steam Audio is not loaded (s_steamAudioLib)\n" );
		return qfalse;
	}
	if ( rate != sa.audio.samplingRate || frameSize != sa.audio.frameSize ) {
		Com_Printf( S_COLOR_YELLOW "HRTF renderer steamaudio: loaded for %i Hz and %i-frame blocks, not %i and %i\n",
			sa.audio.samplingRate, sa.audio.frameSize, rate, frameSize );
		return qfalse;
	}
	return qtrue;
}


static void SA_RendererShutdown( void ) {
	// the library and HRTF belong to SPH_Init and SPH_Shutdown
}


const sndRenderer_t sr_steamAudio = {
	"steamaudio",
	SA_RendererInit,
	SA_RendererShutdown,
	SPH_Describe,
	SA_CreateVoice,
	SA_ReleaseVoice,
	SA_ResetVoice,
	SA_Process,
	SA_Tail,
	NULL,			// no bus: each voice renders on its own
	NULL,
	NULL
};


// =======================================================================
// Reflections
// =======================================================================

#define SA_UNITS_PER_METRE	32.0f		// a player (56 units) is about 1.75 m
// Ambisonics order of the reflections: s_reflectionOrder, 1 or 3 (sar.order).
// Arrays are sized for the highest. Pathing and the diffuse field stay at
// order 1 whatever the reflections' order.
#define SA_MAX_ORDER		3
#define SA_MAX_CHANNELS		( ( SA_MAX_ORDER + 1 ) * ( SA_MAX_ORDER + 1 ) )
#define SA_PATH_ORDER		1
#define SA_LOW_CHANNELS		4			// order 1
#define SA_MAX_SLOTS		64
#define SA_DIFFUSE_SAMPLES	32
#define SA_SIM_THREADS		2

// pathing: probes are spheres of SA_PATH_RADIUS; two probes are linked when
// more than SA_PATH_THRESHOLD of the rays between them get through, up to
// SA_PATH_VISRANGE apart, and paths longer than SA_PATH_RANGE are dropped
// (sound that far round has faded anyway). The engine's own graph links
// probes by the same rule (snd_pathing.h), so the two compare.
#define SA_PATH_RADIUS		( PTH_RADIUS / SA_UNITS_PER_METRE )		// 0.5 m
#define SA_PATH_SAMPLES		PTH_SAMPLES								// points per probe (9 rays per pair)
#define SA_PATH_THRESHOLD	PTH_THRESHOLD
#define SA_PATH_VISRANGE	( PTH_VISRANGE / SA_UNITS_PER_METRE )	// 24 m
#define SA_PATH_RANGE		( PTH_RANGE / SA_UNITS_PER_METRE )		// 64 m
#define SA_PATH_THREADS		4
#define SA_PATH_MAGIC		0x48545053	// "SPTH"
#define SA_PATH_VERSION		2		// 2: the map's checksum (#237)

// the file saved for a map's pathing bake
typedef struct {
	int				magic;
	int				version;
	int				numProbes;
	int				numTris;
	unsigned int	probeChecksum;		// the probe positions, so a moved probe means a new bake
	int				dataSize;			// Steam Audio's serialized probe batch follows
	int				levelChecksum;		// the map's file checksum (CM_Checksum), so a rebuilt map means a new bake (#237)
} saPathHeader_t;
#define SA_HYBRID_TRANSITION	0.2f	// seconds of convolution before the parametric tail
#define SA_DIFFUSE_LEN		1024		// decorrelation filter length (about 21 ms at 48 kHz)
#define SA_DIFFUSE_TAPS		40			// velvet noise impulses per filter
// how much of W is spread into X, Y, Z. For the engine's MagLS decoder (#11), a
// sweep from 0 to 1 found the tail's ear coherence per ERB band closest to the
// HRTF's diffuse field at 1 (q3dm1, two positions): the reflections' own
// directional energy makes the rest of the difference, band by band
#define SA_DIFFUSE_GAIN		1.0f

#ifdef _WIN32
static int SA_TimeMs( void ) { return (int)GetTickCount(); }
static double SA_TimeSec( void ) {
	LARGE_INTEGER f, c;
	QueryPerformanceFrequency( &f );
	QueryPerformanceCounter( &c );
	return (double)c.QuadPart / (double)f.QuadPart;
}
#else
static int SA_TimeMs( void ) {
	struct timespec ts;
	clock_gettime( CLOCK_MONOTONIC, &ts );
	return (int)( ts.tv_sec * 1000 + ts.tv_nsec / 1000000 );
}
static double SA_TimeSec( void ) {
	struct timespec ts;
	clock_gettime( CLOCK_MONOTONIC, &ts );
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}
#endif

// Where a slot's paths arrive from, from the order-1 part of Steam Audio's
// shCoeffs. Steam Audio projects each path onto real orthonormal spherical
// harmonics (Google's library, core/src/core/sh.cpp, v4.8.1): Y00 = 0.282095
// and Y1m = 0.488603 times y, z, x of the direction in that library's frame
// (+x forward, +y left, +z up), which is (-z, -x, y) in Steam Audio's. One
// path of gain g gives c0 = 0.282095 g and (c1, c2, c3) = 0.488603 g (y, z, x),
// so (-c1, c2, -c3) / (sqrt(3) c0) is the gain-weighted mean of the arrival
// directions in Steam Audio's world frame: a unit vector for a single path,
// shorter when paths arrive from different sides.
typedef struct {
	qboolean	valid;
	IPLVector3	dir;		// mean arrival direction, unit, Steam Audio world frame
	float		spread;		// r: 1 for one direction, towards 0 for paths from opposite sides
	float		gain;		// sum of the path gains (c0 / Y00)
	float		eq[3];		// eqCoeffs: 0-800 Hz, 800 Hz-8 kHz, 8-22 kHz
} saPathInfo_t;

typedef struct {
	pthSplit_t	split;		// the three bands (PTH_Split, as the engine's paths)
	float		gain[3];	// band gains reached at the end of the last block
	float		ambShare;	// share of the path rendered at order 1, at the end of the last block
	int			silentBlocks;
} saPathVoice_t;

#define SA_PATHRENDER_AMBISONIC	0
#define SA_PATHRENDER_SOURCE	1
#define SA_PATH_XOVER_LOW		PTH_XOVER_LOW	// Steam Audio's band edges (core/src/core/bands.cpp)
#define SA_PATH_XOVER_HIGH		PTH_XOVER_HIGH
#define SA_PATH_SOURCE_GAIN		1.0f		// matches the level of one path rendered as Ambisonics

#define SA_SH_Y00			0.282095f
#define SA_SQRT3			1.7320508f

static struct {
	qboolean			active;
	// The reflections' block (#14): the effects, the simulators, the
	// diffusion and the decoders work in blocks of frame samples (audio's
	// frameSize). Without the lane it is the render block (sa.audio); with
	// it, the lane's (s_reflectionBlock), and the reflection side
	// (SPH_ReflectionsProcess, Output, Bus, Update, ResetEffects,
	// SetLive, SetImageSources) runs on the lane while the render side
	// keeps Steam Audio's paths at the render block (split: SPH_Paths*).
	int					frame;
	IPLAudioSettings	audio;
	qboolean			split;
	int					cutShift;				// split: samples SPH_IMAGES_CUT takes off early's response, the lane's delay
	int					numSlots;
	float				duration;
	qboolean			convolution;
	IPLReflectionEffectType type;
	int					rays;
	IPLEmbreeDevice		embree;					// NULL: Steam Audio's own ray tracer
	int					bounces;				// live, under dataLock
	int					intervalMs;				// live, under dataLock
	int					irSize;
	int					order;					// of the reflections: 1 or 3
	int					channels;				// ( order + 1 )^2
	int					earlyIrSize;			// order 3: samples of each response at order 3, when less than irSize
	// the image sources play the early part (#16), SPH_IMAGES_*. Cut: early's
	// response only takes its orders 0 and 1 out of the mix, and gives
	// nothing to ambEarly; keep: it isn't applied. Render side.
	int					imageSources;
	int					fullChannels;			// channels of effects: 4, or sar.channels at order 3 throughout
	// The mix (amb) is at busOrder: sar.order, or 1 when at order 3 for
	// earlyIrSize only. Then early's response goes to ambEarly, at order 3,
	// less its orders 0 and 1 from amb, so each is decoded at its own
	// order: amb (the order-1 response after earlyIrSize, the diffusion and
	// the paths) at order 1 and ambEarly (the response up to earlyIrSize)
	// at order 3.
	int					busOrder;
	int					busChannels;
	char				desc[MAX_QPATH + 320];

	IPLSimulator		simulator;
	IPLSource			sources[SA_MAX_SLOTS];
	// Each slot's reflections (SA_Reflect). effects, on sources' response,
	// over all of it, at order 1 or, at order 3 with no earlyIrSize, order
	// 3. At order 3 with earlyIrSize (#12), effects at order 1, and early on
	// earlySources' response for orders 2 and 3 over its first earlyIrSize
	// samples. An effect takes each new response into itself, so no two
	// effects can share one (Steam Audio's OverlapSaveConvolutionEffect
	// swaps it out of the source): earlySources simulates the same response
	// again, at the same place (the simulation is deterministic; checked by
	// s_reflectionOrderTest).
	IPLReflectionEffect	effects[SA_MAX_SLOTS];
	IPLReflectionEffect	early[SA_MAX_SLOTS];
	IPLSource			earlySources[SA_MAX_SLOTS];
	// earlySources' simulator, at order 3 for earlyIrSize only, so the main
	// one stays at order 1: every source holds its simulator's whole
	// response at its order, three times over (Steam Audio's triple buffer,
	// simulation_data.cpp), which at order 3 for all of it is 4 times the
	// memory (16 channels against 4)
	IPLSimulator		earlySimulator;
	// Each simulation hands its sources' responses over as it finishes, and
	// an effect takes a new one on its next block. So a slot's two effects
	// take theirs on the same block, the step holds irLock over both
	// simulations, and a render that can't get it (SA_Reflect's caller)
	// gives the effects holdIR and holdEarlyIR instead, the responses of
	// sources that are never simulated, which keep each effect on the one
	// it has.
	sndMutex_t			irLock;
	IPLSource			holdSource, holdEarlySource;
	IPLReflectionEffectIR	holdIR, holdEarlyIR;
	int					simOrder;				// the main simulator's: 1 with earlySimulator, else order
	IPLAmbisonicsDecodeEffect decode;
	float				*amb[SA_MAX_CHANNELS];		// summed Ambisonics for the current block
	float				*ambTmp[SA_MAX_CHANNELS];
	float				*ambEarly[SA_MAX_CHANNELS];		// with earlyIrSize, the order-3 mix
	float				*earlyL, *earlyR;				// its decoding (SPH_ReflectionsOutput)
	IPLAmbisonicsDecodeEffect	earlyDecode;
	float				*silence;				// frame zeros: the input of a slot with none
	IPLCoordinateSpace3	listenerSpace;			// the reflection side's copy, for decoding
	IPLCoordinateSpace3	pathListener;			// the paths' (render side): the same without the lane

	// diffuse field: decorrelated copies of W for the directional channels
	int					diffusePos[SA_LOW_CHANNELS - 1][SA_DIFFUSE_TAPS];
	float				diffuseGain[SA_LOW_CHANNELS - 1][SA_DIFFUSE_TAPS];
	float				*wHistory;				// SA_DIFFUSE_LEN + frameSize samples of W

	// worker
	sndThread_t			thread;
	qboolean			threadRunning;
	sndAtomic_t			quit;
	sndMutex_t			simLock;				// held for a whole simulation step
	sndMutex_t			dataLock;				// guards the fields below
	qboolean			sync;					// main thread drives simulation (capture, tests)
	spGeometry_t		*pendingGeom;
	qboolean			geomPending;
	IPLCoordinateSpace3	listener;
	IPLVector3			origins[SA_MAX_SLOTS];
	qboolean			slotActive[SA_MAX_SLOTS];
	int					slotGen[SA_MAX_SLOTS];		// bumped when a slot gets a new sound position: slotGenRender as of the last SPH_ReflectionsUpdate
	int					slotGenRender[SA_MAX_SLOTS];	// reflection side: set by SPH_ReflectionsResetEffects without the lock
	int					pathGen[SA_MAX_SLOTS];			// render side: bumped by SPH_PathsReset; the paths are the slot's once its simulation has it
	// render side: the device callback renders (SPH_SetRealtime), and what
	// SPH_ReflectionsProcess last chose per slot, reused when the lock is held
	qboolean			realtime;
	int					lastUse[SA_MAX_SLOTS];		// -1: none yet
	qboolean			lastPathed[SA_MAX_SLOTS];
	saPathInfo_t		lastInfo[SA_MAX_SLOTS];
	sndAtomic_t			lockMisses;					// times the render side found the lock held
	int					slotDoneGen[SA_MAX_SLOTS];	// generation the last finished simulation used
	char				sceneName[MAX_QPATH];
	int					sceneTris;
	int					lastSimMs;					// duration of the last simulation step

	// audio-side cost, for s_info: running totals the render side keeps and
	// publishes after each block, and SPH_ReflectionsDescribe's view of them
	// at its last report (the differences are since that report)
	double				mixSeconds;					// spent in Process/Output; render side
	unsigned int		mixBlocks;					// render side
	unsigned int		mixSlots;					// slot blocks processed; render side
	sndAtomic_t			pubMixUs;					// mixSeconds in microseconds, wrapping
	sndAtomic_t			pubMixBlocks;
	sndAtomic_t			pubMixSlots;
	unsigned int		seenMixUs, seenMixBlocks, seenMixSlots;	// game side

	// worker-owned
	IPLScene			scene;
	IPLStaticMesh		mesh;

	// pathing
	qboolean			pathingAvailable;		// library has it
	qboolean			pathingEnabled;			// s_pathing, under dataLock
	IPLPathEffect		pathEffects[SA_MAX_SLOTS];
	float				*pathAmb[SA_LOW_CHANNELS];	// summed path output for the current block (order 1)
	float				*pathAmbTmp[SA_LOW_CHANNELS];
	IPLAmbisonicsDecodeEffect pathDecode;		// split: the paths' own decoder, at the render block
	float				toEngineLow[SA_LOW_CHANNELS * SA_LOW_CHANNELS];	// SA_EngineMatrix at order 1, for the paths' bus
	int					pathQuiet;					// split: blocks since a path last played (their decoder rings on)
	float				toEngine[SA_MAX_CHANNELS * SA_MAX_CHANNELS];	// Steam Audio's Ambisonics to the engine's (SA_EngineMatrix), busOrder
	float				toEngineEarly[SA_MAX_CHANNELS * SA_MAX_CHANNELS];	// the same at order 3, for ambEarly
	IPLProbeBatch		probes;					// worker-owned; NULL until baked or loaded
	qboolean			pathReady;				// probes are in the simulator (dataLock)
	qboolean			slotPathed[SA_MAX_SLOTS];	// the slot's last simulation included pathing (dataLock)
	saPathInfo_t		pathInfo[SA_MAX_SLOTS];		// arrival of each slot's paths, from its last simulation (dataLock)

	// s_pathingRender source: each slot's path as a point source (render side)
	int					pathRender;					// SA_PATHRENDER_*
	IPLBinauralEffect	pathVoices[SA_MAX_SLOTS];
	saPathVoice_t		pathVoice[SA_MAX_SLOTS];
	float				*pathL, *pathR;				// summed point-source output for the current block
	float				*pathTmp[3];				// filtered input, binaural left and right
	int					numProbes;				// for s_info (dataLock)
	int					bakeMs;
	qboolean			bakeFromCache;
	sndAtomic_t			baking;					// these three are shared with the bake: Snd_Atomic*
	sndAtomic_t			bakeCancelled;
	sndAtomic_t			bakeProgress;			// thousandths
	byte				*newCache;				// a fresh bake for the main thread to save (dataLock)
	int					newCacheSize;
	char				newCacheName[MAX_QPATH];
} sar;


static IPLVector3 SA_Position( const vec3_t v ) {
	// game: +x forward, +y left, +z up (units); Steam Audio: right-handed, +y up (metres)
	IPLVector3 r;
	r.x = v[0] / SA_UNITS_PER_METRE;
	r.y = v[2] / SA_UNITS_PER_METRE;
	r.z = -v[1] / SA_UNITS_PER_METRE;
	return r;
}


static IPLVector3 SA_Direction( const vec3_t v ) {
	IPLVector3 r;
	r.x = v[0];
	r.y = v[2];
	r.z = -v[1];
	return r;
}


static void IPLCALL SA_BakeProgress( IPLfloat32 progress, void *userData ) {
	(void)userData;
	Snd_AtomicSet( &sar.bakeProgress, (int)( progress * 1000.0f ) );
}


static unsigned int SA_ProbeChecksum( const spGeometry_t *geom ) {
	return Com_BlockChecksum( geom->probes, geom->numProbes * sizeof( vec3_t ) ) ^ (unsigned int)( geom->probeSpacing * 1000.0f );
}


/*
Loads the level's pathing probes from an earlier bake if it matches,
otherwise bakes them (which can take a while on a big level: reflections
pause meanwhile) and hands the result to the main thread to save. Worker
thread, with the new scene already in the simulator.
*/
static void SA_BuildPathing( spGeometry_t *geom ) {
	IPLProbeBatch batch = NULL;
	const int start = SA_TimeMs();
	qboolean fromCache = qfalse;
	int i;

	if ( sar.probes ) {
		Snd_Lock( &sar.dataLock );
		sar.pathReady = qfalse;
		sar.numProbes = 0;
		Snd_Unlock( &sar.dataLock );
		sa.SimulatorRemoveProbeBatch( sar.simulator, sar.probes );
		sa.SimulatorCommit( sar.simulator );
		sa.ProbeBatchRelease( &sar.probes );
	}
	if ( !sar.pathingAvailable || !geom || !geom->numProbes || !sar.scene )
		return;

	// an earlier bake of the same probes
	if ( geom->pathCache && geom->pathCacheSize > (int)sizeof( saPathHeader_t ) ) {
		saPathHeader_t h;
		Com_Memcpy( &h, geom->pathCache, sizeof( h ) );
		if ( h.magic == SA_PATH_MAGIC && h.version == SA_PATH_VERSION && h.numProbes == geom->numProbes
			&& h.numTris == geom->numTris && h.probeChecksum == SA_ProbeChecksum( geom )
			&& h.levelChecksum == geom->levelChecksum
			&& h.dataSize == geom->pathCacheSize - (int)sizeof( h ) ) {
			IPLSerializedObjectSettings so;
			IPLSerializedObject obj = NULL;
			so.data = geom->pathCache + sizeof( h );
			so.size = h.dataSize;
			if ( sa.SerializedObjectCreate( sa.context, &so, &obj ) == IPL_STATUS_SUCCESS ) {
				if ( sa.ProbeBatchLoad( sa.context, obj, &batch ) == IPL_STATUS_SUCCESS ) {
					sa.ProbeBatchCommit( batch );
					fromCache = qtrue;
				} else {
					batch = NULL;
				}
				sa.SerializedObjectRelease( &obj );
			}
		}
	}

	if ( !batch ) {
		IPLPathBakeParams bp;
		if ( sa.ProbeBatchCreate( sa.context, &batch ) != IPL_STATUS_SUCCESS )
			return;
		for ( i = 0; i < geom->numProbes; i++ ) {
			IPLSphere sphere;
			sphere.center = SA_Position( geom->probes[i] );
			sphere.radius = geom->probeSpacing / SA_UNITS_PER_METRE;
			sa.ProbeBatchAddProbe( batch, sphere );
		}
		sa.ProbeBatchCommit( batch );

		Com_Memset( &bp, 0, sizeof( bp ) );
		bp.scene = sar.scene;
		bp.probeBatch = batch;
		bp.identifier.type = IPL_BAKEDDATATYPE_PATHING;
		bp.identifier.variation = IPL_BAKEDDATAVARIATION_DYNAMIC;
		bp.numSamples = SA_PATH_SAMPLES;
		bp.radius = SA_PATH_RADIUS;
		bp.threshold = SA_PATH_THRESHOLD;
		bp.visRange = SA_PATH_VISRANGE;
		bp.pathRange = SA_PATH_RANGE;
		bp.numThreads = SA_PATH_THREADS;
		Snd_AtomicSet( &sar.bakeProgress, 0 );
		Snd_AtomicSet( &sar.bakeCancelled, 0 );
		Snd_AtomicSet( &sar.baking, 1 );
		sa.PathBakerBake( sa.context, &bp, SA_BakeProgress, NULL );
		Snd_AtomicSet( &sar.baking, 0 );
		if ( Snd_AtomicGet( &sar.bakeCancelled ) || Snd_AtomicGet( &sar.quit ) ) {
			sa.ProbeBatchRelease( &batch );
			return;
		}

		// hand it to the main thread to save
		{
			IPLSerializedObjectSettings so;
			IPLSerializedObject obj = NULL;
			Com_Memset( &so, 0, sizeof( so ) );
			if ( sa.SerializedObjectCreate( sa.context, &so, &obj ) == IPL_STATUS_SUCCESS ) {
				saPathHeader_t h;
				int size;
				byte *data;
				sa.ProbeBatchSave( batch, obj );
				size = (int)sa.SerializedObjectGetSize( obj );
				data = malloc( sizeof( h ) + size );
				h.magic = SA_PATH_MAGIC;
				h.version = SA_PATH_VERSION;
				h.numProbes = geom->numProbes;
				h.numTris = geom->numTris;
				h.probeChecksum = SA_ProbeChecksum( geom );
				h.dataSize = size;
				h.levelChecksum = geom->levelChecksum;
				Com_Memcpy( data, &h, sizeof( h ) );
				Com_Memcpy( data + sizeof( h ), sa.SerializedObjectGetData( obj ), size );
				sa.SerializedObjectRelease( &obj );
				Snd_Lock( &sar.dataLock );
				free( sar.newCache );
				sar.newCache = data;
				sar.newCacheSize = sizeof( h ) + size;
				Q_strncpyz( sar.newCacheName, geom->name, sizeof( sar.newCacheName ) );
				Snd_Unlock( &sar.dataLock );
			}
		}
	}

	sa.SimulatorAddProbeBatch( sar.simulator, batch );
	sa.SimulatorCommit( sar.simulator );
	sar.probes = batch;

	Snd_Lock( &sar.dataLock );
	sar.pathReady = qtrue;
	sar.numProbes = sa.ProbeBatchGetNumProbes( batch );
	sar.bakeMs = SA_TimeMs() - start;
	sar.bakeFromCache = fromCache;
	Snd_Unlock( &sar.dataLock );
}


/*
Builds a Steam Audio scene from level triangles and makes the simulator use
it. Simulation thread only (or the main thread in sync mode, under simLock).
*/
static float SA_EarlyDuration( void );

static void SA_BuildScene( spGeometry_t *geom ) {
	IPLSceneSettings ss;
	IPLStaticMeshSettings ms;
	IPLScene scene = NULL;
	IPLStaticMesh mesh = NULL;
	IPLVector3 *verts;
	IPLTriangle *tris;
	IPLMaterial materials[SP_NUM_MATERIALS];
	int i;

	if ( geom ) {
		Com_Memset( &ss, 0, sizeof( ss ) );
		ss.type = sar.embree ? IPL_SCENETYPE_EMBREE : IPL_SCENETYPE_DEFAULT;
		ss.embreeDevice = sar.embree;
		if ( sa.SceneCreate( sa.context, &ss, &scene ) == IPL_STATUS_SUCCESS ) {
			verts = malloc( geom->numVerts * sizeof( *verts ) );
			tris = malloc( geom->numTris * sizeof( *tris ) );
			for ( i = 0; i < geom->numVerts; i++ )
				verts[i] = SA_Position( geom->verts[i] );
			for ( i = 0; i < geom->numTris; i++ ) {
				tris[i].indices[0] = geom->tris[i][0];
				tris[i].indices[1] = geom->tris[i][1];
				tris[i].indices[2] = geom->tris[i][2];
			}
			// the engine's table (snd_geometry.c), in Steam Audio's struct
			for ( i = 0; i < SP_NUM_MATERIALS; i++ ) {
				int b;
				for ( b = 0; b < SND_BANDS; b++ ) {
					materials[i].absorption[b] = spg_acoustics[i].absorption[b];
					materials[i].transmission[b] = spg_acoustics[i].transmission[b];
				}
				materials[i].scattering = spg_acoustics[i].scattering;
			}

			Com_Memset( &ms, 0, sizeof( ms ) );
			ms.numVertices = geom->numVerts;
			ms.numTriangles = geom->numTris;
			ms.numMaterials = SP_NUM_MATERIALS;
			ms.vertices = verts;
			ms.triangles = tris;
			ms.materialIndices = geom->materials;
			ms.materials = materials;
			if ( sa.StaticMeshCreate( scene, &ms, &mesh ) == IPL_STATUS_SUCCESS ) {
				sa.StaticMeshAdd( mesh, scene );
				sa.SceneCommit( scene );
			} else {
				sa.SceneRelease( &scene );
				scene = NULL;
			}
			free( verts );
			free( tris );
		}
	}

	sa.SimulatorSetScene( sar.simulator, scene );
	sa.SimulatorCommit( sar.simulator );
	if ( sar.earlySimulator ) {
		sa.SimulatorSetScene( sar.earlySimulator, scene );
		sa.SimulatorCommit( sar.earlySimulator );
	}

	if ( sar.mesh )
		sa.StaticMeshRelease( &sar.mesh );
	if ( sar.scene )
		sa.SceneRelease( &sar.scene );
	sar.scene = scene;
	sar.mesh = mesh;

	Snd_Lock( &sar.dataLock );
	if ( scene ) {
		Q_strncpyz( sar.sceneName, geom->name, sizeof( sar.sceneName ) );
		sar.sceneTris = geom->numTris;
	} else {
		sar.sceneName[0] = '\0';
		sar.sceneTris = 0;
	}
	for ( i = 0; i < sar.numSlots; i++ ) {
		sar.slotDoneGen[i] = -1;	// old results are for another level
		sar.slotPathed[i] = qfalse;
	}
	Snd_Unlock( &sar.dataLock );

	SA_BuildPathing( scene ? geom : NULL );
	SP_FreeGeometry( geom );
}


/*
One simulation step: picks up a new level if there is one, then traces
reflections for every active slot. Caller holds simLock.
*/
static void SA_PathInfo( const IPLPathEffectParams *pp, saPathInfo_t *info ) {
	float c0, x, y, z, len;

	Com_Memset( info, 0, sizeof( *info ) );
	if ( !pp->shCoeffs )
		return;
	c0 = pp->shCoeffs[0];
	info->eq[0] = pp->eqCoeffs[0];
	info->eq[1] = pp->eqCoeffs[1];
	info->eq[2] = pp->eqCoeffs[2];
	info->valid = qtrue;
	if ( c0 <= 1e-9f ) {
		info->dir.z = -1.0f;	// no path: straight ahead, no direction
		return;
	}
	x = -pp->shCoeffs[1] / ( SA_SQRT3 * c0 );
	y = pp->shCoeffs[2] / ( SA_SQRT3 * c0 );
	z = -pp->shCoeffs[3] / ( SA_SQRT3 * c0 );
	len = sqrtf( x * x + y * y + z * z );
	info->gain = c0 / SA_SH_Y00;
	info->spread = MIN( len, 1.0f );
	if ( len > 1e-6f ) {
		info->dir.x = x / len;
		info->dir.y = y / len;
		info->dir.z = z / len;
	} else {
		info->dir.z = -1.0f;
	}
}


static void SA_SimulateStep( void ) {
	static saPathInfo_t pathInfo[SA_MAX_SLOTS];
	IPLSimulationSharedInputs shared;
	IPLSimulationInputs inputs;
	IPLCoordinateSpace3 listener;
	IPLVector3 origins[SA_MAX_SLOTS];
	qboolean active[SA_MAX_SLOTS];
	int gen[SA_MAX_SLOTS];
	spGeometry_t *geom = NULL;
	qboolean newGeom, pathing;
	IPLSimulationFlags flags;
	static IPLDeviationModel deviation;		// zero: Steam Audio's default (diffraction)
	int i, start, bounces;

	Snd_Lock( &sar.dataLock );
	newGeom = sar.geomPending;
	if ( newGeom ) {
		geom = sar.pendingGeom;
		sar.pendingGeom = NULL;
		sar.geomPending = qfalse;
	}
	Snd_Unlock( &sar.dataLock );

	if ( newGeom )
		SA_BuildScene( geom );
	if ( !sar.scene )
		return;

	Snd_Lock( &sar.dataLock );
	listener = sar.listener;
	bounces = sar.bounces;
	pathing = sar.pathReady && sar.pathingEnabled;
	for ( i = 0; i < sar.numSlots; i++ ) {
		origins[i] = sar.origins[i];
		active[i] = sar.slotActive[i];
		gen[i] = sar.slotGen[i];
	}
	Snd_Unlock( &sar.dataLock );

	start = SA_TimeMs();
	flags = IPL_SIMULATIONFLAGS_REFLECTIONS | ( pathing ? IPL_SIMULATIONFLAGS_PATHING : 0 );
	for ( i = 0; i < sar.numSlots; i++ ) {
		Com_Memset( &inputs, 0, sizeof( inputs ) );
		inputs.flags = active[i] ? flags : 0;
		inputs.source.origin = origins[i];
		inputs.source.right.x = 1.0f;
		inputs.source.up.y = 1.0f;
		inputs.source.ahead.z = -1.0f;
		inputs.distanceAttenuationModel.type = IPL_DISTANCEATTENUATIONTYPE_DEFAULT;
		inputs.airAbsorptionModel.type = IPL_AIRABSORPTIONTYPE_DEFAULT;
		inputs.reverbScale[0] = inputs.reverbScale[1] = inputs.reverbScale[2] = 1.0f;
		inputs.hybridReverbTransitionTime = SA_HYBRID_TRANSITION;
		inputs.hybridReverbOverlapPercent = 0.25f;
		if ( pathing ) {
			inputs.pathingProbes = sar.probes;
			inputs.visRadius = SA_PATH_RADIUS;
			inputs.visThreshold = SA_PATH_THRESHOLD;
			inputs.visRange = SA_PATH_VISRANGE;
			inputs.pathingOrder = SA_PATH_ORDER;
			inputs.deviationModel = &deviation;
		}
		sa.SourceSetInputs( sar.sources[i], flags, &inputs );
		if ( sar.earlySources[i] ) {
			inputs.flags = active[i] ? IPL_SIMULATIONFLAGS_REFLECTIONS : 0;
			sa.SourceSetInputs( sar.earlySources[i], IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs );
		}
	}

	Com_Memset( &shared, 0, sizeof( shared ) );
	shared.listener = listener;
	shared.numRays = sar.rays;
	shared.numBounces = bounces;
	shared.duration = sar.duration;
	shared.order = sar.simOrder;
	shared.irradianceMinDistance = 1.0f;
	sa.SimulatorSetSharedInputs( sar.simulator, flags, &shared );
	if ( sar.earlySimulator )
		Snd_Lock( &sar.irLock );		// both parts' responses go to the render together (sar.irLock)
	sa.SimulatorRunReflections( sar.simulator );
	if ( sar.earlySimulator ) {
		// the early part, on simulators of its own: separate rays, so its
		// orders 0 and 1 differ from the main response's as much as two
		// steps' responses do; SA_Reflect plays orders 0 and 1 from the
		// main one only
		shared.duration = SA_EarlyDuration();
		shared.order = sar.order;
		sa.SimulatorSetSharedInputs( sar.earlySimulator, IPL_SIMULATIONFLAGS_REFLECTIONS, &shared );
		sa.SimulatorRunReflections( sar.earlySimulator );
		Snd_Unlock( &sar.irLock );
	}
	if ( pathing ) {
		sa.SimulatorRunPathing( sar.simulator );
		for ( i = 0; i < sar.numSlots; i++ ) {
			IPLSimulationOutputs po;
			if ( !active[i] )
				continue;
			Com_Memset( &po, 0, sizeof( po ) );
			sa.SourceGetOutputs( sar.sources[i], IPL_SIMULATIONFLAGS_PATHING, &po );
			SA_PathInfo( &po.pathing, &pathInfo[i] );
		}
	}

	Snd_Lock( &sar.dataLock );
	for ( i = 0; i < sar.numSlots; i++ ) {
		if ( active[i] ) {
			sar.slotDoneGen[i] = gen[i];
			sar.slotPathed[i] = pathing;
			if ( pathing )
				sar.pathInfo[i] = pathInfo[i];
			else
				sar.pathInfo[i].valid = qfalse;
		}
	}
	sar.lastSimMs = SA_TimeMs() - start;
	Snd_Unlock( &sar.dataLock );
}


static void SA_Thread( void ) {
	while ( !Snd_AtomicGet( &sar.quit ) ) {
		const int start = SA_TimeMs();
		int elapsed, interval;
		Snd_Lock( &sar.simLock );
		if ( !sar.sync )
			SA_SimulateStep();
		Snd_Unlock( &sar.simLock );
		Snd_Lock( &sar.dataLock );
		interval = sar.intervalMs;
		Snd_Unlock( &sar.dataLock );
		elapsed = SA_TimeMs() - start;
		Snd_SleepMs( elapsed < interval ? interval - elapsed : 1 );
	}
}


/*
Steam Audio builds impulse responses from energy per direction, so a
diffuse late field ends up almost entirely in W and decodes to nearly the
same signal at both ears: a mono tail. Adding mutually decorrelated copies
of W (velvet noise filters) to X, Y and Z restores an isotropic field, and
the HRTF then decorrelates the ears the way a real room does.
*/
static void SA_InitDiffuse( void ) {
	unsigned int seed = 0x5eed1234u;
	int c, t;

	sar.wHistory = calloc( SA_DIFFUSE_LEN + sar.frame, sizeof( float ) );
	for ( c = 0; c < SA_LOW_CHANNELS - 1; c++ ) {
		double sum = 0.0;
		for ( t = 0; t < SA_DIFFUSE_TAPS; t++ ) {
			// one impulse at a random spot in each of SA_DIFFUSE_TAPS equal segments
			const int seg = SA_DIFFUSE_LEN / SA_DIFFUSE_TAPS;
			float g;
			seed = seed * 1664525u + 1013904223u;
			sar.diffusePos[c][t] = t * seg + (int)( ( seed >> 8 ) % seg );
			seed = seed * 1664525u + 1013904223u;
			g = ( seed & 0x80000000u ) ? -1.0f : 1.0f;
			g *= expf( -2.3f * t / SA_DIFFUSE_TAPS );		// fall by 20 dB
			sar.diffuseGain[c][t] = g;
			sum += g * g;
		}
		for ( t = 0; t < SA_DIFFUSE_TAPS; t++ )
			sar.diffuseGain[c][t] *= SA_DIFFUSE_GAIN / sqrt( sum );
	}
}


/*
================
SA_EngineMatrix

The matrix that turns Steam Audio's Ambisonics into the engine's
(snd_ambisonics.h). Measured with iplAmbisonicsEncodeEffect at orders 0 to
3: Steam Audio's channels are the engine's spherical harmonics divided by
sqrt(4 pi) (orthonormal against N3D), with no sign changes, in the frame
(forward, left, up) = (-z, -x, y) of Steam Audio's coordinates. The game's
direction q is (q0, q2, -q1) there (SA_Direction), so Steam Audio encodes q
as Y(G q) / sqrt(4 pi) with G q = (q1, -q0, q2). The engine's channels in
the game's world frame are then sqrt(4 pi) R(G^-1) times Steam Audio's,
where R(m) Y(d) = Y(m d) (AMB_Rotation).
================
*/
static void SA_EngineMatrix( float *m, int order ) {
	static const float ginv[3][3] = { { 0.0f, -1.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
	static ambRotator_t rot;
	const float scale = (float)sqrt( 4.0 * M_PI );
	const int channels = ( order + 1 ) * ( order + 1 );
	int i;
	AMB_InitRotator( &rot, order );
	AMB_Rotation( &rot, ginv, m );
	for ( i = 0; i < channels * channels; i++ )
		m[i] *= scale;
}


static void SA_Diffuse( void ) {
	const int n = sar.frame;
	float *h = sar.wHistory;
	int c, t, i;

	memmove( h, h + n, SA_DIFFUSE_LEN * sizeof( float ) );
	Com_Memcpy( h + SA_DIFFUSE_LEN, sar.amb[0], n * sizeof( float ) );
	if ( sar.earlyIrSize > 0 ) {
		// the whole response's W (see sar.busOrder)
		for ( i = 0; i < n; i++ )
			h[SA_DIFFUSE_LEN + i] += sar.ambEarly[0][i];
	}
	for ( c = 0; c < SA_LOW_CHANNELS - 1; c++ ) {
		float *out = sar.amb[c + 1];
		for ( t = 0; t < SA_DIFFUSE_TAPS; t++ ) {
			const float g = sar.diffuseGain[c][t];
			const float *src = h + SA_DIFFUSE_LEN - sar.diffusePos[c][t];
			for ( i = 0; i < n; i++ )
				out[i] += g * src[i];
		}
	}
}


// earlySimulator's response length in seconds; Steam Audio's are
// ceil( duration * rate ) samples
static float SA_EarlyDuration( void ) {
	return ( sar.earlyIrSize - 0.25f ) / sa.audio.samplingRate;
}


/*
================
SA_CreateReflectionEffects

A slot's reflection effects (see sar.effects): full, over the whole
response with fullChannels, and early, at sar.order over its first
earlyIrSize samples, when earlyIrSize is more than 0.
================
*/
static qboolean SA_CreateReflectionEffects( IPLReflectionEffect *full, int fullChannels,
	IPLReflectionEffect *early, int earlyIrSize ) {
	IPLReflectionEffectSettings res;

	Com_Memset( &res, 0, sizeof( res ) );
	res.type = sar.type;
	res.irSize = sar.irSize;
	res.numChannels = fullChannels;
	if ( sa.ReflectionCreate( sa.context, &sar.audio, &res, full ) != IPL_STATUS_SUCCESS )
		return qfalse;
	if ( earlyIrSize <= 0 )
		return qtrue;
	res.irSize = earlyIrSize;
	res.numChannels = sar.channels;
	return sa.ReflectionCreate( sa.context, &sar.audio, &res, early ) == IPL_STATUS_SUCCESS;
}


/*
================
SA_Reflect

One block of mono through a slot's reflection effects (made by
SA_CreateReflectionEffects): full on fullResponse, its first fullChannels
channels over the whole response, added into acc; and, with early and
earlyResponse, early over the first earlyIrSize samples of earlyResponse,
at sar.order, added into earlyAcc, its orders 0 and 1 taken from acc. With
the same response in both, acc + earlyAcc is order 3 up to earlyIrSize and
order 1 after, and acc alone the order-1 part after earlyIrSize. Steam
Audio lets an effect use fewer channels and samples of a response than
were simulated (IPLReflectionEffectParams).
================
*/
static IPLAudioEffectState SA_Reflect( IPLReflectionEffect full, int fullChannels, IPLReflectionEffect early,
	int earlyIrSize, const IPLReflectionEffectParams *fullResponse, const IPLReflectionEffectParams *earlyResponse,
	const float *mono, float **acc, float **earlyAcc ) {
	IPLReflectionEffectParams params = *fullResponse;
	IPLAudioBuffer in, amb;
	float *inData[1];
	IPLAudioEffectState state, s;
	const int n = sar.frame;
	int c, i;

	inData[0] = (float *)mono;
	in.numChannels = 1;
	in.numSamples = n;
	in.data = inData;
	amb.numSamples = n;
	amb.data = sar.ambTmp;

	params.numChannels = amb.numChannels = fullChannels;
	params.irSize = sar.irSize;
	state = sa.ReflectionApply( full, &params, &in, &amb, NULL );
	for ( c = 0; c < fullChannels; c++ )
		for ( i = 0; i < n; i++ )
			acc[c][i] += sar.ambTmp[c][i];
	if ( !early || !earlyResponse || earlyIrSize <= 0 || sar.imageSources == SPH_IMAGES_KEEP )
		return state;

	params = *earlyResponse;
	// with the image sources, only the orders taken out of acc (Steam Audio's
	// effect convolves the channels it is asked for)
	params.numChannels = amb.numChannels = sar.imageSources ? SA_LOW_CHANNELS : sar.channels;
	params.irSize = earlyIrSize;
	if ( sar.imageSources == SPH_IMAGES_CUT && sar.cutShift > 0 ) {
		// the lane plays the response cutShift late (#14): cut it that much
		// sooner, in whole blocks, so the rest still starts at the early time
		params.irSize = ( earlyIrSize - sar.cutShift ) / n * n;
		if ( params.irSize <= 0 )
			return state;
	}
	s = sa.ReflectionApply( early, &params, &in, &amb, NULL );
	if ( s == IPL_AUDIOEFFECTSTATE_TAILREMAINING )
		state = s;
	for ( c = 0; c < params.numChannels; c++ ) {
		for ( i = 0; i < n; i++ ) {
			if ( !sar.imageSources )
				earlyAcc[c][i] += sar.ambTmp[c][i];
			if ( c < SA_LOW_CHANNELS )
				acc[c][i] -= sar.ambTmp[c][i];
		}
	}
	return state;
}


/*
================
SPH_ReflectionsSetImageSources

With the image sources (#16) playing the early reflections, Steam Audio
plays, for SPH_IMAGES_CUT, only the response after s_reflectionEarlyTime:
B - C of #12, the order-1 response less its first earlyIrSize samples; for
SPH_IMAGES_KEEP, the whole order-1 response B, and not its order-3 early
part. Takes effect at the next block; needs an early part
(SPH_ReflectionsEarlyOrder above 0). Render side.
================
*/
void SPH_ReflectionsSetImageSources( int mode ) {
	sar.imageSources = sar.earlyIrSize > 0 ? mode : SPH_IMAGES_OFF;
}


/*
================
SPH_ReflectionsInit

Needs SPH_Init to have succeeded. Bounces and the simulation interval are
set separately with SPH_ReflectionsSetLive and can change at any time.
================
*/
qboolean SPH_ReflectionsInit( const sphReflSettings_t *settings ) {
	IPLSimulationSettings sim;
	IPLSourceSettings src;
	IPLAmbisonicsDecodeEffectSettings ds;
	int i;

	SPH_ReflectionsShutdown();
	if ( !sa.hrtf )
		return qfalse;
	if ( !sa.SceneCreate || !sa.SceneRelease || !sa.SceneCommit || !sa.StaticMeshCreate || !sa.StaticMeshRelease
		|| !sa.StaticMeshAdd || !sa.SimulatorCreate || !sa.SimulatorRelease || !sa.SimulatorSetScene
		|| !sa.SimulatorSetSharedInputs || !sa.SimulatorCommit || !sa.SimulatorRunReflections || !sa.SourceCreate
		|| !sa.SourceRelease || !sa.SourceAdd || !sa.SourceSetInputs || !sa.SourceGetOutputs || !sa.ReflectionCreate
		|| !sa.ReflectionRelease || !sa.ReflectionReset || !sa.ReflectionApply || !sa.DecodeCreate
		|| !sa.DecodeRelease || !sa.DecodeApply ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: library is missing reflection functions, reflections disabled\n" );
		return qfalse;
	}

	sar.numSlots = MIN( settings->numSlots, SA_MAX_SLOTS );
	for ( i = 0; i < SA_MAX_SLOTS; i++ )
		sar.lastUse[i] = -1;
	// the lane's block, a whole number of render blocks (#14)
	sar.audio = sa.audio;
	sar.split = settings->frame >= sa.audio.frameSize && settings->frame % sa.audio.frameSize == 0;
	if ( sar.split )
		sar.audio.frameSize = settings->frame;
	sar.frame = sar.audio.frameSize;
	sar.duration = settings->duration;
	sar.irSize = (int)( sar.duration * sa.audio.samplingRate );
	sar.order = settings->order == 3 ? 3 : 1;
	if ( sar.order > 1 && !settings->convolution ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: order-%i reflections need s_reflectionType convolution, using order 1\n", sar.order );
		sar.order = 1;
	}
	sar.earlyIrSize = 0;
	sar.fullChannels = SA_LOW_CHANNELS;
	if ( sar.order > 1 ) {
		// the effects work in whole blocks: the early time is rounded up to one
		const int frame = sar.frame;
		const int early = ( (int)ceilf( settings->earlyTime * sa.audio.samplingRate ) + frame - 1 ) / frame * frame;
		if ( early >= sar.irSize ) {
			sar.fullChannels = ( sar.order + 1 ) * ( sar.order + 1 );	// order 3 throughout
		} else if ( early > 0 ) {
			sar.earlyIrSize = early;
		} else {
			Com_Printf( "Steam Audio: s_reflectionEarlyTime is 0, so the reflections are at order 1\n" );
			sar.order = 1;
		}
	}
	sar.channels = ( sar.order + 1 ) * ( sar.order + 1 );
	sar.convolution = settings->convolution;
	sar.type = settings->convolution ? IPL_REFLECTIONEFFECTTYPE_CONVOLUTION : IPL_REFLECTIONEFFECTTYPE_HYBRID;
	sar.rays = settings->rays;
	if ( settings->embree && sa.EmbreeCreate && sa.EmbreeRelease
		&& sa.EmbreeCreate( sa.context, NULL, &sar.embree ) != IPL_STATUS_SUCCESS ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: Embree unavailable, using the built-in ray tracer\n" );
		sar.embree = NULL;
	}
	sar.bounces = 4;
	sar.intervalMs = 100;
	sar.pathingAvailable = sa.ProbeBatchCreate && sa.ProbeBatchRelease && sa.ProbeBatchAddProbe && sa.ProbeBatchCommit
		&& sa.ProbeBatchSave && sa.ProbeBatchLoad && sa.ProbeBatchGetNumProbes && sa.SerializedObjectCreate
		&& sa.SerializedObjectRelease && sa.SerializedObjectGetSize && sa.SerializedObjectGetData && sa.PathBakerBake
		&& sa.PathBakerCancelBake && sa.SimulatorAddProbeBatch && sa.SimulatorRemoveProbeBatch && sa.SimulatorRunPathing
		&& sa.PathEffectCreate && sa.PathEffectRelease && sa.PathEffectReset && sa.PathEffectApply;
	sar.pathingEnabled = sar.pathingAvailable;

	Com_Memset( &sim, 0, sizeof( sim ) );
	sim.flags = IPL_SIMULATIONFLAGS_REFLECTIONS | ( sar.pathingAvailable ? IPL_SIMULATIONFLAGS_PATHING : 0 );
	sim.numVisSamples = SA_PATH_SAMPLES;
	sim.sceneType = sar.embree ? IPL_SCENETYPE_EMBREE : IPL_SCENETYPE_DEFAULT;
	sim.reflectionType = sar.type;
	sim.maxNumRays = sar.rays;
	sim.numDiffuseSamples = SA_DIFFUSE_SAMPLES;
	sim.maxDuration = sar.duration;
	sim.maxOrder = sar.simOrder = sar.earlyIrSize > 0 ? 1 : sar.order;
	sim.maxNumSources = sar.numSlots;
	sim.numThreads = SA_SIM_THREADS;
	sim.rayBatchSize = 1;
	sim.samplingRate = sa.audio.samplingRate;
	sim.frameSize = sar.frame;
	if ( sar.earlyIrSize > 0 ) {
		IPLSimulationSettings es = sim;
		es.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
		es.maxOrder = sar.order;
		es.maxDuration = SA_EarlyDuration();
		if ( sa.SimulatorCreate( sa.context, &es, &sar.earlySimulator ) != IPL_STATUS_SUCCESS ) {
			Com_Printf( S_COLOR_YELLOW "Steam Audio: no order-%i reflection simulator, using order 1\n", sar.order );
			sar.earlySimulator = NULL;
			sar.order = 1;
			sar.channels = SA_LOW_CHANNELS;
			sar.earlyIrSize = 0;
		}
	}
	if ( sar.simOrder > 1 && sa.SimulatorCreate( sa.context, &sim, &sar.simulator ) != IPL_STATUS_SUCCESS ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: no order-%i reflection simulator, using order 1\n", sar.order );
		sar.simulator = NULL;
		sar.order = sar.simOrder = 1;
		sar.channels = sar.fullChannels = SA_LOW_CHANNELS;
		sim.maxOrder = 1;
	}
	if ( !sar.simulator && sa.SimulatorCreate( sa.context, &sim, &sar.simulator ) != IPL_STATUS_SUCCESS ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create the reflection simulator\n" );
		sar.simulator = NULL;
		SPH_ReflectionsShutdown();
		return qfalse;
	}

	for ( i = 0; i < sar.numSlots; i++ ) {
		src.flags = sim.flags;
		if ( sa.SourceCreate( sar.simulator, &src, &sar.sources[i] ) != IPL_STATUS_SUCCESS
			|| !SA_CreateReflectionEffects( &sar.effects[i], sar.fullChannels, &sar.early[i], sar.earlyIrSize ) ) {
			Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create reflection sources\n" );
			SPH_ReflectionsShutdown();
			return qfalse;
		}
		if ( sar.pathingAvailable ) {
			IPLPathEffectSettings ps;
			Com_Memset( &ps, 0, sizeof( ps ) );
			ps.maxOrder = SA_PATH_ORDER;
			ps.spatialize = IPL_FALSE;		// mixed with the reflections and decoded once
			if ( sa.PathEffectCreate( sa.context, &sa.audio, &ps, &sar.pathEffects[i] ) != IPL_STATUS_SUCCESS ) {
				Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create path effects, pathing disabled\n" );
				sar.pathingAvailable = sar.pathingEnabled = qfalse;
			}
			sar.pathVoices[i] = (IPLBinauralEffect)SA_CreateVoice( NULL );	// NULL without an HRTF: ambisonic only
			PTH_InitSplit( &sar.pathVoice[i].split, sa.audio.samplingRate );
		}
		sa.SourceAdd( sar.sources[i], sar.simulator );
		if ( sar.earlyIrSize > 0 ) {
			IPLSourceSettings es = src;
			es.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
			if ( sa.SourceCreate( sar.earlySimulator, &es, &sar.earlySources[i] ) != IPL_STATUS_SUCCESS ) {
				Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create the reflection sources\n" );
				SPH_ReflectionsShutdown();
				return qfalse;
			}
			sa.SourceAdd( sar.earlySources[i], sar.earlySimulator );
		}
		sar.slotDoneGen[i] = -1;
	}
	sa.SimulatorCommit( sar.simulator );
	if ( sar.earlySimulator )
		sa.SimulatorCommit( sar.earlySimulator );
	if ( sar.earlyIrSize > 0 ) {
		// never added to their simulators (sar.irLock)
		IPLSimulationOutputs out;
		IPLSourceSettings hs = src;
		hs.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
		if ( sa.SourceCreate( sar.simulator, &hs, &sar.holdSource ) != IPL_STATUS_SUCCESS
			|| sa.SourceCreate( sar.earlySimulator, &hs, &sar.holdEarlySource ) != IPL_STATUS_SUCCESS ) {
			Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create the reflection sources\n" );
			SPH_ReflectionsShutdown();
			return qfalse;
		}
		Com_Memset( &out, 0, sizeof( out ) );
		sa.SourceGetOutputs( sar.holdSource, IPL_SIMULATIONFLAGS_REFLECTIONS, &out );
		sar.holdIR = out.reflections.ir;
		Com_Memset( &out, 0, sizeof( out ) );
		sa.SourceGetOutputs( sar.holdEarlySource, IPL_SIMULATIONFLAGS_REFLECTIONS, &out );
		sar.holdEarlyIR = out.reflections.ir;
		if ( !sar.holdIR || !sar.holdEarlyIR ) {
			Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create the reflection sources\n" );
			SPH_ReflectionsShutdown();
			return qfalse;
		}
	}

	sar.busChannels = sar.fullChannels;
	sar.busOrder = sar.fullChannels > SA_LOW_CHANNELS ? sar.order : 1;
	Com_Memset( &ds, 0, sizeof( ds ) );
	ds.speakerLayout.type = IPL_SPEAKERLAYOUTTYPE_STEREO;
	ds.hrtf = sa.hrtf;
	ds.maxOrder = sar.order;
	if ( sar.earlyIrSize > 0 && sa.DecodeCreate( sa.context, &sar.audio, &ds, &sar.earlyDecode ) != IPL_STATUS_SUCCESS ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create the Ambisonics decoder\n" );
		sar.earlyDecode = NULL;
		SPH_ReflectionsShutdown();
		return qfalse;
	}
	ds.maxOrder = sar.busOrder;
	if ( sa.DecodeCreate( sa.context, &sar.audio, &ds, &sar.decode ) != IPL_STATUS_SUCCESS ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create the Ambisonics decoder\n" );
		sar.decode = NULL;
		SPH_ReflectionsShutdown();
		return qfalse;
	}
	ds.maxOrder = 1;
	if ( sar.split && sa.DecodeCreate( sa.context, &sa.audio, &ds, &sar.pathDecode ) != IPL_STATUS_SUCCESS ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't create the Ambisonics decoder\n" );
		sar.pathDecode = NULL;
		SPH_ReflectionsShutdown();
		return qfalse;
	}

	SA_EngineMatrix( sar.toEngine, sar.busOrder );
	SA_EngineMatrix( sar.toEngineEarly, sar.order );
	SA_EngineMatrix( sar.toEngineLow, 1 );
	for ( i = 0; i < sar.channels; i++ ) {
		sar.amb[i] = calloc( sar.frame, sizeof( float ) );
		sar.ambTmp[i] = calloc( sar.frame, sizeof( float ) );
		if ( sar.earlyIrSize > 0 )
			sar.ambEarly[i] = calloc( sar.frame, sizeof( float ) );
	}
	sar.earlyL = calloc( sar.frame, sizeof( float ) );
	sar.earlyR = calloc( sar.frame, sizeof( float ) );
	for ( i = 0; i < SA_LOW_CHANNELS; i++ ) {
		sar.pathAmb[i] = calloc( sa.audio.frameSize, sizeof( float ) );
		sar.pathAmbTmp[i] = calloc( sa.audio.frameSize, sizeof( float ) );
	}
	sar.pathL = calloc( sa.audio.frameSize, sizeof( float ) );
	sar.pathR = calloc( sa.audio.frameSize, sizeof( float ) );
	for ( i = 0; i < 3; i++ )
		sar.pathTmp[i] = calloc( sa.audio.frameSize, sizeof( float ) );
	sar.silence = calloc( sar.frame, sizeof( float ) );		// no shorter than the render block
	SA_InitDiffuse();
	sar.listener.right.x = sar.listenerSpace.right.x = 1.0f;
	sar.listener.up.y = sar.listenerSpace.up.y = 1.0f;
	sar.listener.ahead.z = sar.listenerSpace.ahead.z = -1.0f;
	sar.pathListener = sar.listenerSpace;

	Snd_MutexInit( &sar.simLock );
	Snd_MutexInit( &sar.dataLock );
	Snd_MutexInit( &sar.irLock );
	Snd_AtomicSet( &sar.quit, 0 );
	sar.threadRunning = Snd_ThreadStart( &sar.thread, SA_Thread );
	if ( !sar.threadRunning ) {
		Com_Printf( S_COLOR_YELLOW "Steam Audio: couldn't start the reflection thread\n" );
		Snd_MutexDestroy( &sar.simLock );
		Snd_MutexDestroy( &sar.dataLock );
		Snd_MutexDestroy( &sar.irLock );
		SPH_ReflectionsShutdown();
		return qfalse;
	}

	sar.active = qtrue;
	Com_Printf( "Steam Audio reflections: %s, %i sound positions, %.1f s, %s, %i rays, %s ray tracer%s, %i-sample blocks%s\n",
		sar.convolution ? "convolution" : "hybrid", sar.numSlots, sar.duration,
		sar.earlyIrSize > 0 ? va( "order %i for the first %.3f s (s_reflectionEarlyTime rounded up to the %i-sample block), then order 1",
			sar.order, (float)sar.earlyIrSize / sa.audio.samplingRate, sar.frame ) : va( "order %i", sar.order ),
		sar.rays, sar.embree ? "Embree" : "built-in", sar.pathingAvailable ? ", pathing" : "",
		sar.frame, sar.split ? " in a lane of their own" : "" );
	return qtrue;
}


void SPH_ReflectionsShutdown( void ) {
	int i;

	if ( sar.threadRunning ) {
		Snd_AtomicSet( &sar.quit, 1 );
		if ( Snd_AtomicGet( &sar.baking ) )
			sa.PathBakerCancelBake( sa.context );
		Snd_ThreadJoin( &sar.thread );
		sar.threadRunning = qfalse;
		Snd_MutexDestroy( &sar.simLock );
		Snd_MutexDestroy( &sar.dataLock );
		Snd_MutexDestroy( &sar.irLock );
	}

	if ( sar.pendingGeom )
		SP_FreeGeometry( sar.pendingGeom );
	if ( sar.probes )
		sa.ProbeBatchRelease( &sar.probes );
	free( sar.newCache );
	for ( i = 0; i < SA_MAX_SLOTS; i++ ) {
		if ( sar.pathEffects[i] )
			sa.PathEffectRelease( &sar.pathEffects[i] );
		if ( sar.pathVoices[i] )
			sa.BinauralRelease( &sar.pathVoices[i] );
		if ( sar.effects[i] )
			sa.ReflectionRelease( &sar.effects[i] );
		if ( sar.early[i] )
			sa.ReflectionRelease( &sar.early[i] );
		if ( sar.earlySources[i] )
			sa.SourceRelease( &sar.earlySources[i] );
	}
	if ( sar.holdSource )
		sa.SourceRelease( &sar.holdSource );
	if ( sar.holdEarlySource )
		sa.SourceRelease( &sar.holdEarlySource );
	for ( i = 0; i < SA_MAX_SLOTS; i++ ) {
		if ( sar.sources[i] )
			sa.SourceRelease( &sar.sources[i] );
	}
	if ( sar.decode )
		sa.DecodeRelease( &sar.decode );
	if ( sar.earlyDecode )
		sa.DecodeRelease( &sar.earlyDecode );
	if ( sar.pathDecode )
		sa.DecodeRelease( &sar.pathDecode );
	if ( sar.simulator )
		sa.SimulatorRelease( &sar.simulator );
	if ( sar.earlySimulator )
		sa.SimulatorRelease( &sar.earlySimulator );
	if ( sar.mesh )
		sa.StaticMeshRelease( &sar.mesh );
	if ( sar.scene )
		sa.SceneRelease( &sar.scene );
	if ( sar.embree )
		sa.EmbreeRelease( &sar.embree );
	for ( i = 0; i < SA_MAX_CHANNELS; i++ ) {
		free( sar.amb[i] );
		free( sar.ambTmp[i] );
		free( sar.ambEarly[i] );
	}
	for ( i = 0; i < SA_LOW_CHANNELS; i++ ) {
		free( sar.pathAmb[i] );
		free( sar.pathAmbTmp[i] );
	}
	free( sar.pathL );
	free( sar.earlyL );
	free( sar.earlyR );
	free( sar.pathR );
	for ( i = 0; i < 3; i++ )
		free( sar.pathTmp[i] );
	free( sar.silence );
	free( sar.wHistory );
	Com_Memset( &sar, 0, sizeof( sar ) );
}


qboolean SPH_ReflectionsActive( void ) {
	return sar.active;
}


// render side: a block's output is done; publish the mixing cost for s_info
static void SA_MixDone( double start ) {
	sar.mixSeconds += SA_TimeSec() - start;
	sar.mixBlocks++;
	Snd_AtomicSet( &sar.pubMixUs, (int)(unsigned int)(long long)( sar.mixSeconds * 1e6 ) );
	Snd_AtomicSet( &sar.pubMixBlocks, (int)sar.mixBlocks );
	Snd_AtomicSet( &sar.pubMixSlots, (int)sar.mixSlots );
}


const char *SPH_ReflectionsDescribe( void ) {
	if ( !sar.active )
		return "off";
	Snd_Lock( &sar.dataLock );
	if ( sar.sceneName[0] ) {
		const unsigned int mixUs = (unsigned int)Snd_AtomicGet( &sar.pubMixUs );
		const unsigned int mixBlocks = (unsigned int)Snd_AtomicGet( &sar.pubMixBlocks );
		const unsigned int mixSlots = (unsigned int)Snd_AtomicGet( &sar.pubMixSlots );
		const unsigned int blocks = mixBlocks - sar.seenMixBlocks;
		const double audio = blocks ? (double)blocks * sar.frame / sa.audio.samplingRate : 0.0;
		char pathing[128];
		if ( !sar.pathingAvailable )
			Q_strncpyz( pathing, "pathing unavailable", sizeof( pathing ) );
		else if ( !sar.pathingEnabled )
			Q_strncpyz( pathing, "pathing off", sizeof( pathing ) );
		else if ( Snd_AtomicGet( &sar.baking ) )
			Com_sprintf( pathing, sizeof( pathing ), "pathing: baking, %.0f%%", Snd_AtomicGet( &sar.bakeProgress ) * 0.1f );
		else if ( sar.pathReady )
			Com_sprintf( pathing, sizeof( pathing ), "pathing: %i probes, %s in %.1f s", sar.numProbes,
				sar.bakeFromCache ? "loaded" : "baked", sar.bakeMs / 1000.0f );
		else
			Q_strncpyz( pathing, "pathing: no probes", sizeof( pathing ) );
		Com_sprintf( sar.desc, sizeof( sar.desc ), "%s%s, %i rays, %i bounces every %i ms; %s, %i triangles, last simulation %i ms, mixing %.1f%% of a core (%.1f positions); %s",
			sar.convolution ? "convolution" : "hybrid", sar.embree ? " (Embree)" : "", sar.rays, sar.bounces, sar.intervalMs,
			sar.sceneName, sar.sceneTris, sar.lastSimMs, audio > 0.0 ? 100.0 * ( mixUs - sar.seenMixUs ) * 1e-6 / audio : 0.0,
			blocks ? (double)( mixSlots - sar.seenMixSlots ) / blocks : 0.0, pathing );
		if ( Snd_AtomicGet( &sar.lockMisses ) )
			Q_strcat( sar.desc, sizeof( sar.desc ), va( "; the callback found the simulation's lock held %i times", Snd_AtomicGet( &sar.lockMisses ) ) );
		sar.seenMixUs = mixUs;
		sar.seenMixBlocks = mixBlocks;
		sar.seenMixSlots = mixSlots;
	}
	else
		Q_strncpyz( sar.desc, "no level loaded", sizeof( sar.desc ) );
	Snd_Unlock( &sar.dataLock );
	return sar.desc;
}


// the data lock from the render side: with pull rendering only if it is free
static qboolean SA_RenderLock( void ) {
	if ( !sar.realtime ) {
		Snd_Lock( &sar.dataLock );
		return qtrue;
	}
	if ( Snd_TryLock( &sar.dataLock ) )
		return qtrue;
	Snd_AtomicSet( &sar.lockMisses, Snd_AtomicGet( &sar.lockMisses ) + 1 );
	return qfalse;
}


void SPH_SetRealtime( qboolean realtime ) {
	sar.realtime = realtime;
}


void SPH_ReflectionsSetLive( int bounces, int intervalMs ) {
	if ( !sar.active )
		return;
	if ( !SA_RenderLock() )
		return;		// set again with the next block
	sar.bounces = bounces;
	sar.intervalMs = intervalMs;
	Snd_Unlock( &sar.dataLock );
}


qboolean SPH_PathingReady( void ) {
	qboolean ready;
	if ( !sar.active )
		return qfalse;
	Snd_Lock( &sar.dataLock );
	ready = sar.pathReady && sar.pathingEnabled;
	Snd_Unlock( &sar.dataLock );
	return ready;
}


void SPH_PathingSetEnabled( qboolean enabled ) {
	if ( !sar.active )
		return;
	Snd_Lock( &sar.dataLock );
	sar.pathingEnabled = enabled && sar.pathingAvailable;
	Snd_Unlock( &sar.dataLock );
}


/*
How paths are rendered: SA_PATHRENDER_SOURCE (each slot's path as a point
source through an HRTF voice; needs the HRTF) or SA_PATHRENDER_AMBISONIC
(order 1, decoded with the reflections). Render side.
*/
void SPH_PathingSetRender( int mode ) {
	sar.pathRender = ( mode == SA_PATHRENDER_SOURCE && sa.hrtf ) ? SA_PATHRENDER_SOURCE : SA_PATHRENDER_AMBISONIC;
}


/*
Where a slot's paths arrive from, as of its last simulation: dir in the
listener's frame (forward, left, up), the spread r (1 = one direction), the
summed path gain and (if eq is not NULL) the three band gains. Returns qfalse when the slot has no pathing result.
*/
qboolean SPH_PathingArrival( int slot, vec3_t dir, float *spread, float *gain, float *eq ) {
	saPathInfo_t info;
	IPLCoordinateSpace3 ls;

	if ( !sar.active || slot < 0 || slot >= sar.numSlots )
		return qfalse;
	Snd_Lock( &sar.dataLock );
	info = sar.pathInfo[slot];
	Snd_Unlock( &sar.dataLock );
	if ( !info.valid )
		return qfalse;
	ls = sar.pathListener;
	dir[0] = info.dir.x * ls.ahead.x + info.dir.y * ls.ahead.y + info.dir.z * ls.ahead.z;
	dir[1] = -( info.dir.x * ls.right.x + info.dir.y * ls.right.y + info.dir.z * ls.right.z );
	dir[2] = info.dir.x * ls.up.x + info.dir.y * ls.up.y + info.dir.z * ls.up.z;
	*spread = info.spread;
	*gain = info.gain;
	if ( eq ) {
		eq[0] = info.eq[0];
		eq[1] = info.eq[1];
		eq[2] = info.eq[2];
	}
	return qtrue;
}


/*
A bake finished since the last call: returns it (the caller saves and frees
it) and the level it is for. Main thread.
*/
qboolean SPH_PathingTakeCache( char *name, int nameSize, byte **data, int *size ) {
	qboolean got = qfalse;
	if ( !sar.active )
		return qfalse;
	Snd_Lock( &sar.dataLock );
	if ( sar.newCache ) {
		Q_strncpyz( name, sar.newCacheName, nameSize );
		*data = sar.newCache;
		*size = sar.newCacheSize;
		sar.newCache = NULL;
		got = qtrue;
	}
	Snd_Unlock( &sar.dataLock );
	return got;
}


void SPH_ReflectionsSetGeometry( spGeometry_t *geom ) {
	if ( !sar.active ) {
		SP_FreeGeometry( geom );
		return;
	}
	Snd_Lock( &sar.dataLock );
	if ( sar.pendingGeom )
		SP_FreeGeometry( sar.pendingGeom );
	sar.pendingGeom = geom;
	sar.geomPending = qtrue;
	Snd_Unlock( &sar.dataLock );
	if ( Snd_AtomicGet( &sar.baking ) ) {
		// the level changed: the bake under way is for the old one
		Snd_AtomicSet( &sar.bakeCancelled, 1 );
		sa.PathBakerCancelBake( sa.context );
	}
}


/*
In sync mode the worker stays idle and the main thread runs every
simulation step with SPH_ReflectionsSimulate, so output is repeatable.
*/
void SPH_ReflectionsSetSync( qboolean sync ) {
	if ( !sar.active || sar.sync == sync )
		return;
	Snd_Lock( &sar.simLock );		// waits for a running step to finish
	sar.sync = sync;
	Snd_Unlock( &sar.simLock );
}


void SPH_ReflectionsSimulate( void ) {
	int i;
	if ( !sar.active || !sar.sync )
		return;
	// the render side is idle on this thread (capture, the test commands):
	// the slots it reset since its last update are simulated afresh
	Snd_Lock( &sar.dataLock );
	for ( i = 0; i < sar.numSlots; i++ )
		sar.slotGen[i] = sar.slotGenRender[i];
	Snd_Unlock( &sar.dataLock );
	Snd_Lock( &sar.simLock );
	SA_SimulateStep();
	Snd_Unlock( &sar.simLock );
}


void SPH_ReflectionsUpdate( const vec3_t listener, vec3_t axis[3], const vec3_t *origins, const qboolean *active ) {
	IPLCoordinateSpace3 space;
	vec3_t right;
	int i;

	if ( !sar.active )
		return;

	VectorNegate( axis[1], right );
	space.origin = SA_Position( listener );
	space.right = SA_Direction( right );
	space.up = SA_Direction( axis[2] );
	space.ahead = SA_Direction( axis[0] );
	sar.listenerSpace = space;
	if ( !sar.split )
		sar.pathListener = space;

	if ( !SA_RenderLock() )
		return;		// handed over with the next block
	sar.listener = space;
	for ( i = 0; i < sar.numSlots; i++ ) {
		sar.slotActive[i] = active[i];
		sar.slotGen[i] = sar.slotGenRender[i];
		if ( active[i] )
			sar.origins[i] = SA_Position( origins[i] );
	}
	Snd_Unlock( &sar.dataLock );
}


/*
A slot's new sound position: its paths and reflections start afresh. With
the lane (#14) the two halves run on their own sides: SPH_PathsReset on the
render side gives the slot's new generation, which the lane hands to
SPH_ReflectionsResetEffects. Without it, or with the lane stopped (the test
commands), SPH_ReflectionsReset does both.
*/
int SPH_PathsReset( int slot ) {
	if ( !sar.active || slot < 0 || slot >= sar.numSlots )
		return 0;
	if ( sar.pathEffects[slot] )
		sa.PathEffectReset( sar.pathEffects[slot] );
	if ( sar.pathVoices[slot] )
		sa.BinauralReset( sar.pathVoices[slot] );
	Com_Memset( &sar.pathVoice[slot], 0, sizeof( sar.pathVoice[slot] ) );
	PTH_InitSplit( &sar.pathVoice[slot].split, sa.audio.samplingRate );
	return ++sar.pathGen[slot];
}


void SPH_ReflectionsResetEffects( int slot, int gen ) {
	if ( !sar.active || slot < 0 || slot >= sar.numSlots )
		return;
	sa.ReflectionReset( sar.effects[slot] );
	if ( sar.early[slot] )
		sa.ReflectionReset( sar.early[slot] );
	// the simulation hears of it with the next SPH_ReflectionsUpdate
	sar.slotGenRender[slot] = gen;
	sar.lastUse[slot] = -1;
}


void SPH_ReflectionsReset( int slot ) {
	if ( !sar.active || slot < 0 || slot >= sar.numSlots )
		return;
	SPH_ReflectionsResetEffects( slot, SPH_PathsReset( slot ) );
}


/*
================
SA_PathSource

Renders one block of a slot's path signal as a point source: Steam Audio's
three path bands (crossovers at 800 Hz and 8 kHz, complementary one-pole
pairs that sum back to the input) with the gains of eqCoeffs, times the
summed path gain and share, through the slot's HRTF voice at the arrival
direction in the listener's frame of this block. Gains glide across the
block. Adds to sar.pathL/R.
================
*/
static void SA_PathSource( int slot, const saPathInfo_t *info, const float *mono, const float *silence, float share ) {
	saPathVoice_t *pv = &sar.pathVoice[slot];
	const int n = sa.audio.frameSize;
	const IPLCoordinateSpace3 *ls = &sar.pathListener;
	IPLBinauralEffectParams params;
	IPLAudioBuffer in, out;
	float *inData[1], *outData[2], target[3], step[3], g[3];
	int i, b;

	pv->silentBlocks = mono ? 0 : pv->silentBlocks + 1;
	if ( !mono )
		mono = silence;
	for ( b = 0; b < 3; b++ ) {
		target[b] = info->eq[b] * info->gain * share * SA_PATH_SOURCE_GAIN;
		g[b] = pv->gain[b];
		step[b] = ( target[b] - g[b] ) / n;
	}
	for ( i = 0; i < n; i++ ) {
		float bands[PTH_BANDS];
		PTH_Split( &pv->split, mono[i], bands );
		for ( b = 0; b < 3; b++ )
			g[b] += step[b];
		sar.pathTmp[0][i] = g[0] * bands[0] + g[1] * bands[1] + g[2] * bands[2];
	}
	for ( b = 0; b < 3; b++ )
		pv->gain[b] = target[b];

	inData[0] = sar.pathTmp[0];
	outData[0] = sar.pathTmp[1];
	outData[1] = sar.pathTmp[2];
	in.numChannels = 1;
	in.numSamples = n;
	in.data = inData;
	out.numChannels = 2;
	out.numSamples = n;
	out.data = outData;
	// the direction in the listener's frame, Steam Audio's axes (+x right, +y up, -z ahead)
	Com_Memset( &params, 0, sizeof( params ) );
	params.direction.x = info->dir.x * ls->right.x + info->dir.y * ls->right.y + info->dir.z * ls->right.z;
	params.direction.y = info->dir.x * ls->up.x + info->dir.y * ls->up.y + info->dir.z * ls->up.z;
	params.direction.z = -( info->dir.x * ls->ahead.x + info->dir.y * ls->ahead.y + info->dir.z * ls->ahead.z );
	params.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
	params.spatialBlend = 1.0f;
	params.hrtf = sa.hrtf;
	sa.BinauralApply( sar.pathVoices[slot], &params, &in, &out );
	for ( i = 0; i < n; i++ ) {
		sar.pathL[i] += sar.pathTmp[1][i];
		sar.pathR[i] += sar.pathTmp[2][i];
	}
}


/*
================
SA_PathAmbisonic

Runs one block of a slot's path signal through its path effect at order 1,
in world space, into sar.pathAmb (decoded with the reflections).
================
*/
static IPLAudioEffectState SA_PathAmbisonic( int slot, const float *mono ) {
	IPLSimulationOutputs out;
	IPLPathEffectParams pp;
	IPLAudioBuffer in, amb;
	float *inData[1];
	IPLAudioEffectState state;
	int i, c;

	Com_Memset( &out, 0, sizeof( out ) );
	sa.SourceGetOutputs( sar.sources[slot], IPL_SIMULATIONFLAGS_PATHING, &out );
	pp = out.pathing;
	pp.order = SA_PATH_ORDER;
	pp.binaural = IPL_FALSE;
	pp.hrtf = sa.hrtf;
	pp.listener = sar.pathListener;
	pp.normalizeEQ = IPL_FALSE;
	inData[0] = (float *)mono;
	in.numChannels = 1;
	in.numSamples = sa.audio.frameSize;
	in.data = inData;
	amb.numChannels = SA_LOW_CHANNELS;
	amb.numSamples = sa.audio.frameSize;
	amb.data = sar.pathAmbTmp;
	state = sa.PathEffectApply( sar.pathEffects[slot], &pp, &in, &amb );
	for ( c = 0; c < SA_LOW_CHANNELS; c++ )
		for ( i = 0; i < sa.audio.frameSize; i++ )
			sar.pathAmb[c][i] += sar.pathAmbTmp[c][i];
	return state;
}


/*
================
SA_Choose

What a slot plays this block: with refl, whether it has reflections (use:
itself once its own position has been simulated, else -1: no borrowing,
#105); with paths, whether it has paths (pathed, info). When the simulation
holds the lock, the slot's last choice.
================
*/
static void SA_Choose( int slot, qboolean refl, qboolean paths, int *use, qboolean *pathed, saPathInfo_t *info ) {
	*use = -1;
	*pathed = qfalse;
	Com_Memset( info, 0, sizeof( *info ) );
	if ( !SA_RenderLock() ) {
		// the simulation is handing over results: this slot's last choice
		*use = sar.lastUse[slot];
		*pathed = sar.lastPathed[slot];
		*info = sar.lastInfo[slot];
		return;
	}
	if ( paths && sar.slotDoneGen[slot] == sar.pathGen[slot] ) {
		*pathed = sar.slotPathed[slot] && sar.pathingEnabled && sar.pathEffects[slot];
		*info = sar.pathInfo[slot];
	}
	if ( refl && sar.slotDoneGen[slot] == sar.slotGenRender[slot] )
		*use = slot;
	Snd_Unlock( &sar.dataLock );
	if ( refl )
		sar.lastUse[slot] = *use;
	if ( paths ) {
		sar.lastPathed[slot] = *pathed;
		sar.lastInfo[slot] = *info;
	}
}


// one block of a slot's paths (SPH_ReflectionsProcess, SPH_PathsProcess)
static IPLAudioEffectState SA_Paths( int slot, qboolean pathed, const saPathInfo_t *info, const float *pathMono ) {
	const float *silence = sar.silence;
	IPLAudioEffectState pathState = IPL_AUDIOEFFECTSTATE_TAILCOMPLETE;
	int i;

	if ( pathed && sar.pathRender == SA_PATHRENDER_SOURCE && sar.pathVoices[slot] && info->valid ) {
		// the directional part (r) as a point source, the rest (sqrt(1 - r^2))
		// at order 1, so paths from several sides stay diffuse; the two
		// shares keep the path's energy
		saPathVoice_t *pv = &sar.pathVoice[slot];
		const float ambShare = sqrtf( MAX( 0.0f, 1.0f - info->spread * info->spread ) );
		SA_PathSource( slot, info, pathMono, silence, info->spread );
		// the band filter and HRTF voice ring on for a few blocks after the input stops
		pathState = pv->silentBlocks > 2 ? IPL_AUDIOEFFECTSTATE_TAILCOMPLETE : IPL_AUDIOEFFECTSTATE_TAILREMAINING;
		if ( ambShare > 0.0f || pv->ambShare > 0.0f ) {
			const int n = sa.audio.frameSize;
			const float step = ( ambShare - pv->ambShare ) / n;
			float g = pv->ambShare;
			for ( i = 0; i < n; i++ ) {
				g += step;
				sar.pathTmp[0][i] = pathMono ? pathMono[i] * g : 0.0f;
			}
			if ( SA_PathAmbisonic( slot, sar.pathTmp[0] ) == IPL_AUDIOEFFECTSTATE_TAILREMAINING )
				pathState = IPL_AUDIOEFFECTSTATE_TAILREMAINING;
		}
		pv->ambShare = ambShare;
	} else if ( pathed ) {
		pathState = SA_PathAmbisonic( slot, pathMono ? pathMono : silence );
		sar.pathVoice[slot].ambShare = 1.0f;
	}
	if ( pathed )
		sar.pathQuiet = 0;
	return pathState;
}


/*
================
SPH_ReflectionsProcess

Runs one block of a slot's mono input (NULL = silence, to let the reverb
ring out) through its reflections into the shared Ambisonics mix, and
pathMono (the part of its sound blocked on the direct path) along the paths
around obstacles. Until the slot's position has been simulated it plays no
reflections: SPH_ReflectionsReset leaves its effect with no response, and it
doesn't borrow another slot's, as Steam Audio hands each new response to the
first effect that runs with it, so a borrower that ran first would take it
from its owner (#105). Returns qfalse once a silent slot has rung out; a slot
waiting for its first simulation is kept, so that the next sounds there join
it (SP_REFL_HOLD without input frees it). With the lane (#14), the
reflection side: blocks of the lane's, and no paths (pathMono NULL), which
the render side runs with SPH_PathsProcess.
================
*/
qboolean SPH_ReflectionsProcess( int slot, const float *mono, const float *pathMono ) {
	const float *silence = sar.silence;
	IPLSimulationOutputs out;
	IPLReflectionEffectParams params, earlyParams;
	IPLAudioEffectState state, pathState = IPL_AUDIOEFFECTSTATE_TAILCOMPLETE;
	qboolean silent, pathed = qfalse, irHeld = qfalse;
	saPathInfo_t info;
	double start;
	int use = -1;

	if ( !sar.active || slot < 0 || slot >= sar.numSlots )
		return qfalse;
	if ( sar.split )
		pathMono = NULL;
	silent = ( mono == NULL && pathMono == NULL );

	SA_Choose( slot, qtrue, !sar.split, &use, &pathed, &info );
	if ( use < 0 )
		return qtrue;		// not simulated yet: kept for the next sounds there, until SP_REFL_HOLD without input frees it
	start = SA_TimeSec();
	sar.mixSlots++;

	if ( !mono )
		mono = silence;

	Com_Memset( &out, 0, sizeof( out ) );
	sa.SourceGetOutputs( sar.sources[use], IPL_SIMULATIONFLAGS_REFLECTIONS, &out );
	params = out.reflections;
	params.type = sar.type;
	if ( sar.earlySources[use] ) {
		Com_Memset( &out, 0, sizeof( out ) );
		sa.SourceGetOutputs( sar.earlySources[use], IPL_SIMULATIONFLAGS_REFLECTIONS, &out );
		earlyParams = out.reflections;
		earlyParams.type = sar.type;
		// both parts' new responses on the same block (sar.irLock); never waits
		irHeld = Snd_TryLock( &sar.irLock );
		if ( !irHeld ) {
			params.ir = sar.holdIR;
			earlyParams.ir = sar.holdEarlyIR;
		}
	}
	state = SA_Reflect( sar.effects[slot], sar.fullChannels, sar.early[slot], sar.earlyIrSize,
		&params, sar.earlySources[use] ? &earlyParams : NULL, mono, sar.amb, sar.ambEarly );
	if ( irHeld )
		Snd_Unlock( &sar.irLock );

	if ( !sar.split )
		pathState = SA_Paths( slot, pathed, &info, pathMono );

	sar.mixSeconds += SA_TimeSec() - start;
	return !silent || state == IPL_AUDIOEFFECTSTATE_TAILREMAINING || pathState == IPL_AUDIOEFFECTSTATE_TAILREMAINING;
}


/*
================
SPH_PathsProcess

With the lane (#14): one render block of a slot's paths, on the render
side, as SPH_ReflectionsProcess runs them without it. pathMono NULL lets
them ring out. Returns qfalse once they have, or when the slot has none.
================
*/
qboolean SPH_PathsProcess( int slot, const float *pathMono ) {
	saPathInfo_t info;
	qboolean pathed;
	int use;

	if ( !sar.active || !sar.split || slot < 0 || slot >= sar.numSlots )
		return qfalse;
	SA_Choose( slot, qfalse, qtrue, &use, &pathed, &info );
	if ( !pathed )
		return qfalse;
	return SA_Paths( slot, pathed, &info, pathMono ) == IPL_AUDIOEFFECTSTATE_TAILREMAINING || pathMono != NULL;
}


// the paths' listener with the lane (#14), each render block; without it
// SPH_ReflectionsUpdate sets it
void SPH_PathsSetListener( vec3_t axis[3] ) {
	vec3_t right;
	if ( !sar.active )
		return;
	VectorNegate( axis[1], right );
	sar.pathListener.right = SA_Direction( right );
	sar.pathListener.up = SA_Direction( axis[2] );
	sar.pathListener.ahead = SA_Direction( axis[0] );
}


/*
================
SPH_PathsBus / SPH_PathsOutput

With the lane (#14), the render block's paths, which SPH_ReflectionsBus and
SPH_ReflectionsOutput leave out: Bus gives the ambisonic paths as the
engine's order 1 in the game's world frame (4 channels) and the point
sources binaural into pathL and pathR; Output decodes the ambisonic paths
with Steam Audio's decoder and adds the point sources, into outL and outR.
Both empty the paths for the next block. Bus returns qfalse, with nothing
written, when no path has played for long enough that a decoder has rung
out.
================
*/
#define SA_PATH_RING_BLOCKS		8		// blocks of render after the last path, for a decoder to ring out

qboolean SPH_PathsBus( float *const *bus, float *pathL, float *pathR ) {
	int c;
	if ( !sar.active || !sar.split || sar.pathQuiet > SA_PATH_RING_BLOCKS )
		return qfalse;
	sar.pathQuiet++;
	AMB_Rotate( SA_LOW_CHANNELS, sar.toEngineLow, sar.toEngineLow, (const float *const *)sar.pathAmb, bus, sa.audio.frameSize );
	for ( c = 0; c < SA_LOW_CHANNELS; c++ )
		Com_Memset( sar.pathAmb[c], 0, sa.audio.frameSize * sizeof( float ) );
	Com_Memcpy( pathL, sar.pathL, sa.audio.frameSize * sizeof( float ) );
	Com_Memcpy( pathR, sar.pathR, sa.audio.frameSize * sizeof( float ) );
	Com_Memset( sar.pathL, 0, sa.audio.frameSize * sizeof( float ) );
	Com_Memset( sar.pathR, 0, sa.audio.frameSize * sizeof( float ) );
	return qtrue;
}

void SPH_PathsOutput( float *outL, float *outR, qboolean binaural ) {
	IPLAmbisonicsDecodeEffectParams params;
	IPLAudioBuffer in, out;
	float *outData[2];
	int c, i;

	if ( !sar.active || !sar.split || !sar.pathDecode || sar.pathQuiet > SA_PATH_RING_BLOCKS )
		return;
	sar.pathQuiet++;
	outData[0] = sar.pathTmp[1];
	outData[1] = sar.pathTmp[2];
	in.numChannels = SA_LOW_CHANNELS;
	in.numSamples = sa.audio.frameSize;
	in.data = sar.pathAmb;
	out.numChannels = 2;
	out.numSamples = sa.audio.frameSize;
	out.data = outData;
	Com_Memset( &params, 0, sizeof( params ) );
	params.order = 1;
	params.hrtf = sa.hrtf;
	params.orientation = sar.pathListener;
	params.binaural = binaural ? IPL_TRUE : IPL_FALSE;
	sa.DecodeApply( sar.pathDecode, &params, &in, &out );
	for ( i = 0; i < sa.audio.frameSize; i++ ) {
		outL[i] += sar.pathTmp[1][i] + sar.pathL[i];
		outR[i] += sar.pathTmp[2][i] + sar.pathR[i];
	}
	for ( c = 0; c < SA_LOW_CHANNELS; c++ )
		Com_Memset( sar.pathAmb[c], 0, sa.audio.frameSize * sizeof( float ) );
	Com_Memset( sar.pathL, 0, sa.audio.frameSize * sizeof( float ) );
	Com_Memset( sar.pathR, 0, sa.audio.frameSize * sizeof( float ) );
}


/*
================
SPH_ReflectionsOutput

Decodes this block's reflections to stereo (binaural with the HRTF, or
plain panning) into outL/outR, and clears the mix for the next block.
================
*/
// the block's Ambisonics: the diffusion, then the paths, which arrive from a
// direction (with the lane, the render side has them: SPH_PathsBus)
static void SA_ReflectionsGather( void ) {
	int c, i;
	SA_Diffuse();
	if ( sar.split )
		return;
	for ( c = 0; c < SA_LOW_CHANNELS; c++ ) {
		for ( i = 0; i < sar.frame; i++ )
			sar.amb[c][i] += sar.pathAmb[c][i];
		Com_Memset( sar.pathAmb[c], 0, sar.frame * sizeof( float ) );
	}
}


// the paths rendered as point sources (s_pathingRender source) into outL
// and outR, adding when add, and the block's mixes emptied for the next;
// with the lane, outL and outR as they were, or emptied
static void SA_ReflectionsFinish( float *outL, float *outR, qboolean add ) {
	int c;
	for ( c = 0; c < sar.busChannels; c++ )
		Com_Memset( sar.amb[c], 0, sar.frame * sizeof( float ) );
	for ( c = 0; sar.earlyIrSize > 0 && c < sar.channels; c++ )
		Com_Memset( sar.ambEarly[c], 0, sar.frame * sizeof( float ) );
	if ( sar.split ) {
		if ( !add ) {
			Com_Memset( outL, 0, sar.frame * sizeof( float ) );
			Com_Memset( outR, 0, sar.frame * sizeof( float ) );
		}
		return;
	}
	for ( c = 0; c < sar.frame; c++ ) {
		outL[c] = ( add ? outL[c] : 0.0f ) + sar.pathL[c];
		outR[c] = ( add ? outR[c] : 0.0f ) + sar.pathR[c];
	}
	Com_Memset( sar.pathL, 0, sar.frame * sizeof( float ) );
	Com_Memset( sar.pathR, 0, sar.frame * sizeof( float ) );
}


void SPH_ReflectionsOutput( float *outL, float *outR, qboolean binaural ) {
	IPLAmbisonicsDecodeEffectParams params;
	IPLAudioBuffer in, out;
	float *outData[2];
	double start;

	if ( !sar.active ) {
		Com_Memset( outL, 0, sa.audio.frameSize * sizeof( float ) );
		Com_Memset( outR, 0, sa.audio.frameSize * sizeof( float ) );
		return;
	}

	start = SA_TimeSec();
	SA_ReflectionsGather();

	outData[0] = outL;
	outData[1] = outR;
	in.numChannels = sar.busChannels;
	in.numSamples = sar.frame;
	in.data = sar.amb;
	out.numChannels = 2;
	out.numSamples = sar.frame;
	out.data = outData;

	Com_Memset( &params, 0, sizeof( params ) );
	params.order = sar.busOrder;
	params.hrtf = sa.hrtf;
	params.orientation = sar.listenerSpace;
	params.binaural = binaural ? IPL_TRUE : IPL_FALSE;
	sa.DecodeApply( sar.decode, &params, &in, &out );
	if ( sar.earlyIrSize > 0 && !sar.imageSources ) {
		int i;
		outData[0] = sar.earlyL;
		outData[1] = sar.earlyR;
		in.numChannels = sar.channels;
		in.data = sar.ambEarly;
		params.order = sar.order;
		sa.DecodeApply( sar.earlyDecode, &params, &in, &out );
		for ( i = 0; i < sar.frame; i++ ) {
			outL[i] += sar.earlyL[i];
			outR[i] += sar.earlyR[i];
		}
	}
	SA_ReflectionsFinish( outL, outR, qtrue );
	SA_MixDone( start );
}


/*
================
SPH_ReflectionsBus

This block's reflections as Ambisonics in the engine's convention, in the
game's world frame (snd_ambisonics.h; SA_EngineMatrix), for a decoder of
the engine's own: the mix into bus, at SPH_ReflectionsOrder, and, when
SPH_ReflectionsEarlyOrder is more than 0, the early part into earlyBus, at
that order (see sar.busOrder); the paths rendered as point sources go
binaural into pathL and pathR (with the lane, zeros: SPH_PathsBus). Empties
the mixes for the next block, as SPH_ReflectionsOutput does. Returns the
order, or -1 when reflections are off (buses and paths untouched).
================
*/
int SPH_ReflectionsBus( float *const *bus, float *const *earlyBus, float *pathL, float *pathR ) {
	double start;

	if ( !sar.active )
		return -1;
	start = SA_TimeSec();
	SA_ReflectionsGather();
	AMB_Rotate( sar.busChannels, sar.toEngine, sar.toEngine, (const float *const *)sar.amb, bus, sar.frame );
	if ( sar.earlyIrSize > 0 )
		AMB_Rotate( sar.channels, sar.toEngineEarly, sar.toEngineEarly, (const float *const *)sar.ambEarly, earlyBus, sar.frame );
	SA_ReflectionsFinish( pathL, pathR, qfalse );
	SA_MixDone( start );
	return sar.busOrder;
}


// the reflections' block (SPH_ReflectionsProcess, Output, Bus), and
// whether the lane runs them (#14)
int SPH_ReflectionsFrame( void ) {
	return sar.active ? sar.frame : 0;
}

qboolean SPH_ReflectionsSplit( void ) {
	return sar.active && sar.split;
}

// the lane's delay, which SPH_IMAGES_CUT takes off early's response (#14)
void SPH_ReflectionsSetLaneDelay( int frames ) {
	sar.cutShift = sar.split ? frames : 0;
}
/*
================
SPH_ReflectionsOrderTest

For s_reflectionOrderTest (#12), at order 3 with an early part, for a
source at slot's place (SPH_ReflectionsUpdate) and the listener. A test:
main thread, sync mode. It simulates on simulators and sources of its own,
so the live ones are untouched: an effect hands its own buffer back to the
source it takes a response from, so an effect of another size would leave
a source a buffer of the wrong size (overlap_save_convolution_effect.cpp).
Each effect takes the response of a source of its own:
- main and early, simulators set as the live ones (order 1 for the whole
  response, order 3 for the early part): noise through SA_Reflect against
  single effects, the largest differences: with no early part against an
  order-1 effect; at the early time, orders 0 and 1 against an order-1
  effect and orders 2 and 3 against an order-3 effect of the early time;
  and the two simulations' orders 0 and 1 over the early time against each
  other (separate simulations, so separate rays);
- full, order 3 for the whole response: SA_Reflect with an early part the
  whole response against an order-3 effect, and an impulse through an
  order-3 effect for the energy per 10 ms in orders 2 and 3 and in all.
================
*/
#define SA_TEST_BIN_MS		10
#define SA_TEST_SOURCES		4
#define SA_TEST_MAX_SOURCES	32		// for timing the simulation (SPH_ReflectionsEnergyTest)

typedef struct {
	IPLSimulator	sim;
	IPLSource		src[SA_TEST_MAX_SOURCES];
	int				numSources;
	int				order;
	float			duration;
	int64_t			runUs;		// SimulatorRunReflections' time
} saTestSim_t;

static float SA_TestDiff( float **a, float **b, int c0, int c1, int n ) {
	float d = 0.0f;
	int c, i;
	for ( c = c0; c < c1; c++ )
		for ( i = 0; i < n; i++ )
			d = MAX( d, fabsf( a[c][i] - b[c][i] ) );
	return d;
}

static void SA_TestSimFree( saTestSim_t *t ) {
	int i;
	for ( i = 0; i < t->numSources; i++ )
		if ( t->src[i] )
			sa.SourceRelease( &t->src[i] );
	if ( t->sim )
		sa.SimulatorRelease( &t->sim );
}

// a simulator at order and duration with numSources sources at origin
// (at most SA_TEST_MAX_SOURCES) on threads threads, simulated once
static qboolean SA_TestSimOn( saTestSim_t *t, int order, float duration, IPLVector3 origin, IPLCoordinateSpace3 listener,
		int numSources, int threads ) {
	IPLSimulationSettings sim;
	IPLSourceSettings src;
	IPLSimulationInputs inputs;
	IPLSimulationSharedInputs shared;
	int i;

	Com_Memset( t, 0, sizeof( *t ) );
	t->order = order;
	t->duration = duration;
	t->numSources = numSources = (int)Com_Clamp( 1, SA_TEST_MAX_SOURCES, numSources );
	Com_Memset( &sim, 0, sizeof( sim ) );
	sim.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
	sim.sceneType = sar.embree ? IPL_SCENETYPE_EMBREE : IPL_SCENETYPE_DEFAULT;
	sim.reflectionType = sar.type;
	sim.maxNumRays = sar.rays;
	sim.numDiffuseSamples = SA_DIFFUSE_SAMPLES;
	sim.maxDuration = duration;
	sim.maxOrder = order;
	sim.maxNumSources = numSources;
	sim.numThreads = threads;
	sim.rayBatchSize = 1;
	sim.samplingRate = sa.audio.samplingRate;
	sim.frameSize = sar.frame;
	if ( sa.SimulatorCreate( sa.context, &sim, &t->sim ) != IPL_STATUS_SUCCESS ) {
		t->sim = NULL;
		return qfalse;
	}
	sa.SimulatorSetScene( t->sim, sar.scene );
	Com_Memset( &src, 0, sizeof( src ) );
	src.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
	for ( i = 0; i < numSources; i++ ) {
		if ( sa.SourceCreate( t->sim, &src, &t->src[i] ) != IPL_STATUS_SUCCESS ) {
			t->src[i] = NULL;
			SA_TestSimFree( t );
			return qfalse;
		}
		sa.SourceAdd( t->src[i], t->sim );
	}
	sa.SimulatorCommit( t->sim );

	Com_Memset( &inputs, 0, sizeof( inputs ) );
	inputs.flags = IPL_SIMULATIONFLAGS_REFLECTIONS;
	inputs.source.origin = origin;
	inputs.source.right.x = 1.0f;
	inputs.source.up.y = 1.0f;
	inputs.source.ahead.z = -1.0f;
	inputs.distanceAttenuationModel.type = IPL_DISTANCEATTENUATIONTYPE_DEFAULT;
	inputs.airAbsorptionModel.type = IPL_AIRABSORPTIONTYPE_DEFAULT;
	inputs.reverbScale[0] = inputs.reverbScale[1] = inputs.reverbScale[2] = 1.0f;
	inputs.hybridReverbTransitionTime = SA_HYBRID_TRANSITION;
	inputs.hybridReverbOverlapPercent = 0.25f;
	for ( i = 0; i < numSources; i++ )
		sa.SourceSetInputs( t->src[i], IPL_SIMULATIONFLAGS_REFLECTIONS, &inputs );
	Com_Memset( &shared, 0, sizeof( shared ) );
	shared.listener = listener;
	shared.numRays = sar.rays;
	shared.numBounces = sar.bounces;
	shared.duration = duration;
	shared.order = order;
	shared.irradianceMinDistance = 1.0f;
	sa.SimulatorSetSharedInputs( t->sim, IPL_SIMULATIONFLAGS_REFLECTIONS, &shared );
	t->runUs = Sys_Microseconds();
	sa.SimulatorRunReflections( t->sim );
	t->runUs = Sys_Microseconds() - t->runUs;
	return qtrue;
}

// SA_TEST_SOURCES sources on the live simulator's threads
static qboolean SA_TestSim( saTestSim_t *t, int order, float duration, IPLVector3 origin, IPLCoordinateSpace3 listener ) {
	return SA_TestSimOn( t, order, duration, origin, listener, SA_TEST_SOURCES, SA_SIM_THREADS );
}

static void SA_TestResponse( const saTestSim_t *t, int i, IPLReflectionEffectParams *params ) {
	IPLSimulationOutputs out;
	Com_Memset( &out, 0, sizeof( out ) );
	sa.SourceGetOutputs( t->src[i], IPL_SIMULATIONFLAGS_REFLECTIONS, &out );
	*params = out.reflections;
	params->type = sar.type;
}

qboolean SPH_ReflectionsOrderTest( int slot, sphOrderTest_t *t ) {
	// the effects: plain ones, and SA_Reflect's (SPLIT*: full, and early when there's one)
	enum { REF1, REFE, REF3, CONS_MAIN, CONS_EARLY, SPLIT0, SPLITE, SPLITT, NUM };
	// each effect's response: simulator (0 main, 1 early, 2 full) and source; and early's
	static const int simOf[NUM] = { 0, 1, 2, 0, 1, 0, 0, 2 }, srcOf[NUM] = { 0, 0, 0, 1, 1, 2, 3, 1 };
	static const int earlySimOf[NUM] = { -1, -1, -1, -1, -1, -1, 1, 2 }, earlySrcOf[NUM] = { 0, 0, 0, 0, 0, 0, 2, 2 };
	const int channels[NUM] = { SA_LOW_CHANNELS, sar.channels, sar.channels, SA_LOW_CHANNELS, SA_LOW_CHANNELS,
		SA_LOW_CHANNELS, SA_LOW_CHANNELS, SA_LOW_CHANNELS };
	const int irSize[NUM] = { sar.irSize, sar.earlyIrSize, sar.irSize, sar.earlyIrSize, sar.earlyIrSize,
		sar.irSize, sar.irSize, sar.irSize };
	const int earlySize[NUM] = { 0, 0, 0, 0, 0, 0, sar.earlyIrSize, sar.irSize };
	saTestSim_t sims[3];
	IPLReflectionEffect full[NUM], early[NUM], impulse = NULL;
	IPLReflectionEffectSettings res;
	IPLReflectionEffectParams params[NUM], earlyParams[NUM], p;
	IPLCoordinateSpace3 listener;
	IPLVector3 origin;
	IPLAudioBuffer in, amb;
	float *inData[1];
	float *acc[NUM][SA_MAX_CHANNELS], *earlyAcc[NUM][SA_MAX_CHANNELS];
	float *mono;
	const int n = sar.frame;
	const int binSize = sa.audio.samplingRate * SA_TEST_BIN_MS / 1000;
	const int blocks = ( 2 * sar.irSize + n - 1 ) / n + 2;
	unsigned int seed = 0x13579bdfu;
	qboolean ok = qtrue;
	int k, b, c, i, pos;

	Com_Memset( t, 0, sizeof( *t ) );
	if ( !sar.active || sar.order < 3 || sar.earlyIrSize <= 0 || slot < 0 || slot >= sar.numSlots )
		return qfalse;
	if ( !sar.scene ) {
		Com_Printf( "s_reflectionOrderTest: the level's geometry isn't loaded\n" );
		return qfalse;
	}
	Snd_Lock( &sar.dataLock );
	listener = sar.listener;
	origin = sar.origins[slot];
	Snd_Unlock( &sar.dataLock );

	Snd_Lock( &sar.simLock );		// the scene stays
	Com_Memset( sims, 0, sizeof( sims ) );
	ok = SA_TestSim( &sims[0], sar.simOrder, sar.duration, origin, listener )
		&& SA_TestSim( &sims[1], sar.order, SA_EarlyDuration(), origin, listener )
		&& SA_TestSim( &sims[2], sar.order, sar.duration, origin, listener );
	Snd_Unlock( &sar.simLock );
	for ( k = 0; ok && k < NUM; k++ ) {
		SA_TestResponse( &sims[simOf[k]], srcOf[k], &params[k] );
		if ( earlySimOf[k] >= 0 )
			SA_TestResponse( &sims[earlySimOf[k]], earlySrcOf[k], &earlyParams[k] );
		if ( !params[k].ir || ( earlySimOf[k] >= 0 && !earlyParams[k].ir ) )
			ok = qfalse;
	}
	if ( !ok ) {
		for ( k = 0; k < 3; k++ )
			SA_TestSimFree( &sims[k] );
		return qfalse;
	}

	Com_Memset( full, 0, sizeof( full ) );
	Com_Memset( early, 0, sizeof( early ) );
	Com_Memset( &res, 0, sizeof( res ) );
	res.type = sar.type;
	for ( k = 0; k < NUM; k++ ) {
		if ( k < SPLIT0 ) {
			res.irSize = irSize[k];
			res.numChannels = channels[k];
			ok &= sa.ReflectionCreate( sa.context, &sar.audio, &res, &full[k] ) == IPL_STATUS_SUCCESS;
		} else {
			ok &= SA_CreateReflectionEffects( &full[k], channels[k], &early[k], earlySize[k] );
		}
		for ( c = 0; c < SA_MAX_CHANNELS; c++ ) {
			acc[k][c] = calloc( n, sizeof( float ) );
			earlyAcc[k][c] = calloc( n, sizeof( float ) );
		}
	}
	mono = calloc( n, sizeof( float ) );

	inData[0] = mono;
	in.numChannels = 1;
	in.numSamples = n;
	in.data = inData;
	amb.numSamples = n;
	for ( b = 0; ok && b < blocks; b++ ) {
		// noise for the first half, then the tails ring out
		for ( i = 0; i < n; i++ ) {
			seed = seed * 1664525u + 1013904223u;
			mono[i] = b < blocks / 2 ? ( (int)( seed >> 9 ) - ( 1 << 22 ) ) / (float)( 1 << 22 ) * 0.5f : 0.0f;
		}
		for ( k = 0; k < NUM; k++ ) {
			for ( c = 0; c < SA_MAX_CHANNELS; c++ ) {
				Com_Memset( acc[k][c], 0, n * sizeof( float ) );
				Com_Memset( earlyAcc[k][c], 0, n * sizeof( float ) );
			}
			if ( k < SPLIT0 ) {
				p = params[k];
				p.numChannels = amb.numChannels = channels[k];
				p.irSize = irSize[k];
				amb.data = acc[k];
				sa.ReflectionApply( full[k], &p, &in, &amb, NULL );
			} else {
				// the two mixes summed
				SA_Reflect( full[k], channels[k], early[k], earlySize[k], &params[k],
					earlySimOf[k] >= 0 ? &earlyParams[k] : NULL, mono, acc[k], earlyAcc[k] );
				for ( c = 0; c < sar.channels; c++ )
					for ( i = 0; i < n; i++ )
						acc[k][c][i] += earlyAcc[k][c][i];
			}
		}
		for ( c = 0; c < sar.channels; c++ )
			for ( i = 0; i < n; i++ )
				t->peak = MAX( t->peak, fabsf( acc[REF3][c][i] ) );
		for ( c = 0; c < SA_LOW_CHANNELS; c++ )
			for ( i = 0; i < n; i++ )
				t->peakEarly = MAX( t->peakEarly, fabsf( acc[CONS_MAIN][c][i] ) );
		t->diffZero = MAX( t->diffZero, SA_TestDiff( acc[SPLIT0], acc[REF1], 0, sar.channels, n ) );
		t->diffLow = MAX( t->diffLow, SA_TestDiff( acc[SPLITE], acc[REF1], 0, SA_LOW_CHANNELS, n ) );
		t->diffHigh = MAX( t->diffHigh, SA_TestDiff( acc[SPLITE], acc[REFE], SA_LOW_CHANNELS, sar.channels, n ) );
		t->diffFull = MAX( t->diffFull, SA_TestDiff( acc[SPLITT], acc[REF3], 0, sar.channels, n ) );
		t->diffSims = MAX( t->diffSims, SA_TestDiff( acc[CONS_EARLY], acc[CONS_MAIN], 0, SA_LOW_CHANNELS, n ) );
	}

	// the energy profile: an impulse through an order-3 effect on the full
	// simulation's last source, after two silent blocks
	res.irSize = sar.irSize;
	res.numChannels = sar.channels;
	SA_TestResponse( &sims[2], SA_TEST_SOURCES - 1, &p );
	if ( ok && p.ir && sa.ReflectionCreate( sa.context, &sar.audio, &res, &impulse ) == IPL_STATUS_SUCCESS ) {
		t->bins = MIN( SPH_ORDERTEST_BINS, ( sar.irSize + binSize - 1 ) / binSize );
		t->binSeconds = SA_TEST_BIN_MS / 1000.0f;
		p.numChannels = amb.numChannels = sar.channels;
		p.irSize = sar.irSize;
		amb.data = acc[REF3];
		for ( pos = -2 * n; pos < sar.irSize; pos += n ) {
			Com_Memset( mono, 0, n * sizeof( float ) );
			if ( pos == 0 )
				mono[0] = 1.0f;
			sa.ReflectionApply( impulse, &p, &in, &amb, NULL );
			if ( pos < 0 )
				continue;
			for ( i = 0; i < n && pos + i < sar.irSize; i++ ) {
				const int bin = ( pos + i ) / binSize;
				if ( bin >= t->bins )
					break;
				for ( c = 0; c < sar.channels; c++ ) {
					const float e = acc[REF3][c][i] * acc[REF3][c][i];
					t->total[bin] += e;
					if ( c >= SA_LOW_CHANNELS )
						t->high[bin] += e;
				}
			}
		}
		sa.ReflectionRelease( &impulse );
	} else {
		ok = qfalse;
	}

	for ( k = 0; k < NUM; k++ ) {
		if ( full[k] )
			sa.ReflectionRelease( &full[k] );
		if ( early[k] )
			sa.ReflectionRelease( &early[k] );
		for ( c = 0; c < SA_MAX_CHANNELS; c++ ) {
			free( acc[k][c] );
			free( earlyAcc[k][c] );
		}
	}
	free( mono );
	for ( k = 0; k < 3; k++ )
		SA_TestSimFree( &sims[k] );
	t->earlySeconds = (float)sar.earlyIrSize / sa.audio.samplingRate;
	return ok;
}


/*
================
SA_EnergyFit

Takes the response of SPH_ReflectionsEnergyTest back to the energy field
it was made from. Steam Audio's reconstructor (reconstructor.cpp, v4.8.1)
turns a field into noise shaped per bin by the square root of each band's
energy, band-filters it and sums the bands; every band's noise comes from
one default-seeded generator, so they are the same noise and the bands are
correlated where the filters overlap, and band energies can't be taken
apart. So the response is fitted in amplitude instead, by least squares,
to the shapes the public reconstructor (the same noise) gives each band's
amplitude in each bin, which ramps in from the bin before (SA_FitBins);
the weights squared are the field's energies. The reconstructor's air
absorption is in both and cancels; it is put back afterwards, so the
energies are the field as heard, as the tracer's are.

A round trip checks the fit: a field decaying at a different rate in each
band, with a spike every seventh bin, reconstructed and fitted, must come back (roundTripRms, roundTripMax:
dB, over the bins within 40 dB of each band's start). qfalse when the
library lacks the functions.
================
*/
typedef IPLerror	(IPLCALL *pEnergyFieldCreate_t)( IPLContext, IPLEnergyFieldSettings*, IPLEnergyField* );
typedef void		(IPLCALL *pEnergyFieldRelease_t)( IPLEnergyField* );
typedef IPLfloat32	*(IPLCALL *pEnergyFieldGetBand_t)( IPLEnergyField, IPLint32, IPLint32 );
typedef IPLint32	(IPLCALL *pEnergyFieldGetNumBins_t)( IPLEnergyField );
typedef void		(IPLCALL *pEnergyFieldReset_t)( IPLEnergyField );
typedef IPLerror	(IPLCALL *pImpulseResponseCreate_t)( IPLContext, IPLImpulseResponseSettings*, IPLImpulseResponse* );
typedef void		(IPLCALL *pImpulseResponseRelease_t)( IPLImpulseResponse* );
typedef IPLfloat32	*(IPLCALL *pImpulseResponseGetChannel_t)( IPLImpulseResponse, int );
typedef IPLint32	(IPLCALL *pImpulseResponseGetNumSamples_t)( IPLImpulseResponse );
typedef IPLerror	(IPLCALL *pReconstructorCreate_t)( IPLContext, IPLReconstructorSettings*, IPLReconstructor* );
typedef void		(IPLCALL *pReconstructorRelease_t)( IPLReconstructor* );
typedef void		(IPLCALL *pReconstructorReconstruct_t)( IPLReconstructor, IPLint32, IPLReconstructorInputs*,
						IPLReconstructorSharedInputs*, IPLReconstructorOutputs* );

typedef struct {
	pEnergyFieldCreate_t			fieldCreate;
	pEnergyFieldRelease_t			fieldRelease;
	pEnergyFieldGetBand_t			fieldBand;
	pEnergyFieldGetNumBins_t		fieldBins;
	pEnergyFieldReset_t				fieldReset;
	pImpulseResponseCreate_t		irCreate;
	pImpulseResponseRelease_t		irRelease;
	pImpulseResponseGetChannel_t	irChannel;
	pImpulseResponseGetNumSamples_t	irSamples;
	pReconstructorCreate_t			recCreate;
	pReconstructorRelease_t			recRelease;
	pReconstructorReconstruct_t		reconstruct;
	IPLEnergyField					field;
	IPLImpulseResponse				response;
	IPLReconstructor				rec;
	float							duration;
	int								order;			// the field's and response's
	int								bins;			// the field's
} saRecon_t;

static void SA_ReconFree( saRecon_t *r ) {
	if ( r->rec )
		r->recRelease( &r->rec );
	if ( r->response )
		r->irRelease( &r->response );
	if ( r->field )
		r->fieldRelease( &r->field );
}

static qboolean SA_ReconInitAt( saRecon_t *r, float duration, int order );
static qboolean SA_ReconInit( saRecon_t *r, float duration ) {
	return SA_ReconInitAt( r, duration, 0 );
}

static qboolean SA_ReconInitAt( saRecon_t *r, float duration, int order ) {
	IPLEnergyFieldSettings fs;
	IPLImpulseResponseSettings is;
	IPLReconstructorSettings rs;

	Com_Memset( r, 0, sizeof( *r ) );
	r->fieldCreate = (pEnergyFieldCreate_t)Sys_LoadFunction( sa.lib, "iplEnergyFieldCreate" );
	r->fieldRelease = (pEnergyFieldRelease_t)Sys_LoadFunction( sa.lib, "iplEnergyFieldRelease" );
	r->fieldBand = (pEnergyFieldGetBand_t)Sys_LoadFunction( sa.lib, "iplEnergyFieldGetBand" );
	r->fieldBins = (pEnergyFieldGetNumBins_t)Sys_LoadFunction( sa.lib, "iplEnergyFieldGetNumBins" );
	r->fieldReset = (pEnergyFieldReset_t)Sys_LoadFunction( sa.lib, "iplEnergyFieldReset" );
	r->irCreate = (pImpulseResponseCreate_t)Sys_LoadFunction( sa.lib, "iplImpulseResponseCreate" );
	r->irRelease = (pImpulseResponseRelease_t)Sys_LoadFunction( sa.lib, "iplImpulseResponseRelease" );
	r->irChannel = (pImpulseResponseGetChannel_t)Sys_LoadFunction( sa.lib, "iplImpulseResponseGetChannel" );
	r->irSamples = (pImpulseResponseGetNumSamples_t)Sys_LoadFunction( sa.lib, "iplImpulseResponseGetNumSamples" );
	r->recCreate = (pReconstructorCreate_t)Sys_LoadFunction( sa.lib, "iplReconstructorCreate" );
	r->recRelease = (pReconstructorRelease_t)Sys_LoadFunction( sa.lib, "iplReconstructorRelease" );
	r->reconstruct = (pReconstructorReconstruct_t)Sys_LoadFunction( sa.lib, "iplReconstructorReconstruct" );
	if ( !r->fieldCreate || !r->fieldRelease || !r->fieldBand || !r->fieldBins || !r->fieldReset || !r->irCreate
		|| !r->irRelease || !r->irChannel || !r->irSamples || !r->recCreate || !r->recRelease || !r->reconstruct )
		return qfalse;
	r->duration = duration;
	r->order = order;
	fs.duration = duration;
	fs.order = order;
	is.duration = duration;
	is.order = order;
	is.samplingRate = sa.audio.samplingRate;
	rs.maxDuration = duration;
	rs.maxOrder = order;
	rs.samplingRate = sa.audio.samplingRate;
	if ( r->fieldCreate( sa.context, &fs, &r->field ) != IPL_STATUS_SUCCESS ) {
		r->field = NULL;
		return qfalse;
	}
	if ( r->irCreate( sa.context, &is, &r->response ) != IPL_STATUS_SUCCESS ) {
		r->response = NULL;
		SA_ReconFree( r );
		return qfalse;
	}
	if ( r->recCreate( sa.context, &rs, &r->rec ) != IPL_STATUS_SUCCESS ) {
		r->rec = NULL;
		SA_ReconFree( r );
		return qfalse;
	}
	r->bins = r->fieldBins( r->field );
	return qtrue;
}

// the omnidirectional response to energy[b][bin] (bins of them; the rest 0),
// into out (n samples, zero past the reconstructor's)
static void SA_Reconstruct( saRecon_t *r, const float *energy[SND_BANDS], int bins, float *out, int n ) {
	IPLReconstructorInputs rin;
	IPLReconstructorSharedInputs rsh;
	IPLReconstructorOutputs rout;
	const float *ir;
	int b, i, m;

	r->fieldReset( r->field );
	for ( b = 0; b < SND_BANDS; b++ ) {
		float *e = r->fieldBand( r->field, 0, b );
		for ( i = 0; i < r->bins && i < bins; i++ )
			e[i] = energy[b] ? energy[b][i] * TR_Y00 : 0.0f;		// channel 0 holds it times Y00
	}
	rin.energyField = r->field;
	rsh.duration = r->duration;
	rsh.order = r->order;
	rout.impulseResponse = r->response;
	r->reconstruct( r->rec, 1, &rin, &rsh, &rout );
	ir = r->irChannel( r->response, 0 );
	m = MIN( n, r->irSamples( r->response ) );
	Com_Memcpy( out, ir, m * sizeof( float ) );
	if ( m < n )
		Com_Memset( out + m, 0, ( n - m ) * sizeof( float ) );
}

// a 3 x 3 inverse; qfalse when singular
static qboolean SA_Inverse3( const double m[3][3], double inv[3][3] ) {
	const double det = m[0][0] * ( m[1][1] * m[2][2] - m[1][2] * m[2][1] )
		- m[0][1] * ( m[1][0] * m[2][2] - m[1][2] * m[2][0] )
		+ m[0][2] * ( m[1][0] * m[2][1] - m[1][1] * m[2][0] );
	int a, b;
	if ( det == 0.0 || fabs( det ) <= 1e-12 * fabs( m[0][0] * m[1][1] * m[2][2] ) )
		return qfalse;
	for ( a = 0; a < 3; a++ ) {
		for ( b = 0; b < 3; b++ ) {
			// the cofactor of ( b, a ), from the cyclic minors
			const int r0 = ( b + 1 ) % 3, r1 = ( b + 2 ) % 3, c0 = ( a + 1 ) % 3, c1 = ( a + 2 ) % 3;
			inv[a][b] = ( m[r0][c0] * m[r1][c1] - m[r0][c1] * m[r1][c0] ) / det;
		}
	}
	return qtrue;
}

/*
Fits x (n samples) as the reconstructor builds it: band b's amplitude in
bin i ramps from bin i - 1's to bin i's (ReconstructionType::Linear, which
the simulator uses; bin 0 holds its own), so weight i shapes the noise over
bins i and i + 1. par[p][b] is the reconstruction of a field of 1 in band
b's bins of parity p only, so over bins i and i + 1 it is weight i's shape
exactly (filter ringing from two bins back aside). All the weights are
solved at once by least squares: the normal equations are block
tridiagonal, a 3 x 3 block a bin, solved by block elimination (Thomas).
energy[b][bin] is the weights squared, or with raw the weights. Returns the share of x's energy the
fit leaves; -1 when it can't solve.
*/
#define SA_SHAPE( b, i, k )	( ( k ) >= ( i ) * binSize && ( k ) < ( ( i ) + 2 ) * binSize ? par[( i ) & 1][b][k] : 0.0f )

static double SA_FitBins( float *const par[2][SND_BANDS], const float *x, int n, int binSize, int bins,
		float energy[SND_BANDS][SPH_ENERGY_BINS], qboolean raw ) {
	double (*bk)[3][3], (*cp)[3][3], (*dp)[3], (*w)[3], total = 0.0, left = 0.0;
	qboolean ok = qtrue;
	int i, a, b, c, k;

	bk = malloc( bins * sizeof( *bk ) );
	cp = malloc( bins * sizeof( *cp ) );
	dp = malloc( bins * sizeof( *dp ) );
	w = malloc( bins * sizeof( *w ) );
	if ( !bk || !cp || !dp || !w ) {
		ok = qfalse;
		goto done;
	}
	for ( i = 0; i < bins && ok; i++ ) {
		// A: weight i's shapes with each other; bk: with weight i + 1's (they share bin i + 1); h: with x
		double A[3][3], h[3], inv[3][3];
		// the last weight stops at the last bin: past it the response ramps towards a bin not fitted
		const int k0 = i * binSize, k1 = MIN( n, MIN( i + 2, bins ) * binSize );
		Com_Memset( A, 0, sizeof( A ) );
		Com_Memset( bk[i], 0, sizeof( bk[i] ) );
		Com_Memset( h, 0, sizeof( h ) );
		for ( k = k0; k < k1; k++ ) {
			for ( a = 0; a < 3; a++ ) {
				const double sa = SA_SHAPE( a, i, k );
				h[a] += sa * x[k];
				for ( b = 0; b < 3; b++ ) {
					A[a][b] += sa * SA_SHAPE( b, i, k );
					if ( i + 1 < bins )
						bk[i][a][b] += sa * SA_SHAPE( b, i + 1, k );
				}
			}
		}
		// eliminate weight i - 1: A -= bk(i-1)^T cp(i-1), h -= bk(i-1)^T dp(i-1)
		if ( i > 0 ) {
			for ( a = 0; a < 3; a++ ) {
				for ( c = 0; c < 3; c++ ) {
					h[a] -= bk[i - 1][c][a] * dp[i - 1][c];
					for ( b = 0; b < 3; b++ )
						A[a][b] -= bk[i - 1][c][a] * cp[i - 1][c][b];
				}
			}
		}
		if ( !SA_Inverse3( (const double (*)[3])A, inv ) ) {
			ok = qfalse;
			break;
		}
		for ( a = 0; a < 3; a++ ) {
			dp[i][a] = 0.0;
			for ( b = 0; b < 3; b++ ) {
				dp[i][a] += inv[a][b] * h[b];
				cp[i][a][b] = 0.0;
				for ( c = 0; c < 3; c++ )
					cp[i][a][b] += inv[a][c] * bk[i][c][b];
			}
		}
	}
	if ( !ok )
		goto done;
	for ( i = bins - 1; i >= 0; i-- ) {
		for ( a = 0; a < 3; a++ ) {
			w[i][a] = dp[i][a];
			if ( i + 1 < bins )
				for ( b = 0; b < 3; b++ )
					w[i][a] -= cp[i][a][b] * w[i + 1][b];
		}
	}
	for ( k = 0; k < MIN( n, bins * binSize ); k++ ) {
		const int bin = k / binSize;
		double y = 0.0;
		for ( i = MAX( bin - 1, 0 ); i <= bin; i++ )
			for ( a = 0; a < 3; a++ )
				y += w[i][a] * SA_SHAPE( a, i, k );
		left += ( x[k] - y ) * ( x[k] - y );
		total += (double)x[k] * x[k];
	}
	for ( i = 0; i < bins; i++ )
		for ( a = 0; a < 3; a++ )
			energy[a][i] = (float)( raw ? w[i][a] : w[i][a] * w[i][a] );
done:
	free( bk );
	free( cp );
	free( dp );
	free( w );
	if ( !ok )
		return -1.0;
	return total > 0.0 ? left / total : 0.0;
}
#undef SA_SHAPE

static qboolean SA_EnergyFit( const float *x, int n, sphEnergyTest_t *t ) {
	static const float air[SND_BANDS] = { TR_AIR_LOW, TR_AIR_MID, TR_AIR_HIGH };
	static const float decay[SND_BANDS] = { 1.0f, 0.6f, 0.3f };		// the round trip's, s to fall 60 dB
	const int binSize = (int)ceilf( t->binSeconds * sa.audio.samplingRate - 1e-3f );
	saRecon_t r;
	float *par[2][SND_BANDS], *field[SND_BANDS], *trip, ones[2][SPH_ENERGY_BINS];
	float (*back)[SPH_ENERGY_BINS];
	const float *in[SND_BANDS];
	double sum = 0.0, worst = 0.0, fit;
	qboolean ok;
	int a, b, i, p, count = 0;

	if ( !SA_ReconInit( &r, t->duration ) )
		return qfalse;
	ok = qtrue;
	for ( b = 0; b < SND_BANDS; b++ ) {
		par[0][b] = malloc( n * sizeof( float ) );
		par[1][b] = malloc( n * sizeof( float ) );
		field[b] = malloc( SPH_ENERGY_BINS * sizeof( float ) );
		ok &= par[0][b] && par[1][b] && field[b];
	}
	trip = malloc( n * sizeof( float ) );
	back = malloc( SND_BANDS * sizeof( *back ) );
	if ( !ok || !trip || !back ) {
		ok = qfalse;
		goto done;
	}
	for ( i = 0; i < SPH_ENERGY_BINS; i++ ) {
		ones[0][i] = ( i & 1 ) ? 0.0f : 1.0f;
		ones[1][i] = ( i & 1 ) ? 1.0f : 0.0f;
	}

	// the shapes: a field of 1 in one band's even or odd bins
	for ( p = 0; p < 2; p++ ) {
		for ( b = 0; b < SND_BANDS; b++ ) {
			for ( a = 0; a < SND_BANDS; a++ )
				in[a] = a == b ? ones[p] : NULL;
			SA_Reconstruct( &r, in, t->bins, par[p][b], n );
		}
	}

	// the round trip: each band decaying at its own rate, with a reflection
	// 10 dB up every seventh bin, as early reflections stand out of the field
	for ( b = 0; b < SND_BANDS; b++ ) {
		for ( i = 0; i < t->bins; i++ )
			field[b][i] = 0.1f * powf( 10.0f, -6.0f * i * t->binSeconds / decay[b] ) * ( i % 7 == 3 ? 10.0f : 1.0f );
		in[b] = field[b];
	}
	SA_Reconstruct( &r, in, t->bins, trip, n );
	if ( SA_FitBins( par, trip, n, binSize, t->bins, back, qfalse ) < 0.0 ) {
		ok = qfalse;
		goto done;
	}
	for ( b = 0; b < SND_BANDS; b++ ) {
		for ( i = 0; i < t->bins - 1; i++ ) {		// the reconstructor fades the last bin
			double d;
			if ( field[b][i] < field[b][0] * 1e-4f )
				break;
			d = 10.0 * log10( MAX( back[b][i], 1e-30f ) / field[b][i] );
			sum += d * d;
			worst = MAX( worst, fabs( d ) );
			count++;
		}
	}
	t->roundTripRms = count ? (float)sqrt( sum / count ) : 0.0f;
	t->roundTripMax = (float)worst;

	// the response, and the air put back at each bin's middle
	fit = SA_FitBins( par, x, n, binSize, t->bins, t->energy, qfalse );
	if ( fit < 0.0 ) {
		ok = qfalse;
		goto done;
	}
	t->fitResidual = (float)fit;
	for ( b = 0; b < SND_BANDS; b++ )
		for ( i = 0; i < t->bins; i++ )
			t->energy[b][i] *= expf( -air[b] * SND_SPEED_OF_SOUND * ( i + 0.5f ) * t->binSeconds );

done:
	for ( b = 0; b < SND_BANDS; b++ ) {
		free( par[0][b] );
		free( par[1][b] );
		free( field[b] );
	}
	free( trip );
	free( back );
	SA_ReconFree( &r );
	return ok;
}


/*
================
SPH_ReflectionsEnergyTest

For s_reflectionTest (#17, step 1): Steam Audio's response from source to
listener (game coordinates; axis as SPH_ReflectionsUpdate's) as energy per
band in 10 ms bins, to set beside the engine's tracer at the same place. A
simulator of its own at the live one's rays, bounces, duration and main
order (as s_reflectionOrderTest's), then an impulse through an effect of
that order; its omnidirectional channel is taken back to the energy field
(SA_EnergyFit). Convolution only: a hybrid response has a parametric tail
the fit doesn't model. Also the reverb times Steam Audio reports with the
response, and how long its simulation ran. A test: main thread, sync mode.
================
*/
qboolean SPH_ReflectionsEnergyTest( const vec3_t listenerOrigin, vec3_t axis[3], const vec3_t source, sphEnergyTest_t *t ) {
	saTestSim_t sim;
	IPLReflectionEffect effect = NULL;
	IPLReflectionEffectSettings res;
	IPLReflectionEffectParams p;
	IPLCoordinateSpace3 listener;
	IPLAudioBuffer in, amb;
	float *inData[1], *acc[SA_MAX_CHANNELS], *mono, *ir;
	vec3_t right;
	const int n = sar.frame;
	const int binSize = ( sa.audio.samplingRate * SA_TEST_BIN_MS + 999 ) / 1000;	// the reconstructor's: rounded up
	qboolean ok;
	int c, i, b, pos, channels;

	Com_Memset( t, 0, sizeof( *t ) );
	if ( !sar.active || !sar.scene )
		return qfalse;
	if ( sar.type != IPL_REFLECTIONEFFECTTYPE_CONVOLUTION ) {
		Com_Printf( "reflectiontest: steamaudio: its response is compared with s_reflectionType convolution only\n" );
		return qfalse;
	}
	VectorNegate( axis[1], right );
	listener.origin = SA_Position( listenerOrigin );
	listener.right = SA_Direction( right );
	listener.up = SA_Direction( axis[2] );
	listener.ahead = SA_Direction( axis[0] );

	Snd_Lock( &sar.simLock );		// the scene stays
	// the simulation's time alone, for 1, 4 and 32 sources, on the live
	// simulator's threads and on as many as the engine's tracer
	for ( i = 0; i < 2; i++ ) {
		static const int counts[SPH_TIMED_COUNTS] = { 1, 4, 32 };
		t->timedThreads[i] = i == 0 ? SA_SIM_THREADS : TR_DefaultThreads();
		for ( c = 0; c < SPH_TIMED_COUNTS; c++ ) {
			if ( SA_TestSimOn( &sim, sar.simOrder, sar.duration, SA_Position( source ), listener, counts[c], t->timedThreads[i] ) )
				t->timedUs[i][c] = sim.runUs;
			SA_TestSimFree( &sim );
		}
	}
	ok = SA_TestSim( &sim, sar.simOrder, sar.duration, SA_Position( source ), listener );
	Snd_Unlock( &sar.simLock );
	if ( !ok )
		return qfalse;
	t->simUs = sim.runUs;
	t->sources = SA_TEST_SOURCES;
	t->threads = SA_SIM_THREADS;
	t->rays = sar.rays;
	t->bounces = sar.bounces;
	t->duration = sar.duration;
	t->order = sar.simOrder;
	SA_TestResponse( &sim, 0, &p );
	for ( b = 0; b < SND_BANDS; b++ )
		t->reverbTimes[b] = p.reverbTimes[b];
	channels = ( sar.simOrder + 1 ) * ( sar.simOrder + 1 );
	Com_Memset( &res, 0, sizeof( res ) );
	res.type = sar.type;
	res.irSize = sar.irSize;
	res.numChannels = channels;
	if ( !p.ir || sa.ReflectionCreate( sa.context, &sar.audio, &res, &effect ) != IPL_STATUS_SUCCESS ) {
		SA_TestSimFree( &sim );
		return qfalse;
	}

	ok = qtrue;
	for ( c = 0; c < SA_MAX_CHANNELS; c++ ) {
		acc[c] = calloc( n, sizeof( float ) );
		ok &= acc[c] != NULL;
	}
	mono = calloc( n, sizeof( float ) );
	ir = calloc( sar.irSize, sizeof( float ) );
	if ( !ok || !mono || !ir ) {
		for ( c = 0; c < SA_MAX_CHANNELS; c++ )
			free( acc[c] );
		free( mono );
		free( ir );
		sa.ReflectionRelease( &effect );
		SA_TestSimFree( &sim );
		return qfalse;
	}
	inData[0] = mono;
	in.numChannels = 1;
	in.numSamples = n;
	in.data = inData;
	amb.numSamples = n;
	amb.numChannels = p.numChannels = channels;
	amb.data = acc;
	p.irSize = sar.irSize;
	// after two silent blocks, as s_reflectionOrderTest's profile
	for ( pos = -2 * n; pos < sar.irSize; pos += n ) {
		Com_Memset( mono, 0, n * sizeof( float ) );
		if ( pos == 0 )
			mono[0] = 1.0f;
		sa.ReflectionApply( effect, &p, &in, &amb, NULL );
		for ( i = 0; pos >= 0 && i < n && pos + i < sar.irSize; i++ )
			ir[pos + i] = acc[0][i];
	}
	sa.ReflectionRelease( &effect );

	t->bins = MIN( SPH_ENERGY_BINS, sar.irSize / binSize );
	t->binSeconds = (float)binSize / sa.audio.samplingRate;
	ok = SA_EnergyFit( ir, sar.irSize, t );
	if ( !ok )
		Com_Printf( S_COLOR_YELLOW "reflectiontest: steamaudio: couldn't recover its field from its response "
			"(its reconstructor missing, out of memory, or no solution)\n" );

	for ( c = 0; c < SA_MAX_CHANNELS; c++ )
		free( acc[c] );
	free( mono );
	free( ir );
	SA_TestSimFree( &sim );
	return ok;
}


/*
================
SPH_ReflectionsEarlyField

For #344: Steam Audio's order-3 early part as an energy field, to set
beside the engine's order-3 fill. A simulator of its own at order 3 over
duration, an impulse through an order-3 effect, and each of its 16 channels
fitted as SA_EnergyFit fits the omnidirectional one, with signed weights.
The reconstructor shapes every channel from the same noise: channel 0 by
the square root of its energy, channel c by its energy over that root
(found by reconstructing fields of known terms), so a channel's energy is
its weight times channel 0's. A round trip checks it: a field with terms of
both signs, reconstructed and fitted (t->roundTripRms and roundTripMax, dB,
over the bins within 40 dB of each channel's largest). The air is put back as SA_EnergyFit does,
and the terms are turned into the game's world axes (SA_EngineMatrix, less
its sqrt(4 pi): the tracer's orthonormal terms). Main thread, sync mode.
Its energy carries about 5.5 dB (sqrt(4 pi)) more in every term than the
order-1 simulation's at the same place (5.05 to 6.03 dB over #344's twelve
places, the same in every bin), so compare its terms over its own term 0
and take the energy from SPH_ReflectionsEnergyTest. Steam Audio's live order-3
early part takes orders 0 and 1 from the order-1 simulation and 2 and 3
from the order-3 one, so those orders are likely that much hot there.
================
*/
qboolean SPH_ReflectionsEarlyField( const vec3_t listenerOrigin, vec3_t axis[3], const vec3_t source, float duration, sphEarlyField_t *t ) {
	static const float air[SND_BANDS] = { TR_AIR_LOW, TR_AIR_MID, TR_AIR_HIGH };
	static float energy[SPH_EARLY_CHANNELS][SND_BANDS][SPH_ENERGY_BINS];		// the main thread's alone
	static float back[SND_BANDS][SPH_ENERGY_BINS], w0[SND_BANDS][SPH_ENERGY_BINS];
	saTestSim_t sim;
	saRecon_t r;
	IPLReflectionEffect effect = NULL;
	IPLReflectionEffectSettings res;
	IPLReflectionEffectParams p;
	IPLCoordinateSpace3 listener;
	IPLAudioBuffer in, amb;
	float *inData[1], *acc[SA_MAX_CHANNELS], *ir[SPH_EARLY_CHANNELS], *par[2][SND_BANDS], *field[SPH_EARLY_CHANNELS][SND_BANDS];
	float ones[2][SPH_ENERGY_BINS], *mono, M[SPH_EARLY_CHANNELS * SPH_EARLY_CHANNELS];
	const int n = sar.frame;
	const int binSize = ( sa.audio.samplingRate * SA_TEST_BIN_MS + 999 ) / 1000;
	const float scale = 1.0f / (float)sqrt( 4.0 * M_PI );
	double sum = 0.0, worst = 0.0;
	int irSize, c, k, i, b, pp, pos, count = 0;
	qboolean ok;

	Com_Memset( t, 0, sizeof( *t ) );
	if ( !sar.active || !sar.scene || sar.type != IPL_REFLECTIONEFFECTTYPE_CONVOLUTION )
		return qfalse;
	duration = Com_Clamp( 0.02f, SPH_EARLY_BINS * SA_TEST_BIN_MS * 0.001f, duration );
	irSize = (int)ceilf( duration * sa.audio.samplingRate );
	{
		vec3_t right;
		VectorNegate( axis[1], right );
		listener.origin = SA_Position( listenerOrigin );
		listener.right = SA_Direction( right );
		listener.up = SA_Direction( axis[2] );
		listener.ahead = SA_Direction( axis[0] );
	}
	Snd_Lock( &sar.simLock );
	ok = SA_TestSim( &sim, 3, duration, SA_Position( source ), listener );
	Snd_Unlock( &sar.simLock );
	if ( !ok )
		return qfalse;
	SA_TestResponse( &sim, 0, &p );
	Com_Memset( &res, 0, sizeof( res ) );
	res.type = sar.type;
	res.irSize = irSize;
	res.numChannels = SPH_EARLY_CHANNELS;
	if ( !p.ir || sa.ReflectionCreate( sa.context, &sar.audio, &res, &effect ) != IPL_STATUS_SUCCESS ) {
		SA_TestSimFree( &sim );
		return qfalse;
	}
	ok = qtrue;
	Com_Memset( acc, 0, sizeof( acc ) );
	Com_Memset( ir, 0, sizeof( ir ) );
	Com_Memset( par, 0, sizeof( par ) );
	Com_Memset( field, 0, sizeof( field ) );
	for ( c = 0; c < SA_MAX_CHANNELS; c++ )
		ok &= ( acc[c] = calloc( n, sizeof( float ) ) ) != NULL;
	for ( c = 0; c < SPH_EARLY_CHANNELS; c++ ) {
		ok &= ( ir[c] = calloc( irSize, sizeof( float ) ) ) != NULL;
		for ( b = 0; b < SND_BANDS; b++ )
			ok &= ( field[c][b] = calloc( SPH_ENERGY_BINS, sizeof( float ) ) ) != NULL;
	}
	for ( pp = 0; pp < 2; pp++ )
		for ( b = 0; b < SND_BANDS; b++ )
			ok &= ( par[pp][b] = calloc( irSize, sizeof( float ) ) ) != NULL;
	mono = calloc( n, sizeof( float ) );
	Com_Memset( &r, 0, sizeof( r ) );
	if ( !ok || !mono || !SA_ReconInitAt( &r, duration, 3 ) ) {
		ok = qfalse;
		goto done;
	}

	// the response, channel by channel
	inData[0] = mono;
	in.numChannels = 1;
	in.numSamples = n;
	in.data = inData;
	amb.numSamples = n;
	amb.numChannels = p.numChannels = SPH_EARLY_CHANNELS;
	amb.data = acc;
	p.irSize = irSize;
	for ( pos = -2 * n; pos < irSize; pos += n ) {
		Com_Memset( mono, 0, n * sizeof( float ) );
		if ( pos == 0 )
			mono[0] = 1.0f;
		sa.ReflectionApply( effect, &p, &in, &amb, NULL );
		for ( c = 0; c < SPH_EARLY_CHANNELS; c++ )
			for ( i = 0; pos >= 0 && i < n && pos + i < irSize; i++ )
				ir[c][pos + i] = acc[c][i];
	}
	t->bins = MIN( SPH_EARLY_BINS, irSize / binSize );
	t->binSeconds = (float)binSize / sa.audio.samplingRate;

	// the shapes: a field of 1 in channel 0's band b, even or odd bins; the
	// reconstructor's other channels take the same noise (the round trip checks)
	for ( i = 0; i < SPH_ENERGY_BINS; i++ ) {
		ones[0][i] = ( i & 1 ) ? 0.0f : 1.0f;
		ones[1][i] = ( i & 1 ) ? 1.0f : 0.0f;
	}
	for ( pp = 0; pp < 2; pp++ ) {
		for ( b = 0; b < SND_BANDS; b++ ) {
			IPLReconstructorInputs rin;
			IPLReconstructorSharedInputs rsh;
			IPLReconstructorOutputs rout;
			r.fieldReset( r.field );
			for ( i = 0; i < r.bins && i < t->bins; i++ )
				r.fieldBand( r.field, 0, b )[i] = ones[pp][i] * TR_Y00;
			rin.energyField = r.field;
			rsh.duration = r.duration;
			rsh.order = 3;
			rout.impulseResponse = r.response;
			r.reconstruct( r.rec, 1, &rin, &rsh, &rout );
			Com_Memcpy( par[pp][b], r.irChannel( r.response, 0 ), MIN( irSize, r.irSamples( r.response ) ) * sizeof( float ) );
		}
	}

	// the round trip: each channel decaying in each band, of its own sign and size
	{
		IPLReconstructorInputs rin;
		IPLReconstructorSharedInputs rsh;
		IPLReconstructorOutputs rout;
		r.fieldReset( r.field );
		for ( c = 0; c < SPH_EARLY_CHANNELS; c++ ) {
			const float g = ( c == 0 ? 1.0f : 0.5f / ( 1 + ( c % 5 ) ) ) * ( ( c * 7 ) % 3 == 1 ? -1.0f : 1.0f );
			for ( b = 0; b < SND_BANDS; b++ ) {
				float *e = r.fieldBand( r.field, c, b );
				for ( i = 0; i < r.bins && i < t->bins; i++ ) {
					field[c][b][i] = 0.1f * g * powf( 10.0f, -6.0f * i * t->binSeconds / ( 0.3f + 0.2f * b ) );
					e[i] = field[c][b][i] * TR_Y00;
				}
			}
		}
		rin.energyField = r.field;
		rsh.duration = r.duration;
		rsh.order = 3;
		rout.impulseResponse = r.response;
		r.reconstruct( r.rec, 1, &rin, &rsh, &rout );
		for ( c = 0; c < SPH_EARLY_CHANNELS; c++ ) {
			const float *x = r.irChannel( r.response, c );
			float top = 0.0f;
			if ( SA_FitBins( par, x, MIN( irSize, r.irSamples( r.response ) ), binSize, t->bins, c ? back : w0, qtrue ) < 0.0 ) {
				ok = qfalse;
				goto done;
			}
			for ( b = 0; b < SND_BANDS; b++ )
				for ( i = 0; i < t->bins; i++ )
					back[b][i] = c ? back[b][i] * w0[b][i] : w0[b][i] * w0[b][i];
			for ( b = 0; b < SND_BANDS; b++ )
				for ( i = 0; i < t->bins - 1; i++ )
					top = MAX( top, fabsf( field[c][b][i] ) );
			for ( b = 0; b < SND_BANDS; b++ ) {
				for ( i = 0; i < t->bins - 1; i++ ) {		// the reconstructor fades the last bin
					double d;
					if ( fabsf( field[c][b][i] ) < top * 1e-4f )
						continue;
					d = 10.0 * log10( MAX( back[b][i] / field[c][b][i], 1e-30f ) );
					sum += d * d;
					worst = MAX( worst, fabs( d ) );
					count++;
				}
			}
		}
		t->roundTripRms = count ? (float)sqrt( sum / count ) : 0.0f;
		t->roundTripMax = (float)worst;
	}

	// each channel of the response, the air put back
	for ( c = 0; c < SPH_EARLY_CHANNELS; c++ ) {
		const double left = SA_FitBins( par, ir[c], irSize, binSize, t->bins, c ? back : w0, qtrue );
		if ( left < 0.0 ) {
			ok = qfalse;
			goto done;
		}
		if ( c == 0 )
			t->fitResidual = (float)left;
		for ( b = 0; b < SND_BANDS; b++ )
			for ( i = 0; i < t->bins; i++ )
				energy[c][b][i] = ( c ? back[b][i] * w0[b][i] : w0[b][i] * w0[b][i] ) * expf( -air[b] * SND_SPEED_OF_SOUND * ( i + 0.5f ) * t->binSeconds );
	}
	// into the game's world axes, orthonormal as the tracer's
	SA_EngineMatrix( M, 3 );
	for ( c = 0; c < SPH_EARLY_CHANNELS; c++ )
		for ( b = 0; b < SND_BANDS; b++ )
			for ( i = 0; i < t->bins; i++ ) {
				float v = 0.0f;
				for ( k = 0; k < SPH_EARLY_CHANNELS; k++ )
					v += M[c * SPH_EARLY_CHANNELS + k] * scale * energy[k][b][i];
				t->energy[c][b][i] = v;
			}

done:
	if ( effect )
		sa.ReflectionRelease( &effect );
	SA_ReconFree( &r );
	for ( c = 0; c < SA_MAX_CHANNELS; c++ )
		free( acc[c] );
	for ( c = 0; c < SPH_EARLY_CHANNELS; c++ ) {
		free( ir[c] );
		for ( b = 0; b < SND_BANDS; b++ )
			free( field[c][b] );
	}
	for ( pp = 0; pp < 2; pp++ )
		for ( b = 0; b < SND_BANDS; b++ )
			free( par[pp][b] );
	free( mono );
	SA_TestSimFree( &sim );
	return ok;
}


int SPH_ReflectionsOrder( void ) {
	return sar.active ? sar.busOrder : -1;
}

int SPH_ReflectionsEarlyOrder( void ) {
	return sar.active && sar.earlyIrSize > 0 ? sar.order : 0;
}
