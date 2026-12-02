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
 *
 * The stream is never restarted from here. When the device goes away, the
 * session manager moves the stream to another output; while it has none the
 * stream pauses, and dma.stopped tells the backend to mix on the main
 * thread until it plays again.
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

// the library's functions, loaded at run time
static void					(*qpw_init)( int *argc, char **argv[] );
static struct pw_thread_loop *(*qpw_thread_loop_new)( const char *name, const struct spa_dict *props );
static struct pw_loop		*(*qpw_thread_loop_get_loop)( struct pw_thread_loop *loop );
static int					(*qpw_thread_loop_start)( struct pw_thread_loop *loop );
static void					(*qpw_thread_loop_stop)( struct pw_thread_loop *loop );
static void					(*qpw_thread_loop_destroy)( struct pw_thread_loop *loop );
static void					(*qpw_thread_loop_lock)( struct pw_thread_loop *loop );
static void					(*qpw_thread_loop_unlock)( struct pw_thread_loop *loop );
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
static qboolean				pw_libInited;		// pw_init done: kept for the process's life
static struct pw_thread_loop *pw_loop;
static struct pw_stream		*pw_stream;
static pthread_mutex_t		pw_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int			pw_state;			// enum pw_stream_state, from the loop's thread
static int					pw_dmapos;			// in mono samples, as SDL's dmapos; written by the data thread
static int					pw_dmasize;			// bytes
static int					pw_gain = 65536;		// SNDDMA_MasterGain, 16.16 fixed point; 65536 is unity
static char					pw_error[128];		// from the loop's thread, read once streaming has failed


static void PW_OnStateChanged( void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error ) {
	(void)data; (void)old;
	if ( error )
		Q_strncpyz( pw_error, error, sizeof( pw_error ) );
	__atomic_store_n( &pw_state, (int)state, __ATOMIC_RELEASE );
}


