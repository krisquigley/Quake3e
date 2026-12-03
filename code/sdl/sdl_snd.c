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

#ifdef USE_LOCAL_HEADERS
#	include "SDL.h"
#else
#	include <SDL.h>
#endif

#include "../qcommon/q_shared.h"
#include "../client/snd_local.h"
#include "../client/client.h"
#include "../client/snd_thread.h"
#include "sdl_snd_native.h"
#ifdef USE_PIPEWIRE
#include "../unix/pipewire_snd.h"
#endif
#ifdef USE_COREAUDIO
#include "../unix/coreaudio_snd.h"
#endif

#if defined( USE_PIPEWIRE ) || defined( USE_COREAUDIO )
#define SND_DRIVER_DEFAULT	"auto"	// the native driver below where it runs
#else
#define SND_DRIVER_DEFAULT	"sdl"
#endif

// the native drivers (#7), in the order s_driver auto tries them; each has
// its line in s_driver's description (SNDDMA_InitNative)
static const sndNativeDriver_t snd_natives[] = {
#ifdef USE_PIPEWIRE
	{ "pipewire",
		PW_Init, PW_Shutdown, PW_GetDMAPos, PW_BeginPainting, PW_Submit, PW_GetOutputLatency, PW_MasterGain },
#endif
#ifdef USE_COREAUDIO
	{ "coreaudio",
		CA_Init, CA_Shutdown, CA_GetDMAPos, CA_BeginPainting, CA_Submit, CA_GetOutputLatency, CA_MasterGain },
#endif
	{ NULL }
};

// the native driver in use: every SNDDMA_ call goes to it, and SDL's audio
// is open for VoIP's capture only. NULL: SDL's audio plays.
static const sndNativeDriver_t *snd_native;
static qboolean snd_nativeSdlAudio;	// SDL's audio subsystem is up for capture alongside it

// read by the callback's thread (#285)
static sndAtomic_t snd_inited;

extern cvar_t *s_khz;
cvar_t *s_sdlBits;
cvar_t *s_sdlChannels;
cvar_t *s_sdlDevSamps;
cvar_t *s_sdlMixSamps;

/* The audio callback. All the magic happens here. */
// the callback's position in mono samples: written by the callback, read by
// SNDDMA_GetDMAPos on the game side (#285)
static sndAtomic_t sdl_dmapos;
static int dmasize = 0;

static SDL_AudioDeviceID sdlPlaybackDevice;

#if defined USE_VOIP && SDL_VERSION_ATLEAST( 2, 0, 5 )
#define USE_SDL_AUDIO_CAPTURE

static SDL_AudioDeviceID sdlCaptureDevice;
static cvar_t *s_sdlCapture;
static float sdlMasterGain = 1.0f;
#endif


/*
===============
SNDDMA_AudioCallback
===============
*/
static void SNDDMA_AudioCallback(void *userdata, Uint8 *stream, int len)
{
	int dmapos = Snd_AtomicGet( &sdl_dmapos );
	int pos = (dmapos * (dma.samplebits/8));
	if (pos >= dmasize)
		dmapos = pos = 0;

	if (!Snd_AtomicGet( &snd_inited ))  /* shouldn't happen, but just in case... */
	{
		Snd_AtomicSet( &sdl_dmapos, dmapos );
		memset(stream, '\0', len);
		return;
	}
	else if (dma.pull && dma.render)
	{
		/* pull rendering (#6): the backend renders the period itself. The
		   ring position moves on as if it had been read, so the device clock
		   (SNDDMA_GetDMAPos) runs on for push rendering afterwards. */
		dma.render(stream, len / (dma.channels * (dma.samplebits/8)));
		dmapos += len / (dma.samplebits/8);
		dmapos %= dmasize / (dma.samplebits/8);
	}
	else
	{
		int tobufend = dmasize - pos;  /* bytes to buffer's end. */
		int len1 = len;
		int len2 = 0;

		if (len1 > tobufend)
		{
			len1 = tobufend;
			len2 = len - len1;
		}
		memcpy(stream, dma.buffer + pos, len1);
		if (len2 <= 0)
			dmapos += (len1 / (dma.samplebits/8));
		else  /* wraparound? */
		{
			memcpy(stream+len1, dma.buffer, len2);
			dmapos = (len2 / (dma.samplebits/8));
		}
	}

	if (dmapos >= dmasize)
		dmapos = 0;
	Snd_AtomicSet( &sdl_dmapos, dmapos );

#ifdef USE_SDL_AUDIO_CAPTURE
	if (sdlMasterGain != 1.0f)
	{
		int i;
		if (dma.isfloat && (dma.samplebits == 32))
		{
			float *ptr = (float *) stream;
			len /= sizeof (*ptr);
			for (i = 0; i < len; i++, ptr++)
			{
				*ptr *= sdlMasterGain;
			}
		}
		else if (dma.samplebits == 16)
		{
			Sint16 *ptr = (Sint16 *) stream;
			len /= sizeof (*ptr);
			for (i = 0; i < len; i++, ptr++)
			{
				*ptr = (Sint16) (((float) *ptr) * sdlMasterGain);
			}
		}
		else if (dma.samplebits == 8)
		{
			Uint8 *ptr = (Uint8 *) stream;
			len /= sizeof (*ptr);
			for (i = 0; i < len; i++, ptr++)
			{
				*ptr = (Uint8) (((float) *ptr) * sdlMasterGain);
			}
		}
	}
#endif
}

