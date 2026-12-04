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
 * snd_sp_image.c -- the image sources (#16) in the spatial backend
 *
 * Three parts, joined as the rest of the backend is (#5):
 * - render side: a positioned voice with image sources holds one of
 *   SP_IMAGE_VOICES image voices, a delay line of its unoccluded send. Each
 *   of the voice's valid paths is a tap on that line: every block its image,
 *   delay, gains and direction are recomputed from the pose (the voice's
 *   position and the listener's), the line is read at the delay with the
 *   fractional delay kernel of #9, split into Steam Audio's three bands and
 *   weighted by the path's, and encoded at its arrival direction into the
 *   bus (the order-5 bus of hoa5, or the order-3 early reflections). No
 *   block convolution, so no latency is added. A tap fades in and out over
 *   s_imageSourceFade ms; its delay glides.
 *   A block's cost goes with its taps, so at most s_imageSourceMaxTaps
 *   render (#190): the loudest. A tap over the limit fades out, and a new
 *   one starts only where a tap has finished, so no block renders more. A
 *   tap whose read lies wholly in its voice's silence is not rendered and
 *   takes no place.
 * - worker: validity. Every s_imageSourceInterval ms it takes the image
 *   voices' positions as the render side last published them, finds each
 *   one's valid paths (IS_Validate: pruning, reflection points, legs on the
 *   bounding volume hierarchy) and publishes them. Never touches the render
 *   side's state; the two meet in two triple buffers, so neither waits.
 * - game side: the level (built from the sound geometry when a map loads),
 *   the settings, s_info.
 */

#include "snd_sp_mixer.h"
#include "snd_sp_image.h"
#include "snd_sinc.h"
#include "snd_air.h"

#define SP_IMAGE_TAPS		( 2 * IS_MAX_PATHS )	// the valid paths and those fading out
#define SP_IMAGE_SPEED		( SND_SPEED_OF_SOUND * SND_UNITS_PER_METRE )	// units per second
#define SP_IMAGE_IDLE		0.25f		// s: a bound image voice not sent to for this long is let go
#define SP_IMAGE_DISPLACED	-1000		// sp->image of a sound whose image voice a louder one took: for a while it takes only a free one
#define SP_IMAGE_DISPLACED_HOLD	1.0f	// s: that while; sp->imageId then holds when it began
#define SP_IMAGE_CLAIM( x )	( ( x ) <= -2 && ( x ) > -2 - SP_IMAGE_VOICES )		// sp->image -2 - j: image voice j fades out for it
#define SP_IMAGE_HOLD		0.05f		// s: an image voice given up is kept this long for the sound it was given up for
#define SP_IMAGE_STEAL		2.0f		// a sound takes the quietest image voice when all are in use and it is this much louder (6 dB, #212)
#define SP_IMAGE_SETTLE		0.01f		// s: a tap's split rings this long on silence before the tap is skipped
#define SP_IMAGE_SEARCH		3			// a source's pairs of faces (order 2) are searched every this many updates
#define SP_IMAGE_KEEP		2.0f		// a playing tap ranks as this much louder, so the taps at the limit don't swap back and forth

typedef struct {
	qboolean	used;
	isPath_t	path;
	qboolean	live;				// in the latest valid set
	qboolean	stale;				// of a level before this one: only fades out
	qboolean	primed;				// the values below are the last block's end
	qboolean	on;					// renders this block: counts against s_imageSourceMaxTaps
	qboolean	muted;				// over s_imageSourceMaxTaps: fades out though live
	qboolean	silent;				// reads only silence this block: not rendered, nor started
	float		rank;				// this block's loudness for the limit
	float		fade;
	float		delay;				// samples after the direct sound, the kernel's SND_FD_HALF included
	float		gain[SND_BANDS];	// fade and bus gain included
	float		sh[AMB_MAX_CHANNELS];
	pthSplit_t	split;
	// air absorption (#15) over the tap's path (#218), with s_airAbsorption: snd_air.c's filters
	float		airPole;			// as the last block ended
	float		airState[2];
	qboolean	airEngaged;			// filters running (state valid)
} spImageTap_t;

typedef struct {
	int				id;				// 0: free
	qboolean		bound;			// a voice sends to it; otherwise it rings out
	qboolean		fed;			// sent to this block
	vec3_t			origin;
	int				pos;			// line index of this block's first sample, below sp_img.lineLen
	int				quiet;			// samples since the last send
	int				age;			// samples sent before this block since the sound began; -1: it began before the voice was taken
	int				takenAt;		// sp_mixtime when it was taken
	qboolean		answered;		// the worker has answered for it
	int				answers;		// the worker's answers for it so far
	float			gain;			// the last send's level, at the end of its block
	qboolean		dirty;			// its line may hold sound (it was stopped before ringing out)
	float			loud;			// the send's level over the distance: the pool goes to the loudest (#212)
	qboolean		stealing;		// given up for a louder sound: its taps fade out, then it is free
	int				heldUntil;		// sp_mixtime: once free, kept this long for the sound it was given up for
	qboolean		held;			// so kept: the sound waiting for it has sp->image -2 - its index
	int				claimant;		// that sound's sp->imageId, set when it was given up for it (#226)
	spImageTap_t	taps[SP_IMAGE_TAPS];
} spImageVoice_t;

// what the render side asks the worker
typedef struct {
	vec3_t		listener;
	int			ids[SP_IMAGE_VOICES];		// 0: none
	vec3_t		origins[SP_IMAGE_VOICES];
	spPoseSet_t	poses;						// the movers' (#229); its first SP_POSESET_BYTES are written
} spImageRequest_t;

// the worker's answer
typedef struct {
	int			levelGen;
	int			ids[SP_IMAGE_VOICES];		// of the request it answers
	isValid_t	valid[SP_IMAGE_VOICES];
	qboolean	checked[SP_IMAGE_VOICES];	// validated in this answer, not copied from the last (#229 item 9)
} spImageResult_t;

// worker statistics, under statLock
typedef struct {
	int			updates;
	int			quick;			// of them, for new sounds alone between updates
	int64_t		us;
	int			usMax;
	isCounts_t	counts;
	// the movers (#229): the updates that placed them anew, the time it took
	int			moved;
	int64_t		placeUs;
	int			placeUsMax;
	isPlaced_t	placed;			// the latest
	int			wakes;			// the worker's wakes, work or not (#336)
	int			sinceMs;		// Sys_Milliseconds when these began
} spImageWorkStats_t;

static struct {
	qboolean		active;			// SP_ImageInit succeeded
	int				rate;
	int				lineLen;		// samples of each line, a power of two
	float			maxDelay;		// samples a tap may lag the direct sound
	float			*lines;			// [SP_IMAGE_VOICES][2 * lineLen]: each sample twice, lineLen apart
	const float		*kernel;		// SND_FracDelayKernel

	// render side
	spImageVoice_t	v[SP_IMAGE_VOICES];
	int				nextId;
	int				levelGen;		// of the taps playing
	const spImageResult_t	*result;		// the latest taken
	int				sends;			// voices that asked for an image voice
	int				refused;		// of those, the ones that found every image voice in use
	int				fullBlocks;		// blocks with every image voice in use
	int				stolen;			// image voices given up for a louder sound
	int				lapsed;			// claims whose voice had gone to another sound (#226)
	qboolean		taken;			// an image voice was taken for a sound this block: the request that names it wakes the worker (#336)
	int				lostId[SP_IMAGE_VOICES];	// the id each had when it was last given up: its sound sees it was displaced
	// in the blocks where a send found no image voice free: the sends' loudness, and that of those with one
	double			loudAll, loudHeld;
	float			blockAll, blockHeld;
	qboolean		blockFull;
	int				dest;			// where the taps go: sp_rs.imageDest, kept while they fade out after it is 0
	float			ranks[SP_IMAGE_VOICES * SP_IMAGE_TAPS];		// scratch for the tap limit
	// the tests (SP_ImageSync): validity on the render side's thread
	const isLevel_t	*syncLevel;
	isSettings_t	syncSettings;
	spImageResult_t	syncResult;
	isQuery_t		syncQuery;

	// the link
	spImageRequest_t	reqBufs[3];
	spTriple_t			reqLink;
	spImageResult_t		resBufs[3];
	spTriple_t			resLink;

	// worker
	sndThread_t		thread;
	qboolean		threadRunning;
	sndAtomic_t		quit;
	sndSignal_t		wake;			// posted for a new sound, a new level and quit (#336)
	sndAtomic_t		asked;			// 1: a request naming a new sound is published and not yet taken; only the ask that sets it posts
	sndMutex_t		workLock;		// held for each pass of the worker's, and to change capture
	qboolean		capture;		// video capture: the render side makes the passes, in step with the mix (#347)
	int				captureLast;	// then: sp_mixtime of the last update of every voice's paths
	qboolean		captureDue;		// and the next pass is one
	isLevel_t		*level;			// worker-owned, or the render side's under capture
	spImageRequest_t	req;		// the latest taken
	qboolean		haveReq;
	int				validIds[SP_IMAGE_VOICES];
	int				searchPhase;	// which sources' pairs of faces are searched this update
	isValid_t		valid[SP_IMAGE_VOICES];
	isQuery_t		query;

	// game side and worker, under lock
	sndMutex_t		lock;
	isLevel_t		*pendingLevel;
	qboolean		levelPending;
	int				levelGenNext;
	isSettings_t	settings;
	int				intervalMs;
	spImageWorkStats_t	stats;
	char			levelDesc[256];
} sp_img;

// the order-3 early reflections in the world frame (SP_ReflectionsOut), when
// that is where the taps go; render side
float			sp_imageEarly[SND_SH_CHANNELS( 3 )][SP_MAX_BLOCK];
qboolean		sp_imageEarlyFed;
qboolean		sp_imageSend = qtrue;		// voices may take image voices: off while a test renders

// the movers' poses as of the latest snapshot, and each model's (#229); render side
spPoseSet_t		sp_moverPoses;
const spPose_t	*sp_moverByModel[SP_MAX_MODELS];


static void SP_ImageStopAll( void );


// =======================================================================
// Worker
// =======================================================================

/*
================
SP_ImageValidate

Every voice's paths, published. onlyNew: between updates, only the sounds
new since the last answer (#212); the others keep their paths as they were.
================
*/
static void SP_ImageValidate( qboolean onlyNew ) {
	spImageResult_t *out = SP_TripleBack( &sp_img.resLink );
	spImageWorkStats_t st;
	isSettings_t settings;
	const int64_t start = Sys_Microseconds();
	int64_t placeUs;
	int i, us;
	qboolean search;

	Snd_Lock( &sp_img.lock );
	settings = sp_img.settings;
	Snd_Unlock( &sp_img.lock );
	Com_Memset( &st, 0, sizeof( st ) );
	// the movers' faces and triangles where the request's poses put them (#229)
	IS_PlaceMovers( sp_img.level, &sp_img.req.poses, &st.placed );
	placeUs = Sys_Microseconds() - start;

	IS_BeginQuery( sp_img.level, &sp_img.query, sp_img.req.listener, settings.vis );
	for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
		out->ids[i] = sp_img.req.ids[i];
		out->checked[i] = qfalse;
		if ( !sp_img.req.ids[i] ) {
			sp_img.validIds[i] = 0;
			out->valid[i].numPaths = 0;
			continue;
		}
		search = ( i + sp_img.searchPhase ) % SP_IMAGE_SEARCH == 0;
		if ( onlyNew && sp_img.validIds[i] == sp_img.req.ids[i] ) {
			out->valid[i] = sp_img.valid[i];
			continue;
		}
		if ( sp_img.validIds[i] != sp_img.req.ids[i] ) {
			// a new sound: no paths to keep valid
			sp_img.validIds[i] = sp_img.req.ids[i];
			sp_img.valid[i].numPaths = 0;
			search = qtrue;
		}
		IS_Validate( sp_img.level, &sp_img.query, &settings, sp_img.req.origins[i], search, &sp_img.valid[i], &st.counts );
		out->valid[i] = sp_img.valid[i];
		out->checked[i] = qtrue;
	}
	out->levelGen = sp_img.levelGenNext;
	SP_TriplePublish( &sp_img.resLink );
	if ( !onlyNew )
		sp_img.searchPhase = ( sp_img.searchPhase + 1 ) % SP_IMAGE_SEARCH;

	us = (int)( Sys_Microseconds() - start );
	Snd_Lock( &sp_img.lock );
	sp_img.stats.updates++;
	sp_img.stats.quick += onlyNew;
	sp_img.stats.us += us;
	sp_img.stats.usMax = MAX( sp_img.stats.usMax, us );
	sp_img.stats.counts.sources += st.counts.sources;
	sp_img.stats.counts.candidates += st.counts.candidates;
	sp_img.stats.counts.pairs += st.counts.pairs;
	sp_img.stats.counts.inside += st.counts.inside;
	sp_img.stats.counts.legs += st.counts.legs;
	sp_img.stats.counts.valid += st.counts.valid;
	sp_img.stats.counts.dropped += st.counts.dropped;
	sp_img.stats.counts.moverPaths += st.counts.moverPaths;
	if ( st.placed.moved ) {
		sp_img.stats.moved++;
		sp_img.stats.placeUs += placeUs;
		sp_img.stats.placeUsMax = MAX( sp_img.stats.placeUsMax, (int)placeUs );
	}
	sp_img.stats.placed = st.placed;
	Snd_Unlock( &sp_img.lock );
}


// a sound in the request the worker hasn't answered for yet
static qboolean SP_ImageNewSound( void ) {
	int i;
	for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
		if ( sp_img.req.ids[i] && sp_img.validIds[i] != sp_img.req.ids[i] )
			return qtrue;
	}
	return qfalse;
}


/*
One pass of the worker's: the level the game side set, the render side's
latest request, and, when an update of every voice's paths is due or the
request names a new sound, the paths published. Returns whether it made
the update that was due. The worker's, under workLock, or the render
side's under capture (SP_ImageCapturePass), when the worker makes none.
*/
static qboolean SP_ImagePass( qboolean due ) {
	const spImageRequest_t *req;
	isLevel_t *old = NULL;

	Snd_Lock( &sp_img.lock );
	if ( sp_img.levelPending ) {
		old = sp_img.level;
		sp_img.level = sp_img.pendingLevel;
		sp_img.pendingLevel = NULL;
		sp_img.levelPending = qfalse;
		sp_img.levelGenNext++;
		Com_Memset( sp_img.validIds, 0, sizeof( sp_img.validIds ) );
	}
	Snd_Unlock( &sp_img.lock );
	IS_FreeLevel( &old );

	// cleared before the take, so a request published after it posts
	// again; one published between the two is taken now, and its post
	// costs one idle pass at most. An exchange, as SP_WorkerTakeAsk's:
	// it reads the render side's last set, so the take sees the request
	// published before it
	Snd_AtomicExchange( &sp_img.asked, 0 );
	req = SP_TripleTake( &sp_img.reqLink );
	if ( req ) {
		sp_img.req = *req;
		sp_img.haveReq = qtrue;
	}
	if ( !sp_img.haveReq || ( !due && !( sp_img.level && SP_ImageNewSound() ) ) )
		return qfalse;
	if ( sp_img.level ) {
		SP_ImageValidate( !due );
	} else {
		// no level: every path fades out
		spImageResult_t *out = SP_TripleBack( &sp_img.resLink );
		Com_Memcpy( out->ids, sp_img.req.ids, sizeof( out->ids ) );
		Com_Memset( out->valid, 0, sizeof( out->valid ) );
		Com_Memset( out->checked, 0, sizeof( out->checked ) );		// not counted as paths going
		out->levelGen = sp_img.levelGenNext;
		SP_TriplePublish( &sp_img.resLink );
	}
	return due;
}


/*
Every s_imageSourceInterval ms the worker checks every voice's paths. In
between it waits on its signal, which the render side posts once it has
published a request that names a new sound (#336). It finds that sound's
paths at once, so a sound's early reflections aren't held back for up to an
interval (#212): those shorter than the wait would miss its attack.

Under video capture it makes no pass: the render side makes them, in step
with the mix (SP_ImageCapturePass).
*/
static void SP_ImageThread( void ) {
	int last = Sys_Milliseconds();
	qboolean due = qtrue;
	Snd_ThreadPreciseWaits();		// its timeout is the next update
	while ( !Snd_AtomicGet( &sp_img.quit ) ) {
		int interval, now, left;

		Snd_Lock( &sp_img.lock );
		sp_img.stats.wakes++;
		interval = sp_img.intervalMs;
		Snd_Unlock( &sp_img.lock );
		Snd_Lock( &sp_img.workLock );
		if ( !sp_img.capture ) {
			now = Sys_Milliseconds();
			if ( now - last >= interval )
				due = qtrue;
			if ( SP_ImagePass( due ) ) {
				last = now;
				due = qfalse;
			}
		}
		Snd_Unlock( &sp_img.workLock );
		// to the next update, unless a new sound, a new level or quit comes
		// first; a wake with none of them finds nothing new and waits again
		left = interval - ( Sys_Milliseconds() - last );
		Snd_SignalWait( &sp_img.wake, MAX( left, 1 ) );
	}
}


/*
Under video capture, the worker's pass on the render side, at the start of
each block: it takes the request the last block published, and its paths
apply in this block. Updates are due every s_imageSourceInterval ms of
sp_mixtime, from the first block of the capture, so a capture sees the same
paths at the same blocks every time (#347).
*/
static void SP_ImageCapturePass( void ) {
	int interval;
	Snd_Lock( &sp_img.lock );
	interval = (int)( (int64_t)sp_img.intervalMs * sp_img.rate / 1000 );
	Snd_Unlock( &sp_img.lock );
	if ( sp_mixtime - sp_img.captureLast >= interval )
		sp_img.captureDue = qtrue;
	if ( SP_ImagePass( sp_img.captureDue ) ) {
		sp_img.captureLast = sp_mixtime;
		sp_img.captureDue = qfalse;
	}
}


// =======================================================================
// Game side
// =======================================================================

/*
================
SP_ImageInit

Before the render side runs: the lines, for taps up to window seconds
behind the direct sound (at most SP_IMAGE_MAX_WINDOW), and the worker.
================
*/
qboolean SP_ImageInit( int rate, float window ) {
	int i;

	SP_ImageShutdown();
	window = MIN( MAX( window, 0.0f ), SP_IMAGE_MAX_WINDOW );
	sp_img.rate = rate;
	sp_img.maxDelay = window * rate;
	for ( sp_img.lineLen = 1024; sp_img.lineLen < (int)ceilf( sp_img.maxDelay ) + SP_MAX_BLOCK + 2 * SND_FD_HALF + 4; sp_img.lineLen *= 2 )
		;
	sp_img.lines = calloc( SP_IMAGE_VOICES * 2 * sp_img.lineLen, sizeof( float ) );
	if ( !sp_img.lines )
		return qfalse;
	sp_img.kernel = SND_FracDelayKernel();
	Com_Memset( sp_img.v, 0, sizeof( sp_img.v ) );
	for ( i = 0; i < SP_IMAGE_VOICES; i++ )
		Com_Memset( sp_img.v[i].taps, 0, sizeof( sp_img.v[i].taps ) );
	sp_img.nextId = 0;
	sp_img.levelGen = 0;
	sp_img.result = NULL;
	sp_img.refused = 0;
	sp_img.sends = 0;
	sp_img.fullBlocks = 0;
	sp_img.stolen = 0;
	sp_img.lapsed = 0;
	sp_img.taken = qfalse;
	sp_img.loudAll = sp_img.loudHeld = 0.0;
	Com_Memset( sp_img.lostId, 0, sizeof( sp_img.lostId ) );
	SP_TripleInit( &sp_img.reqLink, &sp_img.reqBufs[0], &sp_img.reqBufs[1], &sp_img.reqBufs[2] );
	SP_TripleInit( &sp_img.resLink, &sp_img.resBufs[0], &sp_img.resBufs[1], &sp_img.resBufs[2] );
	Com_Memset( sp_img.resBufs, 0, sizeof( sp_img.resBufs ) );
	sp_img.level = sp_img.pendingLevel = NULL;
	sp_img.levelPending = qfalse;
	sp_img.levelGenNext = 1;
	sp_img.haveReq = qfalse;
	Com_Memset( sp_img.validIds, 0, sizeof( sp_img.validIds ) );
	Com_Memset( &sp_img.query, 0, sizeof( sp_img.query ) );
	Com_Memset( &sp_img.stats, 0, sizeof( sp_img.stats ) );
	sp_img.stats.sinceMs = Sys_Milliseconds();
	sp_img.settings.order = 1;
	sp_img.settings.window = window * SP_IMAGE_SPEED;
	sp_img.settings.fromEmission = qtrue;
	sp_img.settings.edge = 8.0f;
	sp_img.settings.maxPaths = 8;
	sp_img.settings.vis = qtrue;
	sp_img.intervalMs = 33;
	Q_strncpyz( sp_img.levelDesc, "no level", sizeof( sp_img.levelDesc ) );
	sp_imageEarlyFed = qfalse;
	sp_imageSend = qtrue;
	sp_img.syncLevel = NULL;
	Com_Memset( &sp_img.syncQuery, 0, sizeof( sp_img.syncQuery ) );

	if ( !Snd_SignalInit( &sp_img.wake ) ) {
		Com_Printf( S_COLOR_YELLOW "image sources: couldn't create the worker's wake signal\n" );
		free( sp_img.lines );
		sp_img.lines = NULL;
		return qfalse;
	}
	Snd_MutexInit( &sp_img.lock );
	Snd_MutexInit( &sp_img.workLock );
	sp_img.capture = qfalse;
	Snd_AtomicSet( &sp_img.quit, 0 );
	Snd_AtomicSet( &sp_img.asked, 0 );
	sp_img.threadRunning = Snd_ThreadStart( &sp_img.thread, SP_ImageThread );
	if ( !sp_img.threadRunning ) {
		Com_Printf( S_COLOR_YELLOW "image sources: couldn't start the worker thread\n" );
		Snd_MutexDestroy( &sp_img.lock );
		Snd_MutexDestroy( &sp_img.workLock );
		Snd_SignalDestroy( &sp_img.wake );
		free( sp_img.lines );
		sp_img.lines = NULL;
		return qfalse;
	}
	sp_img.active = qtrue;
	return qtrue;
}


void SP_ImageShutdown( void ) {
	if ( !sp_img.active )
		return;
	Snd_AtomicSet( &sp_img.quit, 1 );
	Snd_SignalPost( &sp_img.wake );		// it needn't wait out its timeout
	Snd_ThreadJoin( &sp_img.thread );
	sp_img.threadRunning = qfalse;
	Snd_MutexDestroy( &sp_img.lock );
	Snd_MutexDestroy( &sp_img.workLock );
	Snd_SignalDestroy( &sp_img.wake );
	IS_FreeLevel( &sp_img.level );
	IS_FreeLevel( &sp_img.pendingLevel );
	IS_FreeQuery( &sp_img.query );
	IS_FreeQuery( &sp_img.syncQuery );
	free( sp_img.lines );
	sp_img.lines = NULL;
	sp_img.active = qfalse;
	sp_imageEarlyFed = qfalse;
	Com_Memset( sp_imageEarly, 0, sizeof( sp_imageEarly ) );
}


qboolean SP_ImageActive( void ) {
	return sp_img.active;
}


// the level's faces and hierarchy, built here; NULL: no level
void SP_ImageSetLevel( const spGeometry_t *geom, float minArea ) {
	isLevel_t *level;
	if ( !sp_img.active )
		return;
	level = geom ? IS_BuildLevel( geom, minArea ) : NULL;
	Snd_Lock( &sp_img.lock );
	IS_FreeLevel( &sp_img.pendingLevel );
	sp_img.pendingLevel = level;
	sp_img.levelPending = qtrue;
	Q_strncpyz( sp_img.levelDesc, level ? va( "%s: %s", geom->name, IS_DescribeLevel( level ) ) : "no level", sizeof( sp_img.levelDesc ) );
	Snd_Unlock( &sp_img.lock );
	Snd_SignalPost( &sp_img.wake );		// the worker takes it now, not at its next update
	if ( level )
		Com_Printf( "image sources: %s\n", sp_img.levelDesc );
}


void SP_ImageSetSettings( const isSettings_t *settings, int intervalMs ) {
	if ( !sp_img.active )
		return;
	Snd_Lock( &sp_img.lock );
	sp_img.settings = *settings;
	sp_img.settings.window = MIN( sp_img.settings.window, sp_img.maxDelay / sp_img.rate * SP_IMAGE_SPEED );
	sp_img.intervalMs = MAX( intervalMs, 1 );
	Snd_Unlock( &sp_img.lock );
}


float SP_ImageWindow( void ) {
	return sp_img.active ? sp_img.maxDelay / sp_img.rate : 0.0f;
}


/*
Video capture starts or stops (#347). While it runs the worker makes no
pass, and the render side makes them in step with the mix
(SP_ImageCapturePass). The capture starts the worker's state afresh, so it
doesn't depend on when live play's passes fell: no request, every sound
new, the search rotation from its start, an update due at the first block,
and no request or answer left in the links. The level stays, and a level
set and not yet taken is taken at the first block. Game side, with the
render side stopped (SP_StopThread): it waits for a pass under way.
*/
void SP_ImageSetCapture( qboolean capture ) {
	if ( !sp_img.active )
		return;
	Snd_Lock( &sp_img.workLock );
	if ( capture && !sp_img.capture ) {
		SP_TripleTake( &sp_img.reqLink );
		SP_TripleTake( &sp_img.resLink );
		Snd_AtomicSet( &sp_img.asked, 0 );
		sp_img.haveReq = qfalse;
		Com_Memset( sp_img.validIds, 0, sizeof( sp_img.validIds ) );
		sp_img.searchPhase = 0;
		sp_img.captureDue = qtrue;
		sp_img.captureLast = sp_mixtime;
	}
	sp_img.capture = capture;
	Snd_Unlock( &sp_img.workLock );
	if ( !capture )
		Snd_SignalPost( &sp_img.wake );		// the worker takes up its passes now
}


// for s_info: the level, the worker's cost since the last call, the render side's
void SP_ImageDescribe( const spStats_t *st ) {
	spImageWorkStats_t ws;
	isSettings_t s;
	int interval, now;

	if ( !sp_img.active ) {
		Com_Printf( "image sources: off\n" );
		return;
	}
	Snd_Lock( &sp_img.lock );
	now = Sys_Milliseconds();
	ws = sp_img.stats;
	Com_Memset( &sp_img.stats, 0, sizeof( sp_img.stats ) );
	sp_img.stats.sinceMs = now;
	s = sp_img.settings;
	interval = sp_img.intervalMs;
	Com_Printf( "image sources: %s\n", sp_img.levelDesc );
	Snd_Unlock( &sp_img.lock );
	Com_Printf( "image sources: order %i, paths up to %.0f ms %s%s, edge %g units, at most %i paths a source, validated every %i ms\n",
		s.order, s.window / SP_IMAGE_SPEED * 1000.0f, s.fromEmission ? "from the sound's start" : "after the direct sound",
		s.window > 0.0f ? "" : " (none: s_reflectionEarlyTime is 0)", s.edge, s.maxPaths, interval );
	if ( ws.updates )
		Com_Printf( "image sources: since the last s_info, %i validations (%i of them for new sounds alone), mean %.0f us (longest %i us), per validation %.1f sources, "
			"%.0f candidate faces, %.0f pairs of faces, %.0f reflection points inside, %.0f legs, %.1f paths (%.1f past the limit)\n",
			ws.updates, ws.quick, (double)ws.us / ws.updates, ws.usMax, (double)ws.counts.sources / ws.updates,
			(double)ws.counts.candidates / ws.updates, (double)ws.counts.pairs / ws.updates, (double)ws.counts.inside / ws.updates, (double)ws.counts.legs / ws.updates,
			(double)ws.counts.valid / ws.updates, (double)ws.counts.dropped / ws.updates );
	if ( now - ws.sinceMs >= 1000 )		// a shorter window (just after snd_restart) gives no rate worth reading
		Com_Printf( "image sources: the worker woke %i times since the last s_info, %.0f a second\n",
			ws.wakes, ws.wakes * 1000.0 / ( now - ws.sinceMs ) );
	else
		Com_Printf( "image sources: the worker woke %i times since the last s_info\n", ws.wakes );
	if ( ws.updates && ( ws.placed.movers || ws.moved ) )
		Com_Printf( "image sources: movers: %i placed with %i faces that reflect and %i triangles; placed anew in %i validations, mean %.0f us (longest %i us); "
			"%.1f paths a validation off their faces\n",
			ws.placed.movers, ws.placed.faces, ws.placed.tris, ws.moved, ws.moved ? (double)ws.placeUs / ws.moved : 0.0, ws.placeUsMax,
			(double)ws.counts.moverPaths / ws.updates );
	if ( st->imageRefused )
		Com_Printf( "image sources: in the blocks where a sound found none free, the sounds with an image voice carried %.1f%% of the sends' loudness; %i image voices given up for a louder sound (6 dB or more), %i claims on one found it gone to another sound\n",
			st->imageLoudShare * 100.0f, st->imageStolen, st->imageLapsed );
	if ( st->imageBlocks )
		Com_Printf( "image sources: render %.2f us per block, %.4f%% of a core (%i blocks), %.1f voices and %.1f taps a block; %i of %i voices found no free image voice, every one in use in %i blocks\n",
			(double)st->imageUs / st->imageBlocks, (double)st->imageUs / st->imageBlocks * sp_img.rate / sp_block * 1e-4, st->imageBlocks,
			(double)st->imageVoices / st->imageBlocks, (double)st->imageTaps / st->imageBlocks, st->imageRefused, st->imageAsked, st->imageFull );
	if ( st->imageBlocks )
		Com_Printf( "image sources: at most %i taps in a block (s_imageSourceMaxTaps %i); the limit held taps back in %i blocks, "
			"%.2f taps a block fading out for it; %.1f taps a block not rendered as their sound had stopped\n",
			st->imageTapsMax, Cvar_VariableIntegerValue( "s_imageSourceMaxTaps" ), st->imageCapped, (double)st->imageMuted / st->imageBlocks, (double)st->imageSilent / st->imageBlocks );
	if ( st->imageAnswers && st->imageBlocks ) {
		const double seconds = (double)st->imageBlocks * sp_block / sp_img.rate;
		Com_Printf( "image sources: paths coming and going (s_imageSourceEdge %g): %.1f appeared and %.1f went a second, over %i answers for sounds already answered; "
			"of the paths before an answer, %.1f%% held\n", s.edge, st->imageAppeared / seconds, st->imageWent / seconds, st->imageAnswers,
			st->imageHeld + st->imageWent ? 100.0 * st->imageHeld / ( st->imageHeld + st->imageWent ) : 100.0 );
	}
	if ( st->imageFirst )
		Com_Printf( "image sources: a new sound's first paths came %.1f ms after its first send on average, %.1f ms at most (%i sounds)\n",
			(double)st->imageFirstFrames / st->imageFirst * 1000.0 / sp_img.rate, st->imageFirstMax * 1000.0 / sp_img.rate, st->imageFirst );
}


int SP_ImageTestPaths( const isLevel_t *level, const vec3_t listener, const vec3_t source, isCounts_t *counts ) {
	isSettings_t settings;
	isQuery_t query;
	isValid_t valid;
	Com_Memset( counts, 0, sizeof( *counts ) );
	if ( !sp_img.active || !level )
		return 0;
	Snd_Lock( &sp_img.lock );
	settings = sp_img.settings;
	Snd_Unlock( &sp_img.lock );
	Com_Memset( &query, 0, sizeof( query ) );
	valid.numPaths = 0;
	IS_BeginQuery( level, &query, listener, settings.vis );
	IS_Validate( level, &query, &settings, source, qtrue, &valid, counts );
	IS_FreeQuery( &query );
	return valid.numPaths;
}


void SP_ImageSync( const isLevel_t *level, const isSettings_t *settings ) {
	if ( !sp_img.active )
		return;
	SP_ImageStopAll();
	sp_img.syncLevel = level;
	if ( settings ) {
		sp_img.syncSettings = *settings;
	} else {
		Snd_Lock( &sp_img.lock );
		sp_img.syncSettings = sp_img.settings;
		Snd_Unlock( &sp_img.lock );
	}
	Com_Memset( &sp_img.syncResult, 0, sizeof( sp_img.syncResult ) );
	if ( !level )
		IS_FreeQuery( &sp_img.syncQuery );
}


// =======================================================================
// Render side
// =======================================================================

void SP_SetMoverPoses( const spPoseSet_t *set ) {
	int i;
	for ( i = 0; i < sp_moverPoses.num; i++ )
		sp_moverByModel[sp_moverPoses.pose[i].model] = NULL;
	Com_Memcpy( &sp_moverPoses, set, SP_POSESET_BYTES( set ) );
	for ( i = 0; i < sp_moverPoses.num; i++ ) {
		const spPose_t *p = &sp_moverPoses.pose[i];
		if ( p->model <= 0 || p->model >= SP_MAX_MODELS ) {
			// none of ours: out of the set
			sp_moverPoses.pose[i--] = sp_moverPoses.pose[--sp_moverPoses.num];
			continue;
		}
		if ( !sp_moverByModel[p->model] )
			sp_moverByModel[p->model] = p;
	}
}


static float *SP_ImageLine( int voice ) {
	return sp_img.lines + voice * 2 * sp_img.lineLen;
}

// a free image voice still kept for the sound it was given up for
static qboolean SP_ImageHeld( const spImageVoice_t *v ) {
	return !v->id && v->held && (unsigned)v->heldUntil - (unsigned)sp_mixtime <= (unsigned)( SP_IMAGE_HOLD * sp_img.rate );
}


/*
================
SP_ImageSendBlock

A voice's block of unoccluded sound into its image voice (taking one if it
has none), scaled from g0 to g1 across the block. sp: the voice's spatial
state, for its position and its hold on the image voice. fresh: the
sound's first block; an image voice taken for it has only silence before
it, so it starts at the send's level rather than fading in over the block,
and keeps count of the sound's age so its taps can start whole (#212).
================
*/
void SP_ImageSendBlock( spSpatial_t *sp, const float *src, float level, qboolean fresh ) {
	spImageVoice_t *v;
	float *line, g0, dg;
	int i;

	if ( !sp_img.active || !sp_imageSend || !sp_rs.imageDest || sp->headLocked )
		return;
	if ( sp->image > 0 && sp_img.v[sp->image - 1].id == sp->imageId && sp_img.v[sp->image - 1].bound ) {
		v = &sp_img.v[sp->image - 1];
		if ( level == 0.0f && v->gain == 0.0f )
			return;		// silent: not fed, so an idle voice lets the image voice go
	} else {
		// its claim on the image voice given up for it, if that voice is still
		// its: once free and taken by another, it may be given up again for a
		// third sound (#226)
		const int claim = SP_IMAGE_CLAIM( sp->image ) && sp_img.v[-2 - sp->image].claimant == sp->imageId ? -2 - sp->image : -1;
		if ( level == 0.0f )
			return;
		if ( SP_IMAGE_CLAIM( sp->image ) && claim < 0 ) {
			sp_img.lapsed++;
			sp->image = -1;		// asks afresh, already counted
		}
		if ( sp->image > 0 ) {
			// it lost its image voice: to a louder sound, it takes for a while
			// only a free one, so one loud sound displaces one quiet one and
			// not a chain of them; let go when idle (or the pool was reset), it
			// asks afresh
			if ( sp_img.lostId[sp->image - 1] == sp->imageId ) {
				sp->image = SP_IMAGE_DISPLACED;
				sp->imageId = sp_mixtime;
			} else {
				sp->image = 0;
			}
		}
		// counted once a voice: image -1 is a voice already refused
		if ( sp->image >= 0 )
			sp_img.sends++;
		// the one kept for it first, then any free one not kept for another
		if ( claim >= 0 && !sp_img.v[claim].id ) {
			i = claim;
		} else {
			for ( i = 0; i < SP_IMAGE_VOICES && ( sp_img.v[i].id || SP_ImageHeld( &sp_img.v[i] ) ); i++ )
				;
			if ( claim >= 0 && i < SP_IMAGE_VOICES ) {
				sp_img.v[claim].held = qfalse;		// it took another: not kept for it, now or once faded
				sp_img.v[claim].claimant = 0;
			}
		}
		if ( i == SP_IMAGE_VOICES ) {
			// every one in use: the pool goes to the loudest (#212)
			const float loud = level * IS_DistanceGain( Distance( sp->origin, sp_listener.origin ) );
			spImageVoice_t *quiet = NULL;
			sp_img.blockAll += loud;
			sp_img.blockFull = qtrue;
			if ( claim >= 0 ) {
				if ( sp_img.v[claim].id && sp_img.v[claim].stealing )
					return;		// still fading out for it
				sp->image = -1;		// its claim lapsed: it asks again below
			}
			if ( sp->image == SP_IMAGE_DISPLACED ) {
				if ( (unsigned)sp_mixtime - (unsigned)sp->imageId < (unsigned)( SP_IMAGE_DISPLACED_HOLD * sp_img.rate ) )
					return;
				sp->image = -1;
			}
			if ( sp->image >= 0 )
				sp_img.refused++;
			for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
				if ( sp_img.v[i].id && !sp_img.v[i].stealing && ( !quiet || sp_img.v[i].loud < quiet->loud ) )
					quiet = &sp_img.v[i];
			}
			if ( quiet && quiet->loud * SP_IMAGE_STEAL < loud ) {
				// its taps fade out (SP_MixImages); its sound, if it still
				// plays, finds it gone and is displaced
				sp_img.lostId[quiet - sp_img.v] = quiet->id;
				quiet->stealing = qtrue;
				quiet->bound = qfalse;
				sp_img.stolen++;
				if ( ++sp_img.nextId <= 0 )
					sp_img.nextId = 1;
				quiet->claimant = sp_img.nextId;
				sp->image = -2 - (int)( quiet - sp_img.v );
				sp->imageId = quiet->claimant;
				return;
			}
			sp->image = -1;
			return;
		}
		v = &sp_img.v[i];
		if ( v->dirty )
			Com_Memset( SP_ImageLine( i ), 0, 2 * sp_img.lineLen * sizeof( float ) );		// after SP_ImageStopAll, or a voice given up (#212): about 10 us
		{
			// its line keeps its place: the stretch before it was zeroed as it
			// rang out (longer than any tap's read), so a new sound's taps read
			// silence there, not the last sound's (or the whole line was cleared)
			const int pos = v->pos;
			Com_Memset( v, 0, sizeof( *v ) );
			v->pos = pos;
		}
		if ( ++sp_img.nextId <= 0 )
			sp_img.nextId = 1;
		v->id = sp_img.nextId;
		v->bound = qtrue;
		// fades in over its first block, unless the sound starts here: then
		// there's only the line's silence before it, as for the direct sound
		v->gain = fresh ? level : 0.0f;
		v->age = fresh ? 0 : -1;
		v->takenAt = sp_mixtime;
		sp_img.taken = qtrue;
		sp->image = i + 1;
		sp->imageId = v->id;
	}
	g0 = v->gain;
	dg = ( level - g0 ) / sp_block;
	VectorCopy( sp->origin, v->origin );
	line = SP_ImageLine( v - sp_img.v );
	if ( v->fed ) {
		// a second send this block (never from the mixer): add to it
		for ( i = 0; i < sp_block; i++ ) {
			const int k = ( v->pos + i ) & ( sp_img.lineLen - 1 );
			line[k] += src[i] * ( g0 + dg * ( i + 1 ) );
			line[k + sp_img.lineLen] = line[k];
		}
		return;
	}
	for ( i = 0; i < sp_block; i++ ) {
		const int k = ( v->pos + i ) & ( sp_img.lineLen - 1 );
		line[k] = line[k + sp_img.lineLen] = src[i] * ( g0 + dg * ( i + 1 ) );
	}
	v->gain = level;
	v->loud = level * IS_DistanceGain( Distance( sp->origin, sp_listener.origin ) );
	sp_img.blockAll += v->loud;
	sp_img.blockHeld += v->loud;
	v->fed = qtrue;
	v->quiet = 0;
}


