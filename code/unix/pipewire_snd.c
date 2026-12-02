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
 * pipewire_snd.c -- sound output on a PipeWire stream (#7, stage 4)
 *
 * One playback stream, 16-bit stereo at the backend's rate, with
 * node.latency set to the period the backend asks for (dmaHints): the graph
 * runs at that quantum unless another client asks for a smaller one. The
 * process callback runs on PipeWire's real-time data thread
 * (PW_STREAM_FLAG_RT_PROCESS) and does what SDL's audio callback does: with
 * pull rendering (#6) it calls dma.render for the frames the graph asks
 * for; otherwise it copies them from the dma.buffer ring. pw_lock plays
 * the part of SDL's device lock: SNDDMA_BeginPainting and SNDDMA_Submit
 * hold it, so the callback never sees the ring or dma.pull half changed.
 * The callback only tries it: while the game side holds it, the period
 * plays silence (counted, and reported when the stream closes) rather than
 * the real-time thread waiting on the game's.
 *
 * The stream is never restarted from the data thread. When the device goes
 * away, the session manager moves the stream to another output; while it
 * has none the stream pauses, and dma.stopped tells the backend to mix on
 * the main thread until it plays again. When the server itself goes (the
 * stream fails), PW_GetDMAPos reconnects from the thread that opened it,
 * at most once a second, with pull rendering off.
 *
 * libpipewire-0.3 is loaded with dlopen (s_pipewireLib): the PipeWire and
 * SPA headers (MIT licensed) are needed to build this file, not to run the
 * engine. The SPA helpers used here are inline functions in those headers.
 */
#ifdef USE_PIPEWIRE

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "../client/snd_local.h"
#include "pipewire_snd.h"

#include <pthread.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

extern cvar_t *s_khz;

#define PW_LIB_DEFAULT	"libpipewire-0.3.so.0"
#define PW_PERIOD_PUSH	1024		// frames, when the backend renders ahead (no period hint)
#define PW_MAX_QUANTUM	8192		// frames: the most PipeWire asks for in one cycle
#define PW_RECONNECT_MS	1000		// between attempts after the server went away

// the library's functions, loaded at run time
static void					(*qpw_init)( int *argc, char **argv[] );
static struct pw_thread_loop *(*qpw_thread_loop_new)( const char *name, const struct spa_dict *props );
static struct pw_loop		*(*qpw_thread_loop_get_loop)( struct pw_thread_loop *loop );
static int					(*qpw_thread_loop_start)( struct pw_thread_loop *loop );
static void					(*qpw_thread_loop_stop)( struct pw_thread_loop *loop );
static void					(*qpw_thread_loop_destroy)( struct pw_thread_loop *loop );
static struct pw_properties	*(*qpw_properties_new)( const char *key, ... );
static int					(*qpw_properties_set)( struct pw_properties *properties, const char *key, const char *value );
static struct pw_stream		*(*qpw_stream_new_simple)( struct pw_loop *loop, const char *name, struct pw_properties *props,
								const struct pw_stream_events *events, void *data );
static int					(*qpw_stream_connect)( struct pw_stream *stream, enum pw_direction direction, uint32_t target_id,
								enum pw_stream_flags flags, const struct spa_pod **params, uint32_t n_params );
static void					(*qpw_stream_destroy)( struct pw_stream *stream );
static struct pw_buffer		*(*qpw_stream_dequeue_buffer)( struct pw_stream *stream );
static int					(*qpw_stream_queue_buffer)( struct pw_stream *stream, struct pw_buffer *buffer );
static int					(*qpw_stream_get_time_n)( struct pw_stream *stream, struct pw_time *time, size_t size );
static const char			*(*qpw_stream_state_as_string)( enum pw_stream_state state );

static void					*pw_lib;
static char					pw_libName[MAX_OSPATH];	// as loaded: s_pipewireLib is read once
static qboolean				pw_libInited;		// pw_init done: kept for the process's life
static struct pw_thread_loop *pw_loop;
static struct pw_stream		*pw_stream;
static pthread_mutex_t		pw_lock = PTHREAD_MUTEX_INITIALIZER;
static int					pw_state;			// enum pw_stream_state, from the loop's thread (atomic)
static int					pw_dmapos;			// in mono samples, as SDL's dmapos; written by the data thread (atomic)
static int					pw_dmasize;			// bytes
static int					pw_gain = 65536;	// SNDDMA_MasterGain, 16.16 fixed point; 65536 is unity (atomic)
static int					pw_busy;			// periods played silent because the game side held pw_lock (atomic)
static int					pw_speed, pw_period;	// the stream's, for reconnecting
static qboolean				pw_open;			// between PW_Init and PW_Shutdown, the stream there or not
static pthread_t			pw_owner;			// the thread that opened the stream: the only one to reconnect it
static int					pw_reconnectTime;
static int					pw_reconnectTries;	// since the stream went away
static char					pw_error[128];		// from the loop's thread, read once streaming has failed


static void PW_OnStateChanged( void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error ) {
	(void)data; (void)old;
	if ( error )
		Q_strncpyz( pw_error, error, sizeof( pw_error ) );
	__atomic_store_n( &pw_state, (int)state, __ATOMIC_RELEASE );
}


// frames from the ring at pos (in mono samples), wrapping as often as needed
static void PW_RingRead( byte *dst, int bytes, int *pos ) {
	const int bps = dma.samplebits / 8;
	while ( bytes > 0 ) {
		const int at = *pos * bps;
		int n = pw_dmasize - at;
		if ( n > bytes )
			n = bytes;
		Com_Memcpy( dst, dma.buffer + at, n );
		dst += n;
		bytes -= n;
		*pos = ( *pos + n / bps ) % ( pw_dmasize / bps );
	}
}


/*
The graph asks for a period: rendered by the backend (pull) or copied from
the ring, as SDL's callback does. PipeWire's data thread: no allocation, no
printing, and no waiting on pw_lock.
*/
static void PW_OnProcess( void *data ) {
	struct pw_buffer *b;
	struct spa_data *d;
	byte *dst;
	int stride, frames, len;

	(void)data;
	b = qpw_stream_dequeue_buffer( pw_stream );
	if ( !b )
		return;
	d = &b->buffer->datas[0];
	dst = d->data;
	if ( !dst ) {
		qpw_stream_queue_buffer( pw_stream, b );
		return;
	}
	stride = dma.channels * ( dma.samplebits / 8 );
	frames = d->maxsize / stride;
	if ( b->requested && (int)b->requested < frames )
		frames = (int)b->requested;
	len = frames * stride;

	if ( pthread_mutex_trylock( &pw_lock ) != 0 ) {
		// the game side is changing the ring or dma.pull: silence, and the
		// device clock stays where it is
		Com_Memset( dst, 0, len );
		__atomic_add_fetch( &pw_busy, 1, __ATOMIC_RELAXED );
	} else {
		if ( !dma.buffer ) {
			Com_Memset( dst, 0, len );
		} else {
			int dmapos = __atomic_load_n( &pw_dmapos, __ATOMIC_RELAXED );
			if ( dmapos * ( dma.samplebits / 8 ) >= pw_dmasize )
				dmapos = 0;
			if ( dma.pull && dma.render ) {
				// the ring position moves on as if read, so the device clock
				// (SNDDMA_GetDMAPos) runs on for push rendering afterwards
				dma.render( dst, frames );
				dmapos = ( dmapos + len / ( dma.samplebits / 8 ) ) % ( pw_dmasize / ( dma.samplebits / 8 ) );
			} else {
				PW_RingRead( dst, len, &dmapos );
			}
			// read without the lock by the game side or the mixer thread
			__atomic_store_n( &pw_dmapos, dmapos, __ATOMIC_RELAXED );
			// VoIP ducks the output while it captures, as SDL's callback does
			{
				const int gain = __atomic_load_n( &pw_gain, __ATOMIC_RELAXED );
				if ( gain != 65536 ) {
					short *p = (short *)dst;
					int i, n = len / 2;
					for ( i = 0; i < n; i++ )
						p[i] = (short)( ( p[i] * gain ) >> 16 );
				}
			}
		}
		pthread_mutex_unlock( &pw_lock );
	}

	d->chunk->offset = 0;
	d->chunk->stride = stride;
	d->chunk->size = len;
	b->size = frames;		// in frames, as pw_time.queued then counts them
	qpw_stream_queue_buffer( pw_stream, b );
}


static const struct pw_stream_events pw_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = PW_OnStateChanged,
	.process = PW_OnProcess,
};


// dma.stopped: the stream isn't playing (no output to play to, or the
// server went away); the backend mixes on the main thread meanwhile
static qboolean PW_Stopped( void ) {
	return __atomic_load_n( &pw_state, __ATOMIC_ACQUIRE ) != PW_STREAM_STATE_STREAMING;
}


static qboolean PW_LoadLibrary( void ) {
	cvar_t *lib;

	lib = Cvar_Get( "s_pipewireLib", PW_LIB_DEFAULT, CVAR_ARCHIVE_ND | CVAR_LATCH | CVAR_PROTECTED );
	Cvar_SetDescription( lib, "PipeWire's client library, loaded when s_driver is auto or pipewire. "
		"Read once, when it first loads: a change takes effect when the game restarts." );
	if ( pw_lib ) {
		if ( strcmp( lib->string, pw_libName ) )
			Com_Printf( "PipeWire: s_pipewireLib changes take effect when the game restarts; using %s\n", pw_libName );
		return qtrue;
	}
	pw_lib = Sys_LoadLibrary( lib->string );
	if ( !pw_lib ) {
		Com_Printf( "PipeWire: %s not loaded\n", lib->string );
		return qfalse;
	}
	Sys_LoadFunctionErrors();	// clear the count
#define PW_FN( name ) *(void **)&q##name = Sys_LoadFunction( pw_lib, #name )
	PW_FN( pw_init );
	PW_FN( pw_thread_loop_new );
	PW_FN( pw_thread_loop_get_loop );
	PW_FN( pw_thread_loop_start );
	PW_FN( pw_thread_loop_stop );
	PW_FN( pw_thread_loop_destroy );
	PW_FN( pw_properties_new );
	PW_FN( pw_properties_set );
	PW_FN( pw_stream_new_simple );
	PW_FN( pw_stream_connect );
	PW_FN( pw_stream_destroy );
	PW_FN( pw_stream_dequeue_buffer );
	PW_FN( pw_stream_queue_buffer );
	PW_FN( pw_stream_get_time_n );
	PW_FN( pw_stream_state_as_string );
#undef PW_FN
	if ( Sys_LoadFunctionErrors() ) {
		Com_Printf( "PipeWire: %s is missing functions, not used\n", lib->string );
		Sys_UnloadLibrary( pw_lib );
		pw_lib = NULL;
		return qfalse;
	}
	Q_strncpyz( pw_libName, lib->string, sizeof( pw_libName ) );
	return qtrue;
}


static void PW_Close( void ) {
	// stopping the loop joins its thread (state events); the process
	// callback runs on PipeWire's data thread, and destroying the stream is
	// what fences it: none runs once pw_stream_destroy has returned
	if ( pw_loop )
		qpw_thread_loop_stop( pw_loop );
	if ( pw_stream )
		qpw_stream_destroy( pw_stream );
	if ( pw_loop )
		qpw_thread_loop_destroy( pw_loop );
	pw_stream = NULL;
	pw_loop = NULL;
	// no stream: a connect that failed part way may have left it connecting
	__atomic_store_n( &pw_state, PW_STREAM_STATE_UNCONNECTED, __ATOMIC_RELEASE );
}


/*
Opens and connects the stream at pw_speed, asking for pw_period, and waits
for it to play (or to settle paused with no output, or to fail). qfalse,
with nothing left open, when it fails. dma must be set up.
*/
static qboolean PW_OpenStream( qboolean verbose ) {
	const struct spa_pod *params[1];
	uint8_t podBuf[1024];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT( podBuf, sizeof( podBuf ) );
	struct spa_audio_info_raw info;
	struct pw_properties *props;
	char latency[32];
	int waited, pausedAt = -1, state;

	__atomic_store_n( &pw_state, PW_STREAM_STATE_UNCONNECTED, __ATOMIC_RELEASE );
	pw_error[0] = '\0';
	pw_loop = qpw_thread_loop_new( "q3e-sound", NULL );
	if ( !pw_loop ) {
		if ( verbose )
			Com_Printf( "PipeWire: no thread loop\n" );
		return qfalse;
	}
	Com_sprintf( latency, sizeof( latency ), "%i/%i", pw_period, pw_speed );
	props = qpw_properties_new( PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
		PW_KEY_MEDIA_ROLE, "Game", PW_KEY_APP_NAME, "Quake3e", PW_KEY_NODE_NAME, "quake3e", NULL );
	if ( !props ) {
		PW_Close();
		return qfalse;
	}
	// the period asked for. The graph's rate is left to the server (other
	// clients share it): PipeWire resamples when it differs (48 kHz, the
	// spatial backend's rate, is the usual graph rate)
	qpw_properties_set( props, PW_KEY_NODE_LATENCY, latency );

	// the stream before the loop runs, so nothing races its creation
	pw_stream = qpw_stream_new_simple( qpw_thread_loop_get_loop( pw_loop ), "Quake3e", props, &pw_events, NULL );
	if ( !pw_stream ) {
		if ( verbose )
			Com_Printf( "PipeWire: no stream\n" );
		PW_Close();
		return qfalse;
	}

	Com_Memset( &info, 0, sizeof( info ) );
	info.format = SPA_AUDIO_FORMAT_S16;
	info.channels = 2;
	info.rate = pw_speed;
	info.position[0] = SPA_AUDIO_CHANNEL_FL;
	info.position[1] = SPA_AUDIO_CHANNEL_FR;
	params[0] = spa_format_audio_raw_build( &builder, SPA_PARAM_EnumFormat, &info );

	if ( qpw_stream_connect( pw_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
			PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, params, 1 ) < 0
		|| qpw_thread_loop_start( pw_loop ) < 0 ) {
		if ( verbose )
			Com_Printf( "PipeWire: couldn't connect the stream\n" );
		PW_Close();
		return qfalse;
	}

	// a server that isn't there fails within a few ms; a stream goes from
	// paused to streaming once linked, or stays paused with no output to
	// play to, which is fine (dma.stopped)
	for ( waited = 0; waited < 2000; waited += 10 ) {
		state = __atomic_load_n( &pw_state, __ATOMIC_ACQUIRE );
		if ( state == PW_STREAM_STATE_STREAMING || state == PW_STREAM_STATE_ERROR )
			break;
		if ( state == PW_STREAM_STATE_PAUSED ) {
			if ( pausedAt < 0 )
				pausedAt = waited;
			else if ( waited - pausedAt >= 500 )
				break;
		}
		Sys_Sleep( 10 );
	}
	state = __atomic_load_n( &pw_state, __ATOMIC_ACQUIRE );
	if ( state != PW_STREAM_STATE_STREAMING && state != PW_STREAM_STATE_PAUSED ) {
		if ( verbose )
			Com_Printf( "PipeWire: stream %s%s%s\n", qpw_stream_state_as_string( state ), pw_error[0] ? ": " : "", pw_error );
		PW_Close();
		return qfalse;
	}

	if ( verbose )
		Com_Printf( "PipeWire: stream %s, %i Hz, 16-bit stereo, node.latency %s\n", qpw_stream_state_as_string( state ), pw_speed, latency );
	if ( state == PW_STREAM_STATE_STREAMING ) {
		struct pw_time t;
		// the graph's rate shows once it has run a cycle
		for ( waited = 0; waited < 200; waited += 10 ) {
			Com_Memset( &t, 0, sizeof( t ) );
			if ( qpw_stream_get_time_n( pw_stream, &t, sizeof( t ) ) >= 0 && t.rate.denom )
				break;
			Sys_Sleep( 10 );
		}
		if ( t.rate.num == 1 && t.rate.denom && (int)t.rate.denom != pw_speed )
			Com_Printf( "PipeWire: the graph runs at %u Hz: resampled from %i Hz\n", t.rate.denom, pw_speed );
	}
	return qtrue;
}


/*
==============
PW_Init
==============
*/
qboolean PW_Init( void ) {
	int ring;

	if ( !PW_LoadLibrary() )
		return qfalse;
	if ( !pw_libInited ) {
		qpw_init( NULL, NULL );
		pw_libInited = qtrue;
	}

	// the rate and period as for SDL (sdl_snd.c): s_khz, raised to the
	// backend's minimum; the period the backend asks for
	switch ( s_khz->integer ) {
	case 48: pw_speed = 48000; break;
	case 44: pw_speed = 44100; break;
	case 11: pw_speed = 11025; break;
	case 8: pw_speed = 8000; break;
	default: pw_speed = 22050; break;
	}
	if ( pw_speed < dmaHints.minSpeed )
		pw_speed = dmaHints.minSpeed;
	pw_period = dmaHints.deviceSamples ? dmaHints.deviceSamples : PW_PERIOD_PUSH;

	// the ring for push rendering: ten periods, as SDL sizes it, and at
	// least two of the largest quantum the graph can ask for in one cycle
	// (another client's latency, or a min-quantum, can make it far larger
	// than the period asked for); a power of two
	ring = pw_period * 10;
	if ( ring < PW_MAX_QUANTUM * 2 )
		ring = PW_MAX_QUANTUM * 2;
	Com_Memset( &dma, 0, sizeof( dma ) );
	dma.samplebits = 16;
	dma.isfloat = 0;
	dma.channels = 2;
	dma.samples = log2pad( ring * dma.channels, 1 );
	dma.fullsamples = dma.samples / dma.channels;
	dma.submission_chunk = 1;
	dma.speed = pw_speed;
	dma.driver = "PipeWire";
	dma.render = dmaHints.render;	// pull rendering: off until the backend has its mixer set up
	dma.pull = 0;
	dma.stopped = PW_Stopped;
	dma.period = pw_period;			// asked for: the graph may run another quantum
	dma.threadSafe = 1;				// reconnects only from the thread that opened it
	pw_dmasize = dma.samples * ( dma.samplebits / 8 );
	__atomic_store_n( &pw_dmapos, 0, __ATOMIC_RELAXED );
	__atomic_store_n( &pw_busy, 0, __ATOMIC_RELAXED );
	dma.buffer = calloc( 1, pw_dmasize );
	if ( !dma.buffer ) {
		Com_Memset( &dma, 0, sizeof( dma ) );
		return qfalse;
	}

	if ( !PW_OpenStream( qtrue ) ) {
		free( dma.buffer );
		Com_Memset( &dma, 0, sizeof( dma ) );
		return qfalse;
	}
	pw_open = qtrue;
	pw_reconnectTries = 0;
	pw_owner = pthread_self();
	pw_reconnectTime = Sys_Milliseconds();
	return qtrue;
}


void PW_Shutdown( void ) {
	const int busy = __atomic_load_n( &pw_busy, __ATOMIC_RELAXED );
	pw_open = qfalse;
	PW_Close();
	free( dma.buffer );
	dma.buffer = NULL;
	dma.render = NULL;
	dma.pull = 0;
	dma.stopped = NULL;
	__atomic_store_n( &pw_dmapos, 0, __ATOMIC_RELAXED );
	pw_dmasize = 0;
	Com_Printf( "PipeWire: stream closed; %i periods played silent while the game held the ring\n", busy );
}


void PW_MasterGain( float val ) {
	__atomic_store_n( &pw_gain, (int)( Com_Clamp( 0.0f, 1.0f, val ) * 65536.0f ), __ATOMIC_RELAXED );
}


/*
==============
PW_GetDMAPos

Also reconnects the stream when the server has gone away (the stream failed
or disconnected): only from the thread that opened it, with pull rendering
off (the backend stops it while dma.stopped), at most once a second.
==============
*/
int PW_GetDMAPos( void ) {
	const int state = __atomic_load_n( &pw_state, __ATOMIC_ACQUIRE );
	if ( ( state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED ) && !dma.pull
		&& pw_open && pthread_equal( pthread_self(), pw_owner ) ) {
		const int now = Sys_Milliseconds();
		if ( now - pw_reconnectTime >= PW_RECONNECT_MS ) {
			if ( !pw_reconnectTries )
				Com_Printf( "PipeWire: stream %s%s%s, reconnecting every %i ms\n", qpw_stream_state_as_string( state ),
					pw_error[0] ? ": " : "", pw_error, PW_RECONNECT_MS );
			pw_reconnectTries++;
			PW_Close();
			if ( PW_OpenStream( qfalse ) ) {
				Com_Printf( "PipeWire: stream reconnected (%i tries)\n", pw_reconnectTries );
				pw_reconnectTries = 0;
			}
			pw_reconnectTime = Sys_Milliseconds();
		}
	}
	return __atomic_load_n( &pw_dmapos, __ATOMIC_RELAXED );
}


void PW_BeginPainting( void ) {
	pthread_mutex_lock( &pw_lock );
}


void PW_Submit( void ) {
	pthread_mutex_unlock( &pw_lock );
}


/*
==============
PW_GetOutputLatency

The stream's own report: the delay from the graph to the device (filters
and the device's buffer included), what the resampler holds and what is
queued in the stream (pw_buffer.size is set in frames), in frames at the
stream's rate.
==============
*/
int PW_GetOutputLatency( void ) {
	struct pw_time t;
	int64_t frames;

	if ( !pw_stream || PW_Stopped() )
		return -1;
	Com_Memset( &t, 0, sizeof( t ) );
	if ( qpw_stream_get_time_n( pw_stream, &t, sizeof( t ) ) < 0 || !t.rate.denom )
		return -1;
	frames = t.delay * (int64_t)t.rate.num * dma.speed / t.rate.denom;
	frames += (int64_t)t.buffered;
	frames += (int64_t)t.queued;
	return frames < 0 ? 0 : (int)frames;
}

#endif // USE_PIPEWIRE