static const struct
{
	uint16_t	enumFormat;
	const char	*stringFormat;
} formatToStringTable[ ] =
{
	{ AUDIO_U8,     "AUDIO_U8" },
	{ AUDIO_S8,     "AUDIO_S8" },
	{ AUDIO_U16LSB, "AUDIO_U16LSB" },
	{ AUDIO_S16LSB, "AUDIO_S16LSB" },
	{ AUDIO_U16MSB, "AUDIO_U16MSB" },
	{ AUDIO_S16MSB, "AUDIO_S16MSB" },
	{ AUDIO_F32LSB, "AUDIO_F32LSB" },
	{ AUDIO_F32MSB, "AUDIO_F32MSB" }
};

static int formatToStringTableSize = ARRAY_LEN( formatToStringTable );

/*
===============
SNDDMA_PrintAudiospec
===============
*/
static void SNDDMA_PrintAudiospec(const char *str, const SDL_AudioSpec *spec)
{
	const char *fmt = NULL;
	int i;

	Com_Printf( "%s:\n", str );

	for ( i = 0; i < formatToStringTableSize; i++ ) {
		if( spec->format == formatToStringTable[ i ].enumFormat ) {
			fmt = formatToStringTable[ i ].stringFormat;
		}
	}

	if ( fmt ) {
		Com_Printf( "  Format:   %s\n", fmt );
	} else {
		Com_Printf( "  Format:   " S_COLOR_RED "UNKNOWN\n");
	}

	Com_Printf( "  Freq:     %d\n", (int) spec->freq );
	Com_Printf( "  Samples:  %d\n", (int) spec->samples );
	Com_Printf( "  Channels: %d\n", (int) spec->channels );
}


static int SNDDMA_KHzToHz( int khz )
{
	switch ( khz )
	{
		default:
		case 22: return 22050;
		case 48: return 48000;
		case 44: return 44100;
		case 11: return 11025;
		case  8: return  8000;
	}
}


/*
===============
SNDDMA_NativeSpeed, SNDDMA_RingSamples, SNDDMA_NativePeriod

What SDL and the native drivers (sdl_snd_native.h) share: the rate asked
for, the ring's size and the callback's period.
===============
*/
int SNDDMA_NativeSpeed( void )
{
	int speed = SNDDMA_KHzToHz( s_khz->integer );
	if ( speed < dmaHints.minSpeed )
		speed = dmaHints.minSpeed;
	return speed;
}


int SNDDMA_RingSamples( int frames, int channels, int speed )
{
	int samples = frames * channels * 10;
	// a backend that can render in the callback asks for a small period,
	// and can still mix ahead into the ring instead (capture, tests, the
	// spatial backend's fallback, #90): room for its longest lead, as a
	// push period's ring has
	if ( dmaHints.render && samples < speed * channels * 17 / 100 )
		samples = speed * channels * 17 / 100;
	// whole frames, rounded up to a power of 2
	samples -= samples % channels;
	return log2pad( samples, 1 );
}