// every image voice stops at once (their lines are cleared when next taken)
static void SP_ImageStopAll( void ) {
	int i;
	for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
		if ( sp_img.v[i].id )
			sp_img.v[i].dirty = qtrue;
		sp_img.v[i].id = 0;
		sp_img.v[i].held = sp_img.v[i].stealing = qfalse;
	}
}


// the voice stopped: its image voice rings out
void SP_ImageRelease( spSpatial_t *sp ) {
	if ( sp->image > 0 && sp_img.v[sp->image - 1].id == sp->imageId )
		sp_img.v[sp->image - 1].bound = qfalse;
	if ( SP_IMAGE_CLAIM( sp->image ) && sp_img.v[-2 - sp->image].claimant == sp->imageId ) {
		sp_img.v[-2 - sp->image].claimant = 0;		// kept for no one
		sp_img.v[-2 - sp->image].held = qfalse;
	}
	sp->image = 0;
	sp->imageId = 0;
}


// the worker's latest paths into the voices' taps: new paths start silent
// and fade in, paths no longer valid fade out
static void SP_ImageApplyResult( const spImageResult_t *res ) {
	int i, k, t;
	qboolean again, was[SP_IMAGE_TAPS], newLevel = qfalse;

	if ( res->levelGen != sp_img.levelGen ) {
		// another level: what plays fades out, and no new path takes it over
		for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
			for ( t = 0; t < SP_IMAGE_TAPS; t++ ) {
				sp_img.v[i].taps[t].live = qfalse;
				sp_img.v[i].taps[t].stale = qtrue;
			}
		}
		sp_img.levelGen = res->levelGen;
		newLevel = qtrue;		// its paths all new: not counted as coming and going
	}
	for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
		spImageVoice_t *v = &sp_img.v[i];
		const isValid_t *valid = &res->valid[i];
		if ( !v->id || v->stealing || res->ids[i] != v->id )
			continue;		// not answered yet
		if ( !v->answered && v->age >= 0 ) {
			// a new sound's wait for its paths (one taken mid-sound has none to keep)
			const int wait = sp_mixtime - v->takenAt;
			v->answered = qtrue;
			sp_stats.imageFirst++;
			sp_stats.imageFirstFrames += wait;
			sp_stats.imageFirstMax = MAX( sp_stats.imageFirstMax, wait );
		}
		again = v->answers++ > 0 && res->checked[i] && !newLevel;
		for ( t = 0; t < SP_IMAGE_TAPS; t++ ) {
			was[t] = v->taps[t].live;
			v->taps[t].live = qfalse;
		}
		for ( k = 0; k < valid->numPaths; k++ ) {
			const isPath_t *p = &valid->paths[k];
			spImageTap_t *free = NULL, *tap = NULL;
			for ( t = 0; t < SP_IMAGE_TAPS; t++ ) {
				spImageTap_t *x = &v->taps[t];
				if ( !x->used ) {
					if ( !free )
						free = x;
					continue;
				}
				if ( !x->stale && x->path.order == p->order && !memcmp( x->path.face, p->face, p->order * sizeof( p->face[0] ) ) ) {
					tap = x;
					break;
				}
			}
			if ( !tap ) {
				if ( !free )
					continue;
				tap = free;
				Com_Memset( tap, 0, sizeof( *tap ) );
				tap->used = qtrue;
				PTH_InitSplit( &tap->split, (float)sp_img.rate );
			}
			tap->path = *p;
			tap->live = qtrue;
		}
		if ( again ) {
			// paths coming and going for a sound already answered (#229 item 9)
			sp_stats.imageAnswers++;
			for ( t = 0; t < SP_IMAGE_TAPS; t++ ) {
				if ( was[t] && v->taps[t].live )
					sp_stats.imageHeld++;
				else if ( was[t] )
					sp_stats.imageWent++;
				else if ( v->taps[t].live )
					sp_stats.imageAppeared++;
			}
		}
	}
}


