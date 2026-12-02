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
#ifndef TR_SHADER_COMMON_H
#define TR_SHADER_COMMON_H

// tr_shader_common.h -- shared between the shader code in renderercommon (tr_shader_parse.c,
// the script parser, and tr_shader_registry.c, registration and lookup) and each renderer's
// tr_shader.c (FinishShader); include after the renderer's tr_local.h

#define generateHashValue Com_GenerateHashValue

// colour generation (rgbGen, alphaGen, constantColor, ...) of a shader stage: Vulkan keeps it
// per texture bundle, OpenGL per stage
#ifdef USE_VULKAN
#define STAGE_CGEN( stage ) ( (stage)->bundle[0] )
#else
#define STAGE_CGEN( stage ) ( *(stage) )
#endif

// the shader is parsed into these global variables, then copied into
// dynamically allocated memory if it is valid.
extern shaderStage_t	stages[MAX_SHADER_STAGES];
extern shader_t			shader;
extern texModInfo_t		texMods[MAX_SHADER_STAGES][TR_MAX_TEXMODS+1];

// tr_shader_parse.c
qboolean ParseShader( const char **text );
const char *FindShaderInShaderText( const char *shadername );
void ScanAndLoadShaderFiles( void );

// tr_shader_registry.c
void ComputeStageIteratorFunc( void );
#ifdef USE_PMLIGHT
void FindLightingStage( const int stage );
#endif
shader_t *GeneratePermanentShader( void );

// each renderer's tr_shader.c
shader_t *FinishShader( void );

#endif // TR_SHADER_COMMON_H