void SNDDMA_NativePeriod( byte *dst, int frames, int *pos )
{
	const int bps = dma.samplebits / 8;
	int samples = frames * dma.channels;

	if ( *pos >= (int)dma.samples )
		*pos = 0;
	if ( dma.pull && dma.render ) {
		dma.render( dst, frames );
		*pos = ( *pos + samples ) % dma.samples;
		return;
	}
	while ( samples > 0 ) {
		int n = dma.samples - *pos;
		if ( n > samples )
			n = samples;
		Com_Memcpy( dst, dma.buffer + *pos * bps, n * bps );
		dst += n * bps;
		samples -= n;
		*pos = ( *pos + n ) % dma.samples;
	}
}


/*
===============
SNDDMA_GetOutputLatency

SDL2 doesn't say how much is buffered below its callback (no call reports
the device or server latency), so -1: s_latencyTest measures it.
===============
*/
int SNDDMA_GetOutputLatency( void )
{
	if ( snd_native )
		return snd_native->GetOutputLatency();
	return -1;
}



/*
===============
SNDDMA_OpenCapture / SNDDMA_CloseCapture

VoIP's capture device, opened through SDL's audio subsystem whichever
driver plays (SDL or a native one, #7): SDL's audio must be initialised.
===============
*/
static void SNDDMA_OpenCapture( void )
{
#ifdef USE_SDL_AUDIO_CAPTURE
	// !!! FIXME: some of these SDL_OpenAudioDevice() values should be cvars.
	s_sdlCapture = Cvar_Get( "s_sdlCapture", "1", CVAR_ARCHIVE | CVAR_LATCH );
	Cvar_SetDescription( s_sdlCapture, "Set to 1 to enable SDL audio capture." );
	// !!! FIXME: pulseaudio capture records audio the entire time the program is running. https://bugzilla.libsdl.org/show_bug.cgi?id=4087
	if (Q_stricmp(SDL_GetCurrentAudioDriver(), "pulseaudio") == 0)
	{
		Com_Printf("SDL audio capture support disabled for pulseaudio (https://bugzilla.libsdl.org/show_bug.cgi?id=4087)\n");
	}
	else if (!s_sdlCapture->integer)
	{
		Com_Printf("SDL audio capture support disabled by user ('+set s_sdlCapture 1' to enable)\n");
	}
#if USE_MUMBLE
	else if (cl_useMumble->integer)
	{
		Com_Printf("SDL audio capture support disabled for Mumble support\n");
	}
#endif
	else
	{
		/* !!! FIXME: list available devices and let cvar specify one, like OpenAL does */
		SDL_AudioSpec spec;
		SDL_zero(spec);
		spec.freq = 48000;
		spec.format = AUDIO_S16SYS;
		spec.channels = 1;
		spec.samples = VOIP_MAX_PACKET_SAMPLES * 4;
		sdlCaptureDevice = SDL_OpenAudioDevice(NULL, SDL_TRUE, &spec, NULL, 0);
		Com_Printf( "SDL capture device %s.\n",
				    (sdlCaptureDevice == 0) ? "failed to open" : "opened");
	}

	sdlMasterGain = 1.0f;
#endif
}


static void SNDDMA_CloseCapture( void )
{
#ifdef USE_SDL_AUDIO_CAPTURE
	if (sdlCaptureDevice)
	{
		Com_Printf("Closing SDL audio capture device...\n");
		SDL_CloseAudioDevice(sdlCaptureDevice);
		Com_Printf("SDL audio capture device closed.\n");
		sdlCaptureDevice = 0;
	}
#endif
}