// a tap stops rendering: a path no longer valid is let go; a valid one
// waits, silent, to be heard again, and then starts afresh
static void SP_ImageTapOff( spImageTap_t *tap ) {
	tap->on = qfalse;
	tap->muted = qfalse;
	tap->primed = qfalse;
	tap->fade = 0.0f;
	tap->split.lp1 = tap->split.lp2 = 0.0f;
	if ( !tap->live )
		tap->used = qfalse;
}


// the k-th largest of a[0..n-1] (k from 1 to n); reorders a
static float SP_ImageKth( float *a, int n, int k ) {
	int lo = 0, hi = n - 1;
	k--;
	while ( lo < hi ) {
		const float pivot = a[( lo + hi ) >> 1];
		int i = lo, j = hi;
		while ( i <= j ) {
			while ( a[i] > pivot )
				i++;
			while ( a[j] < pivot )
				j--;
			if ( i <= j ) {
				const float t = a[i];
				a[i] = a[j];
				a[j] = t;
				i++;
				j--;
			}
		}
		if ( k <= j )
			hi = j;
		else if ( k >= i )
			lo = i;
		else
			break;
	}
	return a[k];
}


/*
================
SP_ImageTapSilent

Whether all of this block's read of the tap, and the split's ringing before
it, lies in the voice's silence: the last v->quiet samples of its line.
================
*/
static qboolean SP_ImageTapSilent( const spImageTap_t *tap, const spImageVoice_t *v ) {
	vec3_t image;
	float delay;
	IS_PathImage( &tap->path, v->origin, image );
	delay = ( Distance( image, sp_listener.origin ) - Distance( v->origin, sp_listener.origin ) ) / SP_IMAGE_SPEED * sp_img.rate;
	delay = MAX( delay, tap->primed ? tap->delay : 0.0f ) + sp_block;		// it glides at most a block a block
	return v->quiet >= delay + sp_block + 2 * SND_FD_HALF + SP_IMAGE_SETTLE * sp_img.rate;
}