/*
The graph asks for a period: rendered by the backend (pull) or copied from
the ring, as SDL's callback does. PipeWire's data thread: no allocation, no
printing, and pw_lock only as SDL holds its device lock round its callback.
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

	pthread_mutex_lock( &pw_lock );
	if ( !dma.buffer ) {
		Com_Memset( dst, 0, len );
	} else {
		const int bps = dma.samplebits / 8;
		int dmapos = __atomic_load_n( &pw_dmapos, __ATOMIC_RELAXED );
		if ( dma.pull && dma.render ) {
			// the ring position moves on as if read, so the device clock
			// (SNDDMA_GetDMAPos) runs on for push rendering afterwards
			dma.render( dst, frames );
			dmapos = ( dmapos + len / bps ) % ( pw_dmasize / bps );
		} else {
			int pos = dmapos * bps;
			int len1 = len, len2;
			if ( pos >= pw_dmasize )
				dmapos = pos = 0;
			if ( len1 > pw_dmasize - pos )
				len1 = pw_dmasize - pos;
			len2 = len - len1;
			Com_Memcpy( dst, dma.buffer + pos, len1 );
			if ( len2 <= 0 ) {
				dmapos += len1 / bps;
			} else {
				Com_Memcpy( dst + len1, dma.buffer, len2 );
				dmapos = len2 / bps;
			}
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

	d->chunk->offset = 0;
	d->chunk->stride = stride;
	d->chunk->size = len;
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

	if ( pw_lib )
		return qtrue;
	lib = Cvar_Get( "s_pipewireLib", PW_LIB_DEFAULT, CVAR_ARCHIVE_ND | CVAR_LATCH | CVAR_PROTECTED );
	Cvar_SetDescription( lib, "PipeWire's client library, loaded when s_driver is auto or pipewire." );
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
	PW_FN( pw_thread_loop_lock );
	PW_FN( pw_thread_loop_unlock );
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
	return qtrue;
}


static void PW_Close( void ) {
	if ( pw_loop )
		qpw_thread_loop_stop( pw_loop );		// joins the loop's thread: no callback after this
	if ( pw_stream )
		qpw_stream_destroy( pw_stream );
	if ( pw_loop )
		qpw_thread_loop_destroy( pw_loop );
	pw_stream = NULL;
	pw_loop = NULL;
}


/*
==============
PW_Init
==============
*/
qboolean PW_Init( void ) {
	const struct spa_pod *params[1];
	uint8_t podBuf[1024];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT( podBuf, sizeof( podBuf ) );
	struct spa_audio_info_raw info;
	struct pw_properties *props;
	char latency[32];
	int speed, period, tmp, waited, state;

	if ( !PW_LoadLibrary() )
		return qfalse;
	if ( !pw_libInited ) {
		qpw_init( NULL, NULL );
		pw_libInited = qtrue;
	}

	// the rate and period as for SDL (sdl_snd.c): s_khz, raised to the
	// backend's minimum; the period the backend asks for
	switch ( s_khz->integer ) {
	case 48: speed = 48000; break;
	case 44: speed = 44100; break;
	case 11: speed = 11025; break;
	case 8: speed = 8000; break;
	default: speed = 22050; break;
	}
	if ( speed < dmaHints.minSpeed )
		speed = dmaHints.minSpeed;
	period = dmaHints.deviceSamples ? dmaHints.deviceSamples : PW_PERIOD_PUSH;

	pw_state = PW_STREAM_STATE_UNCONNECTED;
	pw_error[0] = '\0';
	pw_loop = qpw_thread_loop_new( "q3e-sound", NULL );
	if ( !pw_loop ) {
		Com_Printf( "PipeWire: no thread loop\n" );
		return qfalse;
	}
	Com_sprintf( latency, sizeof( latency ), "%i/%i", period, speed );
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
		Com_Printf( "PipeWire: no stream\n" );
		PW_Close();
		return qfalse;
	}

	Com_Memset( &info, 0, sizeof( info ) );
	info.format = SPA_AUDIO_FORMAT_S16;
	info.channels = 2;
	info.rate = speed;
	info.position[0] = SPA_AUDIO_CHANNEL_FL;
	info.position[1] = SPA_AUDIO_CHANNEL_FR;
	params[0] = spa_format_audio_raw_build( &builder, SPA_PARAM_EnumFormat, &info );

	// the ring for push rendering, as SDL sizes it: ten periods, a power of two
	tmp = log2pad( period * 2 * 10, 1 );
	Com_Memset( &dma, 0, sizeof( dma ) );
	dma.samplebits = 16;
	dma.isfloat = 0;
	dma.channels = 2;
	dma.samples = tmp;
	dma.fullsamples = dma.samples / dma.channels;
	dma.submission_chunk = 1;
	dma.speed = speed;
	dma.driver = "PipeWire";
	dma.render = dmaHints.render;	// pull rendering: off until the backend has its mixer set up
	dma.pull = 0;
	dma.stopped = PW_Stopped;
	dma.period = period;			// asked for: the graph may run a smaller quantum
	pw_dmasize = dma.samples * ( dma.samplebits / 8 );
	pw_dmapos = 0;
	dma.buffer = calloc( 1, pw_dmasize );
	if ( !dma.buffer ) {
		PW_Close();
		return qfalse;
	}

	if ( qpw_stream_connect( pw_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
			PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, params, 1 ) < 0
		|| qpw_thread_loop_start( pw_loop ) < 0 ) {
		Com_Printf( "PipeWire: couldn't connect the stream\n" );
		PW_Close();
		free( dma.buffer );
		Com_Memset( &dma, 0, sizeof( dma ) );
		return qfalse;
	}

	// a server that isn't there fails within a few ms; one with no output
	// to play to leaves the stream paused, which is fine
	for ( waited = 0; waited < 2000; waited += 10 ) {
		state = __atomic_load_n( &pw_state, __ATOMIC_ACQUIRE );
		if ( state == PW_STREAM_STATE_STREAMING || state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_ERROR )
			break;
		Sys_Sleep( 10 );
	}
	state = __atomic_load_n( &pw_state, __ATOMIC_ACQUIRE );
	if ( state != PW_STREAM_STATE_STREAMING && state != PW_STREAM_STATE_PAUSED ) {
		Com_Printf( "PipeWire: stream %s%s%s\n", qpw_stream_state_as_string( state ), pw_error[0] ? ": " : "", pw_error );
		PW_Close();
		free( dma.buffer );
		Com_Memset( &dma, 0, sizeof( dma ) );
		return qfalse;
	}

	Com_Printf( "PipeWire: stream %s, %i Hz, 16-bit stereo, node.latency %s\n", qpw_stream_state_as_string( state ), speed, latency );
	{
		struct pw_time t;
		Com_Memset( &t, 0, sizeof( t ) );
		if ( state == PW_STREAM_STATE_STREAMING && qpw_stream_get_time_n( pw_stream, &t, sizeof( t ) ) >= 0
			&& t.rate.num == 1 && t.rate.denom && (int)t.rate.denom != speed )
			Com_Printf( "PipeWire: the graph runs at %u Hz: resampled from %i Hz\n", t.rate.denom, speed );
	}
	return qtrue;
}


void PW_Shutdown( void ) {
	PW_Close();
	free( dma.buffer );
	dma.buffer = NULL;
	dma.render = NULL;
	dma.pull = 0;
	dma.stopped = NULL;
	pw_dmapos = pw_dmasize = 0;
	Com_Printf( "PipeWire: stream closed\n" );
}


void PW_MasterGain( float val ) {
	__atomic_store_n( &pw_gain, (int)( Com_Clamp( 0.0f, 1.0f, val ) * 65536.0f ), __ATOMIC_RELAXED );
}


int PW_GetDMAPos( void ) {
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
queued in the stream, in frames at the stream's rate.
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
	frames += (int64_t)( t.queued / ( dma.channels * ( dma.samplebits / 8 ) ) );
	return frames < 0 ? 0 : (int)frames;
}

#endif // USE_PIPEWIRE