/*
===============
SNDDMA_InitNative

s_driver, as on Windows (win_snd.c): the native driver it names, or for
auto the first in snd_natives that starts, with SDL's audio alongside for
VoIP's capture. Under auto, a driver asked of SDL (the test scripts'
"dummy", for one) is SDL's to open, and SDL_AUDIODRIVER naming a native
driver picks that one. qfalse: SDL's audio plays.
===============
*/
static qboolean SNDDMA_InitNative( void )
{
	const char *sdlDriver = getenv( "SDL_AUDIODRIVER" );
	const sndNativeDriver_t *d, *want = NULL;
	qboolean named = qfalse;
	cvar_t *s_driver;

	s_driver = Cvar_Get( "s_driver", SND_DRIVER_DEFAULT, CVAR_LATCH | CVAR_ARCHIVE_ND );
	// static text, one line per native driver this build has (snd_natives)
	Cvar_SetDescription( s_driver, "Sound output driver:\n"
#if defined( USE_PIPEWIRE ) || defined( USE_COREAUDIO )
		" auto - the native driver below where it runs, otherwise SDL; SDL when the SDL_AUDIODRIVER environment variable names another driver\n"
#endif
#ifdef USE_PIPEWIRE
		" pipewire - a PipeWire stream (libpipewire-0.3, s_pipewireLib), on Linux; SDL if it doesn't start\n"
#endif
#ifdef USE_COREAUDIO
		" coreaudio - Core Audio's output unit on the default output device, on macOS; SDL if it doesn't start\n"
#endif
		" sdl - SDL2's audio (every platform)\n" );

	if ( !Q_stricmp( s_driver->string, "sdl" ) )
		return qfalse;
	for ( d = snd_natives; d->name; d++ ) {
		if ( !Q_stricmp( s_driver->string, d->name ) ) {
			want = d;
			named = qtrue;
		}
	}
	if ( !want ) {
		if ( Q_stricmp( s_driver->string, "auto" ) )
			Com_Printf( S_COLOR_YELLOW "s_driver %s: not in this build, using %s\n", s_driver->string, snd_natives[0].name ? "auto" : "sdl" );
		if ( !snd_natives[0].name )
			return qfalse;
		if ( sdlDriver && sdlDriver[0] ) {
			for ( d = snd_natives; d->name; d++ ) {
				if ( !Q_stricmp( sdlDriver, d->name ) )
					want = d;
			}
			if ( !want ) {
				Com_Printf( "s_driver auto: SDL_AUDIODRIVER is %s, using sdl\n", sdlDriver );
				return qfalse;
			}
		}
	}

	// the one wanted alone, else each in turn
	for ( d = want ? want : snd_natives; d->name; d++ ) {
		if ( d->Init() ) {
			snd_native = d;
			// SDL's audio for VoIP's capture device only: the native driver plays
			if ( SDL_InitSubSystem( SDL_INIT_AUDIO ) == 0 ) {
				snd_nativeSdlAudio = qtrue;
				Com_Printf( "SDL audio driver is \"%s\" (capture only).\n", SDL_GetCurrentAudioDriver() );
				SNDDMA_OpenCapture();
			} else {
				Com_Printf( "SDL_InitSubSystem( SDL_INIT_AUDIO ) failed (%s): no capture\n", SDL_GetError() );
			}
			return qtrue;
		}
		if ( want )
			break;
	}
	if ( named )
		Com_Printf( S_COLOR_YELLOW "s_driver %s: it didn't start, using sdl\n", want->name );
	return qfalse;
}