/*
================
SP_ImageSplit

x into Steam Audio's three bands, weighted by gains gliding from g by dg a
sample, summed back into x. PTH_Split's arithmetic exactly, with its two
recursions in registers and the weighting in a loop of its own that
vectorises (#190).
================
*/
static void SP_ImageSplit( pthSplit_t *split, float *__restrict x, const float *g, const float *dg, int n ) {
	float lo[SP_MAX_BLOCK], mid[SP_MAX_BLOCK];
	const float a1 = split->a1, a2 = split->a2;
	const float g0 = g[0], g1 = g[1], g2 = g[2], dg0 = dg[0], dg1 = dg[1], dg2 = dg[2];
	float lp1 = split->lp1, lp2 = split->lp2;
	int i;

	for ( i = 0; i < n; i++ ) {
		lp1 += a1 * ( x[i] - lp1 );
		lp2 += a2 * ( ( x[i] - lp1 ) - lp2 );
		lo[i] = lp1;
		mid[i] = lp2;
	}
	// on silence the recursions decay into denormals and stay there (lp1 ends
	// a few steps above zero, its step rounding to nothing), which some
	// processors take a hundred times longer over: below any sound, flush them
	split->lp1 = fabsf( lp1 ) < 1e-20f ? 0.0f : lp1;
	split->lp2 = fabsf( lp2 ) < 1e-20f ? 0.0f : lp2;
	for ( i = 0; i < n; i++ ) {
		const float rest = x[i] - lo[i];
		x[i] = ( g0 + dg0 * (float)( i + 1 ) ) * lo[i] + ( g1 + dg1 * (float)( i + 1 ) ) * mid[i] + ( g2 + dg2 * (float)( i + 1 ) ) * ( rest - mid[i] );
	}
}


