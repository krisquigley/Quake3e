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
 * coreaudio_snd.c -- sound output through Core Audio (#7, stage 2)
 *
 * Apple's output audio unit (AUHAL, kAudioUnitSubType_HALOutput) on the
 * default output device. Its render callback runs on the device's IO
 * thread, as a HAL IOProc does, and does what SDL's audio callback does:
 * with pull rendering (#6) it calls dma.render for the frames the device
 * asks for; otherwise it copies them from the dma.buffer ring
 * (SNDDMA_NativePeriod).
 *
 * - The device's IO buffer (kAudioDevicePropertyBufferFrameSize) is set to
 *   the period the backend asks for (dmaHints), within the device's range.
 * - The unit takes interleaved 32-bit float stereo at the backend's rate
 *   (SNDDMA_NativeSpeed). At the device's own rate nothing converts it; at
 *   another, the unit converts, and its latency counts in the report.
 * - Stereo goes to the device's own stereo pair
 *   (kAudioDevicePropertyPreferredChannelsForStereo).
 * - ca_lock plays the part of SDL's device lock for SNDDMA_BeginPainting
 *   and SNDDMA_Submit. The callback only tries it: while the game side holds
 *   it, the period plays silent (counted, and reported when sound shuts
 *   down) rather than the IO thread waiting on the game's.
 * - A change of default output device or of the device's rate, or the
 *   device going away, stops the output (dma.stopped): the backend mixes on
 *   the main thread meanwhile, and CA_GetDMAPos restarts the unit on the
 *   default device from the thread that opened it, with pull rendering off:
 *   at once after a change, and once a second while there is no device. The
 *   backend keeps its rate; the unit converts if the new device's differs.
 */
#ifdef USE_COREAUDIO

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <pthread.h>

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "../client/snd_local.h"
#include "../sdl/sdl_snd_native.h"
#include "coreaudio_snd.h"

#define CA_PERIOD_PUSH		512		// frames, when the backend renders ahead (no period hint)
#define CA_MAX_SLICE		4096	// frames: the most the unit asks for in one render (kAudioUnitProperty_MaximumFramesPerSlice)
#define CA_RESTART_MS		1000	// between attempts while there is no output device
#define CA_ELEMENT			0		// kAudioObjectPropertyElementMain (kAudioObjectPropertyElementMaster before macOS 12)
#define CA_MAX_CHANNELS		256		// a device's output channels, for the map to its stereo pair
#define CA_MAX_STREAMS		32		// a device's output streams, for the first one's latency

static AudioComponentInstance	ca_unit;
static AudioObjectID			ca_device = kAudioObjectUnknown;	// the device the unit plays to
static pthread_mutex_t			ca_lock = PTHREAD_MUTEX_INITIALIZER;
static int						ca_dmapos;			// in mono samples, as SDL's dmapos; written by the callback (atomic)
static int						ca_gain = 65536;	// SNDDMA_MasterGain, 16.16 fixed point; 65536 is unity (atomic)
static int						ca_busy;			// periods played silent because the game side held ca_lock (atomic)
static int						ca_changed;			// the device changed, from the HAL's notifications (atomic)
static int						ca_playing;			// the unit is started (atomic)
static int						ca_latency = -1;	// frames below the callback at the backend's rate, from the last start
static int						ca_speed, ca_period;	// the backend's rate, and the period asked for
static qboolean					ca_open;			// between CA_Init and CA_Shutdown, the unit there or not
static pthread_t				ca_owner;			// the thread that opened it: the only one to restart it
static int						ca_restartTime;
static int						ca_restartTries;	// since the device changed

static const AudioObjectPropertyAddress ca_defaultOutput =
	{ kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, CA_ELEMENT };
// the device's properties whose change restarts the unit
static const AudioObjectPropertyAddress ca_watched[] = {
	{ kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, CA_ELEMENT },
	{ kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, CA_ELEMENT },
};


static OSStatus CA_GetProperty( AudioObjectID object, AudioObjectPropertySelector selector, AudioObjectPropertyScope scope,
	void *data, UInt32 size ) {
	const AudioObjectPropertyAddress address = { selector, scope, CA_ELEMENT };
	return AudioObjectGetPropertyData( object, &address, 0, NULL, &size, data );
}


// the HAL's notifications: the default output device changed, or the
// device's rate, or it went away
static OSStatus CA_OnChange( AudioObjectID object, UInt32 count, const AudioObjectPropertyAddress *addresses, void *data ) {
	(void)object; (void)count; (void)addresses; (void)data;
	__atomic_store_n( &ca_changed, 1, __ATOMIC_RELEASE );
	return noErr;
}


/*
The device asks for a period: rendered by the backend (pull) or copied from
the ring. The device's IO thread: no allocation, no printing, and no waiting
on ca_lock.
*/
static OSStatus CA_Render( void *data, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time, UInt32 bus,
	UInt32 frames, AudioBufferList *io ) {
	const UInt32 stride = 2 * sizeof( float );
	byte *dst;
	int len;

	(void)data; (void)time; (void)bus;
	if ( !io || io->mNumberBuffers < 1 || !io->mBuffers[0].mData )
		return noErr;
	dst = io->mBuffers[0].mData;
	if ( frames * stride > io->mBuffers[0].mDataByteSize )
		frames = io->mBuffers[0].mDataByteSize / stride;
	len = frames * stride;

	if ( pthread_mutex_trylock( &ca_lock ) != 0 ) {
		// the game side is changing the ring or dma.pull: silence, and the
		// device clock stays where it is
		Com_Memset( dst, 0, len );
		*flags |= kAudioUnitRenderAction_OutputIsSilence;
		__atomic_add_fetch( &ca_busy, 1, __ATOMIC_RELAXED );
		return noErr;
	}
	if ( !dma.buffer ) {
		Com_Memset( dst, 0, len );
	} else {
		const int gain = __atomic_load_n( &ca_gain, __ATOMIC_RELAXED );
		int dmapos = __atomic_load_n( &ca_dmapos, __ATOMIC_RELAXED );
		SNDDMA_NativePeriod( dst, frames, &dmapos );
		// read without the lock by the game side or the mixer thread
		__atomic_store_n( &ca_dmapos, dmapos, __ATOMIC_RELAXED );
		// VoIP ducks the output while it captures, as SDL's callback does
		if ( gain != 65536 ) {
			const float g = gain * ( 1.0f / 65536.0f );
			float *p = (float *)dst;
			int i;
			for ( i = 0; i < (int)frames * 2; i++ )
				p[i] *= g;
		}
	}
	pthread_mutex_unlock( &ca_lock );
	return noErr;
}


// dma.stopped: no unit playing, or the device changed and the unit is to be
// restarted; the backend mixes on the main thread meanwhile
static qboolean CA_Stopped( void ) {
	return __atomic_load_n( &ca_changed, __ATOMIC_ACQUIRE ) || !__atomic_load_n( &ca_playing, __ATOMIC_ACQUIRE );
}


// stereo to the device's own stereo pair, where that isn't its first two
// channels (the unit's default)
static void CA_MapStereo( void ) {
	const AudioObjectPropertyAddress config = { kAudioDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeOutput, CA_ELEMENT };
	SInt32 map[CA_MAX_CHANNELS];
	UInt32 pair[2] = { 1, 2 }, size = 0, i;
	AudioBufferList *list;
	UInt32 channels = 0;

	if ( CA_GetProperty( ca_device, kAudioDevicePropertyPreferredChannelsForStereo, kAudioObjectPropertyScopeOutput, pair, sizeof( pair ) ) != noErr
		|| ( pair[0] == 1 && pair[1] == 2 ) )
		return;
	if ( AudioObjectGetPropertyDataSize( ca_device, &config, 0, NULL, &size ) != noErr || !size )
		return;
	list = malloc( size );
	if ( !list )
		return;
	if ( AudioObjectGetPropertyData( ca_device, &config, 0, NULL, &size, list ) == noErr ) {
		for ( i = 0; i < list->mNumberBuffers; i++ )
			channels += list->mBuffers[i].mNumberChannels;
	}
	free( list );
	if ( channels < 2 || channels > CA_MAX_CHANNELS || pair[0] < 1 || pair[1] < 1 || pair[0] > channels || pair[1] > channels
		|| pair[0] == pair[1] )
		return;
	for ( i = 0; i < channels; i++ )
		map[i] = -1;
	map[pair[0] - 1] = 0;
	map[pair[1] - 1] = 1;
	if ( AudioUnitSetProperty( ca_unit, kAudioOutputUnitProperty_ChannelMap, kAudioUnitScope_Output, 0, map, channels * sizeof( SInt32 ) ) == noErr )
		Com_Printf( "Core Audio: stereo to the device's channels %u and %u\n", (unsigned)pair[0], (unsigned)pair[1] );
}


/*
The latency below the callback, in frames at the backend's rate: the
device's IO buffer, its safety offset, its own latency and its first output
stream's, as the HAL reports them at the device's rate, and the unit's own
(its converter's, when the rates differ).
*/
static int CA_Latency( UInt32 buffer, Float64 rate ) {
	const AudioObjectPropertyAddress streams = { kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, CA_ELEMENT };
	AudioStreamID ids[CA_MAX_STREAMS];
	UInt32 device = 0, safety = 0, stream = 0, size;
	Float64 unit = 0.0;

	if ( rate <= 0.0 )
		return -1;
	CA_GetProperty( ca_device, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, &device, sizeof( device ) );
	CA_GetProperty( ca_device, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput, &safety, sizeof( safety ) );
	size = sizeof( ids );
	if ( AudioObjectGetPropertyData( ca_device, &streams, 0, NULL, &size, ids ) == noErr && size >= sizeof( AudioStreamID ) )
		CA_GetProperty( ids[0], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal, &stream, sizeof( stream ) );
	size = sizeof( unit );
	if ( AudioUnitGetProperty( ca_unit, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &unit, &size ) != noErr )
		unit = 0.0;
	return (int)( ( (double)buffer + device + safety + stream ) * ca_speed / rate + unit * ca_speed + 0.5 );
}


static void CA_Close( void ) {
	int i;
	if ( ca_unit ) {
		// stopping from another thread than the IO thread waits for it:
		// no callback runs once this returns
		AudioOutputUnitStop( ca_unit );
		AudioUnitUninitialize( ca_unit );
		AudioComponentInstanceDispose( ca_unit );
		ca_unit = NULL;
	}
	if ( ca_device != kAudioObjectUnknown ) {
		for ( i = 0; i < (int)ARRAY_LEN( ca_watched ); i++ )
			AudioObjectRemovePropertyListener( ca_device, &ca_watched[i], CA_OnChange, NULL );
	}
	ca_device = kAudioObjectUnknown;
	ca_latency = -1;
	__atomic_store_n( &ca_playing, 0, __ATOMIC_RELEASE );
}


/*
Opens the unit on the default output device at ca_speed, asking for
ca_period, and starts it. qfalse, with nothing left open, when it fails.
dma must be set up.
*/
static qboolean CA_Open( qboolean verbose ) {
	const AudioObjectPropertyAddress bufferSize = { kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, CA_ELEMENT };
	AudioComponentDescription desc;
	AudioComponent component;
	AudioStreamBasicDescription format;
	AURenderCallbackStruct callback;
	AudioValueRange range;
	UInt32 frames, slice = CA_MAX_SLICE;
	Float64 rate = 0.0;
	CFStringRef cfName = NULL;
	char name[128];
	const char *step;
	OSStatus err;
	int i;

	if ( CA_GetProperty( kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
			&ca_device, sizeof( ca_device ) ) != noErr || ca_device == kAudioObjectUnknown ) {
		ca_device = kAudioObjectUnknown;
		if ( verbose )
			Com_Printf( "Core Audio: no default output device\n" );
		return qfalse;
	}

	Com_Memset( &desc, 0, sizeof( desc ) );
	desc.componentType = kAudioUnitType_Output;
	desc.componentSubType = kAudioUnitSubType_HALOutput;
	desc.componentManufacturer = kAudioUnitManufacturer_Apple;
	component = AudioComponentFindNext( NULL, &desc );
	if ( !component || AudioComponentInstanceNew( component, &ca_unit ) != noErr ) {
		ca_unit = NULL;
		ca_device = kAudioObjectUnknown;
		if ( verbose )
			Com_Printf( "Core Audio: no output unit\n" );
		return qfalse;
	}

	// the device's IO buffer: the period asked for, within what it takes
	frames = ca_period;
	if ( CA_GetProperty( ca_device, kAudioDevicePropertyBufferFrameSizeRange, kAudioObjectPropertyScopeGlobal, &range, sizeof( range ) ) == noErr ) {
		if ( frames < range.mMinimum )
			frames = (UInt32)range.mMinimum;
		if ( frames > range.mMaximum )
			frames = (UInt32)range.mMaximum;
	}
	AudioObjectSetPropertyData( ca_device, &bufferSize, 0, NULL, sizeof( frames ), &frames );

	// the backend's format: interleaved 32-bit float stereo at its rate
	Com_Memset( &format, 0, sizeof( format ) );
	format.mSampleRate = ca_speed;
	format.mFormatID = kAudioFormatLinearPCM;
	format.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
	format.mBytesPerPacket = 2 * sizeof( float );
	format.mFramesPerPacket = 1;
	format.mBytesPerFrame = 2 * sizeof( float );
	format.mChannelsPerFrame = 2;
	format.mBitsPerChannel = 32;
	callback.inputProc = CA_Render;
	callback.inputProcRefCon = NULL;

	step = "set the device of";
	err = AudioUnitSetProperty( ca_unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &ca_device, sizeof( ca_device ) );
	if ( err == noErr ) {
		step = "set the format of";
		err = AudioUnitSetProperty( ca_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof( format ) );
	}
	if ( err == noErr ) {
		step = "set the slice of";
		err = AudioUnitSetProperty( ca_unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &slice, sizeof( slice ) );
	}
	if ( err == noErr ) {
		step = "set the callback of";
		err = AudioUnitSetProperty( ca_unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof( callback ) );
	}
	if ( err == noErr ) {
		CA_MapStereo();
		step = "initialise";
		err = AudioUnitInitialize( ca_unit );
	}
	if ( err == noErr ) {
		for ( i = 0; i < (int)ARRAY_LEN( ca_watched ); i++ )
			AudioObjectAddPropertyListener( ca_device, &ca_watched[i], CA_OnChange, NULL );
		step = "start";
		err = AudioOutputUnitStart( ca_unit );
	}
	if ( err != noErr ) {
		if ( verbose )
			Com_Printf( "Core Audio: couldn't %s the output unit (error %d)\n", step, (int)err );
		CA_Close();
		return qfalse;
	}
	__atomic_store_n( &ca_playing, 1, __ATOMIC_RELEASE );

	// what the device took
	CA_GetProperty( ca_device, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &rate, sizeof( rate ) );
	CA_GetProperty( ca_device, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, &frames, sizeof( frames ) );
	ca_latency = CA_Latency( frames, rate );
	// where nothing converts, the unit renders the device's buffer at a time
	dma.period = ( (int)rate == ca_speed ) ? (int)frames : 0;

	if ( CA_GetProperty( ca_device, kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, &cfName, sizeof( cfName ) ) != noErr
		|| !cfName || !CFStringGetCString( cfName, name, sizeof( name ), kCFStringEncodingUTF8 ) )
		Q_strncpyz( name, "an unnamed device", sizeof( name ) );
	if ( cfName )
		CFRelease( cfName );
	Com_Printf( "Core Audio: %s, %i Hz, IO buffer %u frames, 32-bit float stereo\n", name, (int)rate, (unsigned)frames );
	if ( (int)rate != ca_speed )
		Com_Printf( "Core Audio: the device runs at %i Hz: converted from %i Hz\n", (int)rate, ca_speed );
	return qtrue;
}


/*
==============
CA_Init
==============
*/
qboolean CA_Init( void ) {
	int ring;

	// the rate and period as for SDL (sdl_snd.c): s_khz, raised to the
	// backend's minimum; the period the backend asks for
	ca_speed = SNDDMA_NativeSpeed();
	ca_period = dmaHints.deviceSamples ? dmaHints.deviceSamples : CA_PERIOD_PUSH;

	// the ring for push rendering, as SDL sizes it, and at least two of the
	// largest render the unit asks for
	ring = SNDDMA_RingSamples( ca_period, 2, ca_speed );
	if ( ring < CA_MAX_SLICE * 2 * 2 )
		ring = CA_MAX_SLICE * 2 * 2;
	Com_Memset( &dma, 0, sizeof( dma ) );
	dma.samplebits = 32;
	dma.isfloat = 1;
	dma.channels = 2;
	dma.samples = ring;
	dma.fullsamples = dma.samples / dma.channels;
	dma.submission_chunk = 1;
	dma.speed = ca_speed;
	dma.driver = "Core Audio";
	dma.render = dmaHints.render;	// pull rendering: off until the backend has its mixer set up
	dma.pull = 0;
	dma.stopped = CA_Stopped;
	dma.period = ca_period;
	dma.threadSafe = 1;				// restarts only from the thread that opened it
	__atomic_store_n( &ca_dmapos, 0, __ATOMIC_RELAXED );
	__atomic_store_n( &ca_busy, 0, __ATOMIC_RELAXED );
	__atomic_store_n( &ca_gain, 65536, __ATOMIC_RELAXED );
	__atomic_store_n( &ca_changed, 0, __ATOMIC_RELEASE );
	dma.buffer = calloc( 1, dma.samples * sizeof( float ) );
	if ( !dma.buffer ) {
		Com_Memset( &dma, 0, sizeof( dma ) );
		return qfalse;
	}

	AudioObjectAddPropertyListener( kAudioObjectSystemObject, &ca_defaultOutput, CA_OnChange, NULL );
	if ( !CA_Open( qtrue ) ) {
		AudioObjectRemovePropertyListener( kAudioObjectSystemObject, &ca_defaultOutput, CA_OnChange, NULL );
		free( dma.buffer );
		Com_Memset( &dma, 0, sizeof( dma ) );
		return qfalse;
	}
	ca_open = qtrue;
	ca_restartTries = 0;
	ca_owner = pthread_self();
	ca_restartTime = Sys_Milliseconds();
	return qtrue;
}


void CA_Shutdown( void ) {
	const int busy = __atomic_load_n( &ca_busy, __ATOMIC_RELAXED );
	ca_open = qfalse;
	AudioObjectRemovePropertyListener( kAudioObjectSystemObject, &ca_defaultOutput, CA_OnChange, NULL );
	CA_Close();
	pthread_mutex_lock( &ca_lock );
	free( dma.buffer );
	dma.buffer = NULL;
	dma.render = NULL;
	dma.pull = 0;
	dma.stopped = NULL;
	pthread_mutex_unlock( &ca_lock );
	__atomic_store_n( &ca_dmapos, 0, __ATOMIC_RELAXED );
	Com_Printf( "Core Audio: output closed; %i periods played silent while the game held the ring\n", busy );
}


void CA_MasterGain( float val ) {
	__atomic_store_n( &ca_gain, (int)( Com_Clamp( 0.0f, 1.0f, val ) * 65536.0f ), __ATOMIC_RELAXED );
}


/*
==============
CA_GetDMAPos

Also restarts the unit on the default output device when the device changed
or there was none: only from the thread that opened it, with pull rendering
off (the backend stops it while dma.stopped); at once after a change, and
once a second while there is no device.
==============
*/
int CA_GetDMAPos( void ) {
	if ( ca_open && CA_Stopped() && !dma.pull && pthread_equal( pthread_self(), ca_owner ) ) {
		const qboolean changed = __atomic_load_n( &ca_changed, __ATOMIC_ACQUIRE ) != 0;
		const int now = Sys_Milliseconds();
		if ( changed || now - ca_restartTime >= CA_RESTART_MS ) {
			if ( !ca_restartTries )
				Com_Printf( "Core Audio: the output device changed, restarting\n" );
			ca_restartTries++;
			// a change from here on restarts it again
			__atomic_store_n( &ca_changed, 0, __ATOMIC_RELEASE );
			CA_Close();
			if ( CA_Open( qfalse ) ) {
				Com_Printf( "Core Audio: restarted (%i tries)\n", ca_restartTries );
				ca_restartTries = 0;
			}
			ca_restartTime = Sys_Milliseconds();
		}
	}
	return __atomic_load_n( &ca_dmapos, __ATOMIC_RELAXED );
}


void CA_BeginPainting( void ) {
	pthread_mutex_lock( &ca_lock );
}


void CA_Submit( void ) {
	pthread_mutex_unlock( &ca_lock );
}


/*
==============
CA_GetOutputLatency

From the last start (CA_Latency); -1 while the unit isn't playing.
==============
*/
int CA_GetOutputLatency( void ) {
	return CA_Stopped() ? -1 : ca_latency;
}

#endif // USE_COREAUDIO