/*
===============
SNDDMA_Init
===============
*/
qboolean SNDDMA_Init( void )
{
	SDL_AudioSpec desired;
	SDL_AudioSpec obtained;
	int tmp;

	if ( Snd_AtomicGet( &snd_inited ) || snd_native )
		return qtrue;

	//if ( !s_sdlBits )
	{
		s_sdlBits = Cvar_Get( "s_sdlBits", "16", CVAR_ARCHIVE_ND | CVAR_LATCH );
		Cvar_CheckRange( s_sdlBits, "8", "16", CV_INTEGER );
		Cvar_SetDescription( s_sdlBits, "Bits per-sample to request for SDL audio output (possible options: 8 or 16). When set to 0 it uses 16." );

		s_sdlChannels = Cvar_Get( "s_sdlChannels", "2", CVAR_ARCHIVE_ND | CVAR_LATCH );
		Cvar_CheckRange( s_sdlChannels, "1", "2", CV_INTEGER );
		Cvar_SetDescription( s_sdlChannels, "Number of audio channels to request for SDL audio output. The Quake 3 audio mixer only supports mono and stereo. Additional channels are silent." );

		s_sdlDevSamps = Cvar_Get( "s_sdlDevSamps", "0", CVAR_ARCHIVE_ND | CVAR_LATCH );
		Cvar_SetDescription( s_sdlDevSamps, "Number of audio samples to provide to the SDL audio output device. When set to 0 it picks a value based on s_sdlSpeed." );
		s_sdlMixSamps = Cvar_Get( "s_sdlMixSamps", "0", CVAR_ARCHIVE_ND | CVAR_LATCH );
		Cvar_SetDescription( s_sdlMixSamps, "Number of audio samples for Quake 3's audio mixer when using SDL audio output." );
	}

	// a native driver (#7), else SDL's audio
	if ( SNDDMA_InitNative() )
		return qtrue;

	Com_Printf( "SDL_Init( SDL_INIT_AUDIO )... " );

	if ( SDL_Init( SDL_INIT_AUDIO ) != 0 )
	{
		Com_Printf( "FAILED (%s)\n", SDL_GetError() );
		return qfalse;
	}

	Com_Printf( "OK\n" );

	Com_Printf( "SDL audio driver is \"%s\".\n", SDL_GetCurrentAudioDriver() );

	memset( &desired, '\0', sizeof (desired) );
	memset( &obtained, '\0', sizeof (obtained) );

	desired.freq = SNDDMA_NativeSpeed();

	tmp = s_sdlBits->integer;
	if ( tmp < 16 )
		tmp = 8;

	desired.format = ((tmp == 16) ? AUDIO_S16SYS : AUDIO_U8);

	// I dunno if this is the best idea, but I'll give it a try...
	//  should probably check a cvar for this...
	if ( s_sdlDevSamps->integer )
		desired.samples = s_sdlDevSamps->value;
	else if ( dmaHints.deviceSamples )
		desired.samples = dmaHints.deviceSamples;
	else
	{
		// just pick a sane default.
		if (desired.freq <= 11025)
			desired.samples = 256;
		else if (desired.freq <= 22050)
			desired.samples = 512;
		else if (desired.freq <= 44100)
			desired.samples = 1024;
		else
			desired.samples = 2048;  // (*shrug*)
	}

	desired.channels = s_sdlChannels->integer;
	desired.callback = SNDDMA_AudioCallback;

	// pull rendering renders whole periods: SDL converts to the device's own
	// period rather than changing the size of each callback
	sdlPlaybackDevice = SDL_OpenAudioDevice( NULL, SDL_FALSE, &desired, &obtained,
		dmaHints.render ? ( SDL_AUDIO_ALLOW_ANY_CHANGE & ~SDL_AUDIO_ALLOW_SAMPLES_CHANGE ) : SDL_AUDIO_ALLOW_ANY_CHANGE );
	if ( sdlPlaybackDevice == 0 )
	{
		Com_Printf( "SDL_OpenAudioDevice() failed: %s\n", SDL_GetError() );
		SDL_QuitSubSystem( SDL_INIT_AUDIO );
		return qfalse;
	}

	SNDDMA_PrintAudiospec( "SDL_AudioSpec", &obtained );

	// dma.samples needs to be big, or id's mixer will just refuse to
	//  work at all; we need to keep it significantly bigger than the
	//  amount of SDL callback samples, and just copy a little each time
	//  the callback runs.
	// 32768 is what the OSS driver filled in here on my system. I don't
	//  know if it's a good value overall, but at least we know it's
	//  reasonable...this is why I let the user override.
	tmp = s_sdlMixSamps->integer;
	if ( !tmp )
		tmp = SNDDMA_RingSamples( obtained.samples, obtained.channels, obtained.freq );

	// samples must be divisible by number of channels
	tmp -= tmp % obtained.channels;
	// round up to next power of 2
	tmp = log2pad( tmp, 1 );

	Snd_AtomicSet( &sdl_dmapos, 0 );
	dma.samplebits = SDL_AUDIO_BITSIZE( obtained.format );
	dma.isfloat = SDL_AUDIO_ISFLOAT( obtained.format );
	dma.driver = "SDL";
	dma.channels = obtained.channels;
	dma.samples = tmp;
	dma.fullsamples = dma.samples / dma.channels;
	dma.submission_chunk = 1;
	dma.speed = obtained.freq;
	// pull rendering: off until the backend has its mixer set up
	dma.render = dmaHints.render;
	dma.pull = 0;
	dma.period = obtained.samples;
	dma.threadSafe = 1;
	dmasize = (dma.samples * (dma.samplebits/8));
	dma.buffer = calloc(1, dmasize);

	SNDDMA_OpenCapture();

	// set before the callback starts, and cleared in SNDDMA_Shutdown after
	// SDL_CloseAudioDevice has stopped it (#285)
	Snd_AtomicSet( &snd_inited, 1 );

	Com_Printf("Starting SDL audio callback...\n");
	SDL_PauseAudioDevice(sdlPlaybackDevice, 0);  // start callback.
	// don't unpause the capture device; we'll do that in StartCapture.

	Com_Printf("SDL audio initialized.\n");
	return qtrue;
}


