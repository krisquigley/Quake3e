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
 * snd_sp_field.c -- the energy fields of s_reflectionTest (#17, step 1):
 * the engine's tracer (snd_tracer.c) and Steam Audio's response at the same
 * listener and source, side by side. Game side.
 * (see snd_sp_local.h for how the files divide)
 *
 * The tracer gets the scene Steam Audio is given (SP_LoadMapGeometry: the
 * level's draw surfaces with their materials) and the live settings' rays,
 * bounces and duration. It traces from a worker thread, as it would live,
 * and is timed there: for the one source, and for 4 (Steam Audio's test
 * simulation has 4) and SP_REFL_SLOTS at the same place, as a cost per
 * update; on the machine's workers (TR_DefaultThreads), on Steam Audio's 2
 * and on one, which must give the same fields. Each side prints its decay times per band (Schroeder's backward
 * integration, TR_Decay) and its energy per band in 10 ms bins, in dB over
 * a unit source's at 1 m, the time counted from the direct sound.
 */

#include "snd_sp_local.h"
#include "snd_tracer.h"

#define SP_FIELD_SEED		0x5eed1u

static const int sp_fieldCounts[] = { 1, 4, SP_REFL_SLOTS };	// sources timed

static struct {
	const trScene_t	*scene;
	const trScene_t	*over;			// the movers' (#273), or NULL
	trSettings_t	set;
	vec3_t			listener;
	vec3_t			sources[SP_REFL_SLOTS];
	int				numSources;
	trField_t		*fields;
	trStats_t		stats;
} sp_fieldJob;

static void SP_FieldWorker( void ) {
	const int64_t t0 = Sys_Microseconds();
	TR_TraceOver( sp_fieldJob.scene, sp_fieldJob.over, &sp_fieldJob.set, sp_fieldJob.listener, (const vec3_t *)sp_fieldJob.sources,
		sp_fieldJob.numSources, sp_fieldJob.fields, &sp_fieldJob.stats );
	sp_fieldJob.stats.us = Sys_Microseconds() - t0;
}

// runs the job on a worker and waits for it; on this thread if none starts
static qboolean SP_FieldRun( void ) {
	sndThread_t thread;
	if ( Snd_ThreadStart( &thread, SP_FieldWorker ) ) {
		Snd_ThreadJoin( &thread );
		return qtrue;
	}
	SP_FieldWorker();
	return qfalse;
}


// the first count fields' bits (FNV-1a), to see that they repeat
static unsigned SP_FieldHash( const trField_t *fields, int count ) {
	unsigned h = 2166136261u;
	int i;
	size_t j;
	for ( i = 0; i < count; i++ ) {
		const byte *p = (const byte *)fields[i].data;
		const size_t len = (size_t)fields[i].channels * SND_BANDS * fields[i].bins * sizeof( float );
		for ( j = 0; j < len; j++ )
			h = ( h ^ p[j] ) * 16777619u;
	}
	return h;
}


static void SP_FieldPrint( const char *who, const float *energy[SND_BANDS], int bins, float binSeconds ) {
	char line[8192];
	trDecay_t d[SND_BANDS];
	int b, i;

	for ( b = 0; b < SND_BANDS; b++ )
		TR_Decay( energy[b], bins, binSeconds, &d[b] );
	Com_Printf( "reflectiontest: %s decay (s): EDT %.3f %.3f %.3f, T20 %.3f %.3f %.3f, T30 %.3f %.3f %.3f\n", who,
		d[0].edt, d[1].edt, d[2].edt, d[0].t20, d[1].t20, d[2].t20, d[0].t30, d[1].t30, d[2].t30 );
	for ( b = 0; b < SND_BANDS; b++ ) {
		int len = 0;
		line[0] = '\0';
		for ( i = 0; i < bins && len < (int)sizeof( line ) - 16; i++ )
			len += Com_sprintf( line + len, sizeof( line ) - len, " %.1f",
				energy[b][i] > 1e-30f ? 10.0f * log10f( energy[b][i] ) : -300.0f );
		Com_Printf( "reflectiontest: %s energy band %i (dB per %.0f ms, total %.2f dB):%s\n", who, b,
			binSeconds * 1000.0f, d[b].total > 0.0f ? 10.0f * log10f( d[b].total ) : -300.0f, line );
	}
}


/*
================
SP_TracerScene

The tracer's scene of a level's geometry, each triangle with its material's
acoustics (spg_acoustics); NULL without triangles. The field test's, and
the rooms' (snd_sp_room.c, #216).
================
*/
trScene_t *SP_TracerScene( const spGeometry_t *geom ) {
	float absorption[SP_NUM_MATERIALS][SND_BANDS], scattering[SP_NUM_MATERIALS];
	int i, b;

	if ( !geom )
		return NULL;
	for ( i = 0; i < SP_NUM_MATERIALS; i++ ) {
		for ( b = 0; b < SND_BANDS; b++ )
			absorption[i][b] = spg_acoustics[i].absorption[b];
		scattering[i] = spg_acoustics[i].scattering;
	}
	return TR_BuildScene( (const vec3_t *)geom->verts, (const int (*)[3])geom->tris, geom->materials, geom->numTris,
		(const float (*)[SND_BANDS])absorption, scattering, SP_NUM_MATERIALS );
}


/*
================
The movers' scene (#273)

The inline models (#229) as the tracer's second scene (TR_TraceOver), where
a pose set puts them, as the early fill has them (#230). Placed anew only
when the poses change.
================
*/
void SP_MoverSceneFree( spMoverScene_t *ms ) {
	SP_FreeGeometry( ms->models );
	free( ms->geom.verts );
	free( ms->geom.tris );
	free( ms->geom.materials );
	TR_FreeScene( &ms->scene );
	Com_Memset( ms, 0, sizeof( *ms ) );
}


void SP_MoverSceneSet( spMoverScene_t *ms, const spGeometry_t *geom ) {
	int numVerts = 0, numTris;
	SP_MoverSceneFree( ms );
	ms->models = SP_CopyModels( geom );
	numTris = SP_ModelTris( ms->models, &numVerts );
	if ( !numTris ) {
		SP_FreeGeometry( ms->models );
		ms->models = NULL;
		return;
	}
	ms->geom.verts = malloc( numVerts * sizeof( *ms->geom.verts ) );
	ms->geom.tris = malloc( numTris * sizeof( *ms->geom.tris ) );
	ms->geom.materials = malloc( numTris * sizeof( *ms->geom.materials ) );
	if ( !ms->geom.verts || !ms->geom.tris || !ms->geom.materials )
		SP_MoverSceneFree( ms );
}


qboolean SP_MoverScenePlace( spMoverScene_t *ms, const spPoseSet_t *poses ) {
	const int64_t t0 = Sys_Microseconds();
	if ( !ms->models )
		return qfalse;
	if ( ms->placed && !memcmp( poses, &ms->poses, SP_POSESET_BYTES( poses ) ) )
		return qfalse;
	TR_FreeScene( &ms->scene );
	ms->geom.numTris = SP_PlaceModels( ms->models, poses, ms->geom.verts, ms->geom.tris, ms->geom.materials );
	if ( ms->geom.numTris )
		ms->scene = SP_TracerScene( &ms->geom );
	Com_Memcpy( &ms->poses, poses, SP_POSESET_BYTES( poses ) );
	ms->placed = qtrue;
	ms->moved++;
	ms->us += Sys_Microseconds() - t0;
	return qtrue;
}


/*
The early part's order-3 field (#344), its terms summed over the first
SP_FIELD_EARLY3_BINS bins, per band, over channel 0's (so term 0 is 1, and
terms 1 to 3, Y Z X, are the energy's mean direction over sqrt(3)), with
the energy in dB: the tracer's and Steam Audio's alike, in the tracer's
convention (world axes)
*/
#define SP_FIELD_EARLY3_BINS	10

static void SP_FieldEarly3Print( const char *who, const float *terms[SND_BANDS][16] ) {
	int b, c;
	for ( b = 0; b < SND_BANDS; b++ ) {
		char line[512];
		int len = 0;
		float sum[16];
		for ( c = 0; c < 16; c++ ) {
			int k;
			sum[c] = 0.0f;
			for ( k = 0; k < SP_FIELD_EARLY3_BINS; k++ )
				sum[c] += terms[b][c][k];
		}
		line[0] = '\0';
		for ( c = 0; c < 16; c++ )
			len += Com_sprintf( line + len, sizeof( line ) - len, " %.4f", sum[0] > 0.0f ? sum[c] / sum[0] : 0.0f );
		Com_Printf( "reflectiontest: %s early order 3 band %i: %.2f dB:%s\n", who, b,
			sum[0] > 0.0f ? 10.0f * log10f( sum[0] / TR_Y00 ) : -300.0f, line );
	}
}


/*
================
SP_FieldTest

map: the level loaded ("" for none). rays, bounces, duration and order as
the live reflections'. Main thread; the trace itself on a worker.
================
*/
void SP_FieldTest( const char *map, const vec3_t listener, vec3_t axis[3], const vec3_t source,
		int rays, int bounces, float duration, int order ) {
	trField_t fields[SP_REFL_SLOTS];
	const float *energy[SND_BANDS];
	float omni[SND_BANDS][SPH_ENERGY_BINS];
	spGeometry_t *geom;
	trScene_t *scene;
	spMoverScene_t movers;
	spPoseSet_t poses;
	sphEnergyTest_t *sa;
	int64_t t0, buildUs, us[3][ARRAY_LEN( sp_fieldCounts )], casts = 0;
	unsigned hash[3][ARRAY_LEN( sp_fieldCounts )];
	int threads[3];
	qboolean worker = qtrue, same = qtrue;
	int i, b, n, t;

	geom = map[0] ? SP_LoadMapGeometry( map ) : NULL;
	if ( !geom ) {
		Com_Printf( "reflectiontest: tracer: no level geometry\n" );
		return;
	}
	t0 = Sys_Microseconds();
	scene = SP_TracerScene( geom );
	buildUs = Sys_Microseconds() - t0;
	// the movers where they are now, for the second trace
	Com_Memset( &movers, 0, sizeof( movers ) );
	SP_MoverSceneSet( &movers, geom );
	SP_MoverPoses( &poses );
	SP_MoverScenePlace( &movers, &poses );
	SP_FreeGeometry( geom );
	if ( !scene ) {
		Com_Printf( "reflectiontest: tracer: no triangles\n" );
		SP_MoverSceneFree( &movers );
		return;
	}

	duration = Com_Clamp( TR_BIN_SECONDS, SPH_ENERGY_BINS * TR_BIN_SECONDS, duration );
	order = Com_Clamp( 0, TR_MAX_ORDER, order );
	Com_Memset( fields, 0, sizeof( fields ) );
	for ( i = 0; i < SP_REFL_SLOTS; i++ ) {
		if ( !TR_FieldAlloc( &fields[i], order, duration ) ) {
			Com_Printf( "reflectiontest: tracer: out of memory\n" );
			for ( n = 0; n < i; n++ )
				TR_FieldFree( &fields[n] );
			TR_FreeScene( &scene );
			SP_MoverSceneFree( &movers );
			return;
		}
	}

	// on the machine's workers, Steam Audio's 2 and one; the largest count
	// first, and last the one source on one, whose fields are printed
	threads[0] = TR_DefaultThreads();
	threads[1] = 2;
	threads[2] = 1;
	sp_fieldJob.scene = scene;
	sp_fieldJob.over = NULL;		// the world's alone, as Steam Audio's scene is
	sp_fieldJob.set.rays = rays;
	sp_fieldJob.set.bounces = bounces;
	sp_fieldJob.set.duration = duration;
	sp_fieldJob.set.order = order;
	sp_fieldJob.set.minDistance = 1.0f;		// Steam Audio's irradianceMinDistance, as the engine gives it
	sp_fieldJob.set.seed = SP_FIELD_SEED;
	sp_fieldJob.set.air[0] = TR_AIR_LOW;		// Steam Audio's, as its response has
	sp_fieldJob.set.air[1] = TR_AIR_MID;
	sp_fieldJob.set.air[2] = TR_AIR_HIGH;
	VectorCopy( listener, sp_fieldJob.listener );
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		VectorCopy( source, sp_fieldJob.sources[i] );
	sp_fieldJob.fields = fields;
	for ( t = 0; t < ARRAY_LEN( threads ); t++ ) {
		sp_fieldJob.set.threads = threads[t];
		for ( n = ARRAY_LEN( sp_fieldCounts ) - 1; n >= 0; n-- ) {
			sp_fieldJob.numSources = sp_fieldCounts[n];
			worker &= SP_FieldRun();
			us[t][n] = sp_fieldJob.stats.us;
			hash[t][n] = SP_FieldHash( fields, sp_fieldCounts[n] );
			if ( n == 0 )
				casts = sp_fieldJob.stats.casts;
			if ( t == 0 )
				threads[0] = sp_fieldJob.stats.threads;
			if ( hash[t][n] != hash[0][n] )
				same = qfalse;
		}
	}
	Com_Printf( "reflectiontest: tracer: %i rays, %i bounces, %.2f s, order %i, %i triangles: %.2f ms for 1 source, "
		"%.2f ms for %i, %.2f ms for %i, on %i threads from %s (on %i: %.2f / %.2f / %.2f ms; on %i: %.2f / %.2f / %.2f ms; "
		"the same fields on each: %s, hash %08x for 1 source) (%.0f rays and shadow rays for 1, %i hits); "
		"scene %.0f kB built in %.1f ms, field %.1f kB a source\n",
		rays, bounces, duration, order, TR_SceneTris( scene ), us[0][0] / 1000.0, us[0][1] / 1000.0, sp_fieldCounts[1],
		us[0][2] / 1000.0, sp_fieldCounts[2], threads[0], worker ? "a worker" : "the main thread",
		threads[1], us[1][0] / 1000.0, us[1][1] / 1000.0, us[1][2] / 1000.0,
		threads[2], us[2][0] / 1000.0, us[2][1] / 1000.0, us[2][2] / 1000.0, same ? "yes" : "no", hash[0][0], (double)casts,
		sp_fieldJob.stats.hits, TR_SceneBytes( scene ) / 1024.0, buildUs / 1000.0, TR_FieldBytes( &fields[0] ) / 1024.0 );
	for ( b = 0; b < SND_BANDS; b++ ) {
		TR_FieldOmni( &fields[0], b, omni[b] );
		energy[b] = omni[b];
	}
	SP_FieldPrint( "tracer", energy, fields[0].bins, TR_BIN_SECONDS );
	if ( order == 3 && fields[0].bins >= SP_FIELD_EARLY3_BINS ) {
		const float *terms[SND_BANDS][16];
		int c;
		for ( b = 0; b < SND_BANDS; b++ )
			for ( c = 0; c < 16; c++ )
				terms[b][c] = &TR_FIELD( &fields[0], c, b, 0 );
		SP_FieldEarly3Print( "tracer", terms );
	}

	// with the movers (#273), as the rooms' fields trace them: one source on
	// each thread count, against the world's alone
	if ( movers.scene ) {
		trDecay_t world[SND_BANDS], with[SND_BANDS];
		unsigned moverHash[ARRAY_LEN( threads )];
		qboolean moverSame = qtrue;
		for ( b = 0; b < SND_BANDS; b++ )
			TR_Decay( omni[b], fields[0].bins, TR_BIN_SECONDS, &world[b] );
		sp_fieldJob.over = movers.scene;
		sp_fieldJob.numSources = 1;
		for ( t = 0; t < ARRAY_LEN( threads ); t++ ) {
			sp_fieldJob.set.threads = threads[t];
			SP_FieldRun();
			us[t][0] = sp_fieldJob.stats.us;
			moverHash[t] = SP_FieldHash( fields, 1 );
			moverSame &= moverHash[t] == moverHash[0];
		}
		for ( b = 0; b < SND_BANDS; b++ ) {
			TR_FieldOmni( &fields[0], b, omni[b] );
			TR_Decay( omni[b], fields[0].bins, TR_BIN_SECONDS, &with[b] );
		}
#define SP_FIELD_DB( x ) ( (x) > 0.0f ? 10.0f * log10f( x ) : -300.0f )
		Com_Printf( "reflectiontest: tracer with the movers: %i placed, %i triangles: %.2f / %.2f / %.2f ms for 1 source on %i / %i / %i threads; "
			"the same fields on each: %s, hash %08x; energy per band %.2f %.2f %.2f dB, the world's alone %.2f %.2f %.2f dB\n",
			poses.num, TR_SceneTris( movers.scene ), us[0][0] / 1000.0, us[1][0] / 1000.0, us[2][0] / 1000.0, threads[0], threads[1], threads[2],
			moverSame ? "yes" : "no", moverHash[0], SP_FIELD_DB( with[0].total ), SP_FIELD_DB( with[1].total ), SP_FIELD_DB( with[2].total ),
			SP_FIELD_DB( world[0].total ), SP_FIELD_DB( world[1].total ), SP_FIELD_DB( world[2].total ) );
#undef SP_FIELD_DB
		sp_fieldJob.over = NULL;
	}
	for ( i = 0; i < SP_REFL_SLOTS; i++ )
		TR_FieldFree( &fields[i] );
	TR_FreeScene( &scene );
	SP_MoverSceneFree( &movers );

	// Steam Audio's, at the same places
	if ( !sp_reflActive )
		return;
	sa = malloc( sizeof( *sa ) );
	if ( sa && SPH_ReflectionsEnergyTest( listener, axis, source, sa ) ) {
		Com_Printf( "reflectiontest: steamaudio: %i rays, %i bounces, %.2f s, order %i: %.2f ms for %i sources on %i threads; "
			"reverb times %s\n", sa->rays, sa->bounces, sa->duration, sa->order, sa->simUs / 1000.0, sa->sources, sa->threads,
			sa->reverbTimes[0] > 0.0f ? va( "%.3f %.3f %.3f s", sa->reverbTimes[0], sa->reverbTimes[1], sa->reverbTimes[2] )
			: "none (it reports them for its parametric and hybrid tails only)" );
		Com_Printf( "reflectiontest: steamaudio: simulation alone: %.2f / %.2f / %.2f ms for 1 / 4 / 32 sources on %i threads, "
			"%.2f / %.2f / %.2f ms on %i\n", sa->timedUs[0][0] / 1000.0, sa->timedUs[0][1] / 1000.0, sa->timedUs[0][2] / 1000.0,
			sa->timedThreads[0], sa->timedUs[1][0] / 1000.0, sa->timedUs[1][1] / 1000.0, sa->timedUs[1][2] / 1000.0,
			sa->timedThreads[1] );
		Com_Printf( "reflectiontest: steamaudio: fitted to its reconstructor's bands, %.2f%% of the response's energy left; "
			"round trip %.2f dB RMS, %.2f dB at most\n", sa->fitResidual * 100.0f, sa->roundTripRms, sa->roundTripMax );
		for ( b = 0; b < SND_BANDS; b++ )
			energy[b] = sa->energy[b];
		SP_FieldPrint( "steamaudio", energy, sa->bins, sa->binSeconds );
	} else {
		Com_Printf( "reflectiontest: steamaudio: no response\n" );
	}
	free( sa );
	if ( order == 3 ) {
		// its order-3 early part, against the tracer's (#344)
		sphEarlyField_t *ef = malloc( sizeof( *ef ) );
		if ( ef && SPH_ReflectionsEarlyField( listener, axis, source, ( SP_FIELD_EARLY3_BINS + 2 ) * TR_BIN_SECONDS, ef )
			&& ef->bins >= SP_FIELD_EARLY3_BINS ) {
			const float *terms[SND_BANDS][16];
			int c;
			Com_Printf( "reflectiontest: steamaudio early order 3: fitted, %.2f%% of channel 0's energy left; round trip %.2f dB RMS, %.2f dB at most\n",
				ef->fitResidual * 100.0f, ef->roundTripRms, ef->roundTripMax );
			for ( b = 0; b < SND_BANDS; b++ )
				for ( c = 0; c < 16; c++ )
					terms[b][c] = ef->energy[c][b];
			SP_FieldEarly3Print( "steamaudio", terms );
		} else {
			Com_Printf( "reflectiontest: steamaudio early order 3: no response\n" );
		}
		free( ef );
	}
}
