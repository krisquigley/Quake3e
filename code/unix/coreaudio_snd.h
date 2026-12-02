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
 * coreaudio_snd.h -- sound output through Core Audio (#7, stage 2), for the
 * SDL builds on macOS. sdl_snd.c hands the SNDDMA_* calls to these while
 * Core Audio is the driver in use (s_driver auto or coreaudio).
 */
#ifndef COREAUDIO_SND_H
#define COREAUDIO_SND_H

// opens the output; qfalse (and nothing left open) when it can't play
qboolean	CA_Init( void );
void		CA_Shutdown( void );
int			CA_GetDMAPos( void );
void		CA_BeginPainting( void );
void		CA_Submit( void );
int			CA_GetOutputLatency( void );
// VoIP's ducking of the output while capturing (SNDDMA_MasterGain)
void		CA_MasterGain( float val );

#endif