/*
===============
SNDDMA_GetDMAPos
===============
*/
int SNDDMA_GetDMAPos( void )
{
	if ( snd_native )
		return snd_native->GetDMAPos();
	return Snd_AtomicGet( &sdl_dmapos );
}


/*
===============
SNDDMA_Shutdown
===============
*/
void SNDDMA_Shutdown( void )
{
	if ( snd_native )
	{
		snd_native->Shutdown();
		snd_native = NULL;
		SNDDMA_CloseCapture();
		if ( snd_nativeSdlAudio )
			SDL_QuitSubSystem( SDL_INIT_AUDIO );
		snd_nativeSdlAudio = qfalse;
		return;
	}
	if (sdlPlaybackDevice != 0)
	{
		Com_Printf("Closing SDL audio playback device...\n");
		SDL_CloseAudioDevice(sdlPlaybackDevice);
		Com_Printf("SDL audio playback device closed.\n");
		sdlPlaybackDevice = 0;
	}

	SNDDMA_CloseCapture();

	SDL_QuitSubSystem(SDL_INIT_AUDIO);
	free(dma.buffer);
	dma.buffer = NULL;
	dma.render = NULL;
	dma.pull = 0;
	dmasize = 0;
	Snd_AtomicSet( &sdl_dmapos, 0 );
	Snd_AtomicSet( &snd_inited, 0 );
	Com_Printf("SDL audio shut down.\n");
}


/*
===============
SNDDMA_Submit

Send sound to device if buffer isn't really the dma buffer
===============
*/
void SNDDMA_Submit( void )
{
	if ( snd_native )
	{
		snd_native->Submit();
		return;
	}
	SDL_UnlockAudioDevice( sdlPlaybackDevice );
}


/*
===============
SNDDMA_BeginPainting
===============
*/
void SNDDMA_BeginPainting( void )
{
	if ( snd_native )
	{
		snd_native->BeginPainting();
		return;
	}
	SDL_LockAudioDevice( sdlPlaybackDevice );
}


#ifdef USE_VOIP
void SNDDMA_StartCapture(void)
{
#ifdef USE_SDL_AUDIO_CAPTURE
	if (sdlCaptureDevice)
	{
		SDL_ClearQueuedAudio(sdlCaptureDevice);
		SDL_PauseAudioDevice(sdlCaptureDevice, 0);
	}
#endif
}


int SNDDMA_AvailableCaptureSamples(void)
{
#ifdef USE_SDL_AUDIO_CAPTURE
	// divided by 2 to convert from bytes to (mono16) samples.
	return sdlCaptureDevice ? (SDL_GetQueuedAudioSize(sdlCaptureDevice) / 2) : 0;
#else
	return 0;
#endif
}


void SNDDMA_Capture(int samples, byte *data)
{
#ifdef USE_SDL_AUDIO_CAPTURE
	// multiplied by 2 to convert from (mono16) samples to bytes.
	if (sdlCaptureDevice)
	{
		SDL_DequeueAudio(sdlCaptureDevice, data, samples * 2);
	}
	else
#endif
	{
		SDL_memset(data, '\0', samples * 2);
	}
}

void SNDDMA_StopCapture(void)
{
#ifdef USE_SDL_AUDIO_CAPTURE
	if (sdlCaptureDevice)
	{
		SDL_PauseAudioDevice(sdlCaptureDevice, 1);
	}
#endif
}

void SNDDMA_MasterGain( float val )
{
#ifdef USE_SDL_AUDIO_CAPTURE
	// the callback reads it under the device's lock (#285)
	if ( sdlPlaybackDevice )
		SDL_LockAudioDevice( sdlPlaybackDevice );
	sdlMasterGain = val;
	if ( sdlPlaybackDevice )
		SDL_UnlockAudioDevice( sdlPlaybackDevice );
#endif
	{
		const sndNativeDriver_t *d;
		for ( d = snd_natives; d->name; d++ )
			d->MasterGain( val );
	}
}
#endif
