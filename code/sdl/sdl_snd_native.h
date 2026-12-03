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
 * sdl_snd_native.h -- the native output drivers of the SDL builds (#7):
 * PipeWire on Linux (code/unix/pipewire_snd.c), Core Audio on macOS
 * (code/unix/coreaudio_snd.c). sdl_snd.c hands every SNDDMA_ call to the
 * one s_driver picks, and plays through SDL's own audio when none is picked
 * or none starts. A driver is added with its functions, one entry in
 * sdl_snd.c's list (snd_natives), and its line in s_driver's description
 * (SNDDMA_InitNative), which is static text so that the generated cvar
 * reference (tools/docs/cvar_reference.py) can read it.
 */
#ifndef SDL_SND_NATIVE_H
#define SDL_SND_NATIVE_H

typedef struct {
	const char	*name;		// s_driver's value, and SDL_AUDIODRIVER's for the same system (s_driver auto then takes this one)
	qboolean	(*Init)( void );	// sets dma up; qfalse, with nothing left open, when it can't play
	void		(*Shutdown)( void );
	int			(*GetDMAPos)( void );
	void		(*BeginPainting)( void );
	void		(*Submit)( void );
	int			(*GetOutputLatency)( void );
	void		(*MasterGain)( float val );	// VoIP's ducking of the output while it captures
} sndNativeDriver_t;

// the rate a driver asks for: s_khz, raised to the backend's minimum
// (dmaHints.minSpeed), as for SDL
int		SNDDMA_NativeSpeed( void );

// the size of a driver's dma.buffer ring in mono samples, for callbacks of
// up to `frames` frames: ten of them, and with a backend that can render in
// the callback (dmaHints.render), room for its longest lead when it mixes
// ahead instead; a power of two
int		SNDDMA_RingSamples( int frames, int channels, int speed );

/*
A period for the device, from its callback: rendered by the backend (pull
rendering, #6) or read from the dma.buffer ring at *pos (mono samples,
wrapping), as SDL's callback does. *pos moves on either way, so the device
clock (SNDDMA_GetDMAPos) runs on for push rendering afterwards. The driver
holds the lock that SNDDMA_BeginPainting and SNDDMA_Submit take.
*/
void	SNDDMA_NativePeriod( byte *dst, int frames, int *pos );

#endif
