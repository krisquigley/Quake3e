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
#ifndef TR_IMAGE_LOAD_H
#define TR_IMAGE_LOAD_H

// tr_image_load.h -- shared between renderercommon/tr_image_load.c (finding, loading and
// preparing images) and each renderer's tr_image.c (creating and uploading textures);
// include after the renderer's tr_local.h

#define FILE_HASH_SIZE		1024
extern	image_t		*hashTable[FILE_HASH_SIZE];

// return a hash value for the filename
#define generateHashValue(fname) Com_GenerateHashValue((fname),FILE_HASH_SIZE)

// set by R_SetColorMappings in each tr_image.c, which also uses them for hardware gamma
// (R_GammaCorrect, GLimp_SetGamma); R_LightScaleTexture uses them when preparing images
extern	byte	s_intensitytable[256];
extern	byte	s_gammatable[256];

void ResampleTexture( unsigned *in, int inwidth, int inheight, unsigned *out, int outwidth, int outheight );
void R_LightScaleTexture( byte *in, int inwidth, int inheight, qboolean only_gamma );
void R_MipMap( byte *out, byte *in, int width, int height );
void R_BlendOverTexture( byte *data, int pixelCount, int mipLevel );
qboolean RawImage_HasAlpha( const byte *scan, const int numPixels );
void R_CreateBuiltinImages( void );

#endif // TR_IMAGE_LOAD_H