/*
================
SP_ImageEncode

out += x times a gain gliding from a by da a sample. A function of its own,
with both arrays restrict, so that GCC vectorises it as Clang does (#190).
================
*/
static void SP_ImageEncode( float *__restrict out, const float *__restrict x, float a, float da, int n ) {
	int i;
	for ( i = 0; i < n; i++ )
		out[i] += x[i] * ( a + da * (float)( i + 1 ) );
}


/*
================
SP_ImageRenderTap

One block of a tap into bus (channels of the bus's order, n samples each).
in: the voice's line at this block's first sample. axis: the listener's
(forward, left, up) for a bus in the listener's frame; NULL for one in the
world's.
================
*/
static void SP_ImageRenderTap( spImageTap_t *tap, const float *in, const vec3_t origin, int age, int order, vec3_t axis[3],
	float busGain, float fadeStep, float **bus ) {
	const int n = sp_block, channels = SND_SH_CHANNELS( order );
	float x[SP_MAX_BLOCK], sh[AMB_MAX_CHANNELS], gain[SND_BANDS], g[SND_BANDS], dg[SND_BANDS];
	vec3_t image, d, dir;
	float len, delay, fade, law;
	qboolean whole = qfalse;
	int b, c;

	IS_PathImage( &tap->path, origin, image );
	VectorSubtract( image, sp_listener.origin, d );
	len = VectorLength( d );
	delay = ( len - Distance( origin, sp_listener.origin ) ) / SP_IMAGE_SPEED * sp_img.rate;
	delay = Com_Clamp( 0.0f, sp_img.maxDelay, delay );
	fade = tap->live && !tap->muted ? MIN( tap->fade + fadeStep, 1.0f ) : MAX( tap->fade - fadeStep, 0.0f );
	// a tap starting while its read is still in the silence before the sound
	// began starts whole: the sound itself then brings it in, as it does
	// the direct sound, so a new sound's attack keeps its reflections (#212)
	if ( !tap->primed && tap->fade == 0.0f && tap->live && !tap->muted && age >= 0 && delay >= age + 2 * SND_FD_HALF ) {
		fade = 1.0f;
		whole = qtrue;
	}
	law = IS_DistanceGain( len ) * fade * busGain;
	// the faces' reflection per band, then the early part's tone and
	// strength (#275), which glide in over the block as any change does
	for ( b = 0; b < SND_BANDS; b++ )
		gain[b] = tap->path.gain[b] * law * sp_rs.earlyGain[b];
	if ( axis ) {
		dir[0] = DotProduct( d, axis[0] );
		dir[1] = DotProduct( d, axis[1] );
		dir[2] = DotProduct( d, axis[2] );
	} else {
		VectorCopy( d, dir );
	}
	SND_RealSH( order, dir, sh );
	if ( !tap->primed ) {
		tap->delay = delay;
		Com_Memcpy( tap->sh, sh, sizeof( tap->sh ) );
		if ( whole )
			Com_Memcpy( tap->gain, gain, sizeof( tap->gain ) );		// whole from its first sample (above)
		else
			Com_Memset( tap->gain, 0, sizeof( tap->gain ) );
		tap->airEngaged = qfalse;
		tap->primed = qtrue;
	}
	// the delay glides: at most a block's worth of change a block (a pitch shift of an octave)
	delay = Com_Clamp( tap->delay - n, tap->delay + n, delay );

	// the kernel's latency (SND_FD_HALF) is part of the delay, so a tap is
	// as late after the direct sound as its path is longer, down to that latency
	SND_DelayRead( sp_img.kernel, SND_FD_PHASES, SND_FD_HALF, in, MAX( tap->delay - SND_FD_HALF, 0.0f ), MAX( delay - SND_FD_HALF, 0.0f ), n, x );
	// the air over the tap's whole path (#218): the voice's send comes before
	// its own filter (SP_AirAbsorb), so none of it is taken twice
	if ( sp_rs.airAbsorption ) {
		const float pole = AIR_Pole( len / SND_UNITS_PER_METRE, sp_img.rate );
		AIR_Process( tap->airState, !tap->airEngaged, tap->airEngaged ? tap->airPole : pole, pole, x, n );
		tap->airPole = pole;
		tap->airEngaged = qtrue;
	} else {
		tap->airEngaged = qfalse;
	}
	for ( b = 0; b < SND_BANDS; b++ ) {
		g[b] = tap->gain[b];
		dg[b] = ( gain[b] - g[b] ) / n;
	}
	SP_ImageSplit( &tap->split, x, g, dg, n );
	for ( c = 0; c < channels; c++ )
		SP_ImageEncode( bus[c], x, tap->sh[c], ( sh[c] - tap->sh[c] ) / n, n );

	tap->delay = delay;
	tap->fade = fade;
	Com_Memcpy( tap->gain, gain, sizeof( tap->gain ) );
	Com_Memcpy( tap->sh, sh, channels * sizeof( float ) );
	if ( fade <= 0.0f && ( !tap->live || tap->muted ) )
		SP_ImageTapOff( tap );
}


