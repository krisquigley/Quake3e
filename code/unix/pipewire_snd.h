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
 * pipewire_snd.h -- sound output on a PipeWire stream (#7, stage 4), for
 * the SDL builds on Linux. sdl_snd.c hands the SNDDMA_* calls to these
 * while PipeWire is the driver in use (s_driver auto or pipewire).
 *
 * libpipewire-0.3 is loaded at run time, so the engine runs without it;
 * the driver is built only where its headers are (USE_PIPEWIRE, from
 * pkg-config in the Makefile).
 */
#ifndef PIPEWIRE_SND_H
#define PIPEWIRE_SND_H

// opens the stream; qfalse (and nothing left open) when PipeWire isn't there
qboolean	PW_Init( void );
void		PW_Shutdown( void );
int			PW_GetDMAPos( void );
void		PW_BeginPainting( void );
void		PW_Submit( void );
int			PW_GetOutputLatency( void );
// VoIP's ducking of the output while capturing (SNDDMA_MasterGain)
void		PW_MasterGain( float val );

#endif