/*
================
SP_ImageAirTest

For s_imageSourceTest air (#218): white noise through one tap, rendered by
SP_ImageRenderTap into an order-0 bus, once with air absorption off and once
on. The tap is of order 1, off a floor height units under the listener, with
the source at the listener, so that its path is 2 * height units long; its
gains are 1 in every band. frames samples of each into off and on. Main
thread, with the render side stopped (SP_TestBegin), and the image sources
running (SP_ImageInit).
================
*/
qboolean SP_ImageAirTest( float height, int frames, float *off, float *on ) {
	const qboolean airWas = sp_rs.airAbsorption;
	const spListener_t listenerWas = sp_listener;
	const int hist = (int)ceilf( sp_img.maxDelay ) + 2 * SND_FD_HALF + 4;
	const int len = hist + frames + sp_block;
	float *line, *bus[1];
	spImageTap_t tap;
	vec3_t origin;
	int pass, pos, i, b;

	if ( !sp_img.active || !sp_img.kernel || frames <= 0 )
		return qfalse;
	line = calloc( len, sizeof( float ) );
	if ( !line )
		return qfalse;
	{
		unsigned int seed = 0x13579bdu;
		for ( i = 0; i < len; i++ ) {
			seed = seed * 1664525u + 1013904223u;
			line[i] = (float)( (int)( seed >> 8 ) - 0x800000 ) / (float)0x800000;		// white, in [-1, 1)
		}
	}
	VectorSet( origin, 0.0f, 0.0f, height );
	VectorCopy( origin, sp_listener.origin );
	for ( pass = 0; pass < 2; pass++ ) {
		float *out = pass ? on : off;
		Com_Memset( &tap, 0, sizeof( tap ) );
		tap.used = tap.live = tap.on = qtrue;
		tap.fade = 1.0f;
		tap.path.order = 1;
		tap.path.plane[0][2] = 1.0f;		// the floor: normal up, at z = 0
		for ( b = 0; b < SND_BANDS; b++ )
			tap.path.gain[b] = 1.0f;
		sp_rs.airAbsorption = pass;
		Com_Memset( out, 0, frames * sizeof( float ) );
		for ( pos = 0; pos + sp_block <= frames; pos += sp_block ) {
			bus[0] = out + pos;
			SP_ImageRenderTap( &tap, line + hist + pos, origin, -1, 0, NULL, 1.0f, 1.0f, bus );		// a sound already playing: no whole start
		}
	}
	sp_rs.airAbsorption = airWas;
	sp_listener = listenerWas;
	free( line );
	return qtrue;
}


/*
================
SP_MixImages

After the voices' sends of a block: the worker's latest paths, every image
voice's taps into the destination of sp_rs.imageDest (the order-5 bus of
hoa5, in the listener's frame, or sp_imageEarly at order 3 in the world's),
then the voices' positions out to the worker. Render side.
================
*/
void SP_MixImages( srBus_t *hoaBus ) {
	const int64_t start = Sys_Microseconds();
	const spImageResult_t *res;
	spImageRequest_t *req;
	float *bus[AMB_MAX_CHANNELS];
	float busGain, fadeStep, wantRank, startRank, ringDecay;
	int order, i, t, voices = 0, held = 0, taps = 0, muted = 0, silent = 0, numOn, numRank, maxTaps, room;
	qboolean capped = qfalse;

	if ( !sp_img.active )
		return;
	// this block's sends' loudness, into the share when one found no image voice free
	if ( sp_img.blockFull ) {
		sp_img.loudAll += sp_img.blockAll;
		sp_img.loudHeld += sp_img.blockHeld;
	}
	sp_img.blockAll = sp_img.blockHeld = 0.0f;
	sp_img.blockFull = qfalse;
	for ( i = 0; i < SP_IMAGE_VOICES; i++ )
		held += SP_ImageHeld( &sp_img.v[i] );		// kept for a sound: in use too, for the full-pool count
	sp_imageEarlyFed = qfalse;
	if ( sp_rs.imageDest ) {
		sp_img.dest = sp_rs.imageDest;
	} else {
		// off: what plays fades out where it played, and voices take image voices afresh when it is back on
		qboolean any = qfalse;
		for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
			if ( !sp_img.v[i].id )
				continue;
			sp_img.v[i].bound = qfalse;
			for ( t = 0; t < SP_IMAGE_TAPS; t++ )
				sp_img.v[i].taps[t].live = qfalse;
			any = qtrue;
		}
		if ( !any || !sp_img.dest )
			return;
	}

	if ( sp_img.syncLevel ) {
		// a test: this block's paths, now
		spImageResult_t *r = &sp_img.syncResult;
		IS_BeginQuery( sp_img.syncLevel, &sp_img.syncQuery, sp_listener.origin, sp_img.syncSettings.vis );
		r->levelGen = sp_img.levelGen;
		for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
			const spImageVoice_t *v = &sp_img.v[i];
			if ( !v->id || !v->bound ) {
				r->ids[i] = 0;
				continue;
			}
			if ( r->ids[i] != v->id ) {
				r->ids[i] = v->id;
				r->valid[i].numPaths = 0;
			}
			IS_Validate( sp_img.syncLevel, &sp_img.syncQuery, &sp_img.syncSettings, v->origin, qtrue, &r->valid[i], NULL );
			r->checked[i] = qtrue;
		}
		SP_ImageApplyResult( r );
	} else {
		if ( sp_img.capture )
			SP_ImageCapturePass();		// this block's pass, on this thread (#347)
		res = SP_TripleTake( &sp_img.resLink );
		if ( res )
			SP_ImageApplyResult( res );
	}

	if ( sp_img.dest == SP_IMAGE_HOA5 && !hoaBus ) {
		SP_ImageStopAll();		// the bus went (another renderer)
		return;
	}
	// the paths off movers' faces, where this block's poses put them (#229)
	if ( sp_moverPoses.num ) {
		for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
			if ( !sp_img.v[i].id )
				continue;
			for ( t = 0; t < SP_IMAGE_TAPS; t++ ) {
				if ( sp_img.v[i].taps[t].used && !sp_img.v[i].taps[t].stale )		// not one of another level's, fading out
					IS_PathPlace( &sp_img.v[i].taps[t].path, sp_moverByModel );
			}
		}
	}
	if ( sp_img.dest == SP_IMAGE_HOA5 ) {
		order = 5;
		for ( i = 0; i < SND_SH_CHANNELS( order ); i++ )
			bus[i] = AMB_BusInput( HOA_FarBus( hoaBus ), i );		// #146 made hoa5's bus a set of buses
		busGain = sp_hrtfGain;
	} else {
		order = 3;
		for ( i = 0; i < SND_SH_CHANNELS( order ); i++ ) {
			bus[i] = sp_imageEarly[i];
			Com_Memset( sp_imageEarly[i], 0, sp_block * sizeof( float ) );
		}
		// decoded as the reflections are: with Steam Audio's normalisation
		// for its reflections, without for the engine's tail (SP_ReflDecodeInit)
		busGain = sp_rs.reflTail ? 1.0f : sp_saGain;
		sp_imageEarlyFed = qtrue;
	}
	fadeStep = (float)sp_block / ( MAX( sp_rs.imageFade, 1.0f ) * 0.001f * sp_img.rate );
	// an image voice ringing out is as loud as its echo: 60 dB down over the longest delay
	ringDecay = powf( 1e-3f, (float)sp_block / MAX( sp_img.maxDelay, 1.0f ) );

	// the voices' lines, and which taps can be heard
	numOn = numRank = 0;
	for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
		spImageVoice_t *v = &sp_img.v[i];
		float *line = SP_ImageLine( i );
		if ( !v->id )
			continue;
		if ( !v->bound )
			v->loud *= ringDecay;
		if ( !v->fed ) {
			int k;
			for ( k = 0; k < sp_block; k++ ) {
				const int j = ( v->pos + k ) & ( sp_img.lineLen - 1 );
				line[j] = line[j + sp_img.lineLen] = 0.0f;
			}
			v->quiet += sp_block;
			// a voice that has sent nothing for a while (silent, or off the
			// HRTF's path) lets its image voice ring out, so the pool stays free
			if ( v->bound && v->quiet > SP_IMAGE_IDLE * sp_img.rate )
				v->bound = qfalse;
		}
		for ( t = 0; t < SP_IMAGE_TAPS; t++ ) {
			spImageTap_t *tap = &v->taps[t];
			if ( !tap->used )
				continue;
			if ( ( !v->bound && v->quiet > sp_img.maxDelay + 2 * SND_FD_HALF + sp_block ) || v->stealing )
				tap->live = qfalse;		// rung out, or given up for a louder sound: let it go
			tap->silent = v->quiet && SP_ImageTapSilent( tap, v );
			if ( tap->silent ) {
				silent++;
				if ( !tap->on || tap->muted || !tap->live ) {
					// nothing to hear: one fading out stops, and none starts
					if ( tap->on )
						SP_ImageTapOff( tap );
					continue;
				}
				// a playing tap keeps its place and its fade, so its echo comes
				// back at once with its sound; it starts again from where the
				// path is then (primed afresh), and the split's state has rung out
				tap->primed = qfalse;
				tap->split.lp1 = tap->split.lp2 = 0.0f;
			}
			if ( tap->on )
				numOn++;
			if ( tap->live ) {
				// loudness: the send's level over the path, with the playing taps ahead
				vec3_t image;
				IS_PathImage( &tap->path, v->origin, image );
				tap->rank = v->gain * IS_DistanceGain( Distance( image, sp_listener.origin ) )
					* MAX( tap->path.gain[0], MAX( tap->path.gain[1], tap->path.gain[2] ) ) * ( tap->on ? SP_IMAGE_KEEP : 1.0f );
				sp_img.ranks[numRank++] = tap->rank;
			}
		}
	}

	// at most maxTaps render (0: no limit): the loudest are wanted; a
	// playing tap not wanted fades out, and a wanted one not playing starts
	// only where a place is free, the loudest first
	maxTaps = sp_rs.imageMaxTaps;
	wantRank = -1.0f;
	startRank = -1.0f;
	room = SP_IMAGE_VOICES * SP_IMAGE_TAPS;
	if ( maxTaps > 0 ) {
		int numStart = 0;
		if ( numRank > maxTaps ) {
			wantRank = SP_ImageKth( sp_img.ranks, numRank, maxTaps );
			capped = qtrue;
		}
		for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
			if ( !sp_img.v[i].id )
				continue;
			for ( t = 0; t < SP_IMAGE_TAPS; t++ ) {
				const spImageTap_t *tap = &sp_img.v[i].taps[t];
				if ( tap->used && tap->live && !tap->on && !tap->silent && tap->rank >= wantRank )
					sp_img.ranks[numStart++] = tap->rank;
			}
		}
		room = maxTaps - numOn;
		if ( numStart > room ) {
			startRank = room > 0 ? SP_ImageKth( sp_img.ranks, numStart, room ) : 1e30f;
			capped = qtrue;
		}
	}

	for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
		spImageVoice_t *v = &sp_img.v[i];
		float *line = SP_ImageLine( i );
		const float *in;
		qboolean any = qfalse;
		if ( !v->id )
			continue;
		// this block, with lineLen - sp_block samples of history before it
		in = line + ( ( v->pos + sp_block ) & ( sp_img.lineLen - 1 ) ) + sp_img.lineLen - sp_block;
		for ( t = 0; t < SP_IMAGE_TAPS; t++ ) {
			spImageTap_t *tap = &v->taps[t];
			if ( !tap->used )
				continue;
			if ( !tap->live && !tap->on ) {
				tap->used = qfalse;		// gone before it was heard
				continue;
			}
			any = qtrue;
			if ( tap->silent && !tap->on )
				continue;
			if ( tap->live ) {
				const qboolean wanted = tap->rank >= wantRank;
				if ( tap->on ) {
					tap->muted = !wanted;
				} else if ( wanted && room > 0 && tap->rank >= startRank ) {
					tap->on = qtrue;
					tap->muted = qfalse;
					room--;
				}
			}
			if ( !tap->on || tap->silent )
				continue;
			muted += tap->muted;
			SP_ImageRenderTap( tap, in, v->origin, v->age, order, order == 5 ? sp_listener.axis : NULL, busGain, fadeStep, bus );
			taps++;
		}
		voices++;
		v->fed = qfalse;
		v->pos = ( v->pos + sp_block ) & ( sp_img.lineLen - 1 );
		if ( v->age >= 0 )
			v->age = v->age > sp_img.lineLen ? sp_img.lineLen : v->age + sp_block;		// past the longest delay it no longer matters
		if ( v->stealing && !any ) {
			v->id = 0;		// faded out for a louder sound: kept for it, its line cleared when taken
			v->dirty = qtrue;
			v->held = v->claimant != 0;		// unless its sound took another or stopped
			v->heldUntil = sp_mixtime + (int)( SP_IMAGE_HOLD * sp_img.rate );
		} else if ( !v->bound && !any && v->quiet > sp_img.maxDelay + 2 * SND_FD_HALF + sp_block ) {
			v->id = 0;		// rung out: its line is silent (written with zeros since its last send)
		}
	}

	req = SP_TripleBack( &sp_img.reqLink );
	VectorCopy( sp_listener.origin, req->listener );
	for ( i = 0; i < SP_IMAGE_VOICES; i++ ) {
		req->ids[i] = sp_img.v[i].bound ? sp_img.v[i].id : 0;
		VectorCopy( sp_img.v[i].origin, req->origins[i] );
	}
	Com_Memcpy( &req->poses, &sp_moverPoses, SP_POSESET_BYTES( &sp_moverPoses ) );
	SP_TriplePublish( &sp_img.reqLink );
	if ( sp_img.taken && !sp_img.capture ) {
		// after the request that names the new sound; only the ask that sets
		// the flag posts, as the sound worker's do (SP_WorkerAsk): while it's
		// set, the worker hasn't taken a request since, and will take this one
		if ( !Snd_AtomicExchange( &sp_img.asked, 1 ) )
			Snd_SignalPost( &sp_img.wake );		// callback-safe: no lock, no allocation
	}
	sp_img.taken = qfalse;		// under capture, the next block's pass finds the new sound

	sp_stats.imageUs += Sys_Microseconds() - start;
	sp_stats.imageBlocks++;
	sp_stats.imageVoices += voices;
	sp_stats.imageTaps += taps;
	sp_stats.imageTapsMax = MAX( sp_stats.imageTapsMax, taps );
	sp_stats.imageMuted += muted;
	sp_stats.imageSilent += silent;
	sp_stats.imageCapped += capped;
	sp_stats.imageRefused = sp_img.refused;
	sp_stats.imageAsked = sp_img.sends;
	if ( voices + held == SP_IMAGE_VOICES )
		sp_img.fullBlocks++;
	sp_stats.imageFull = sp_img.fullBlocks;
	sp_stats.imageStolen = sp_img.stolen;
	sp_stats.imageLapsed = sp_img.lapsed;
	sp_stats.imageLoudShare = sp_img.loudAll > 0.0 ? (float)( sp_img.loudHeld / sp_img.loudAll ) : 1.0f;
}
