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
#ifndef TR_SHADER_PARSE_H
#define TR_SHADER_PARSE_H

// tr_shader_parse.h -- shared between renderercommon/tr_shader_parse.c (the shader script
// parser) and each renderer's tr_shader.c; include after the renderer's tr_local.h

#define generateHashValue Com_GenerateHashValue

// the shader is parsed into these global variables, then copied into
// dynamically allocated memory if it is valid.
extern shaderStage_t	stages[MAX_SHADER_STAGES];
extern shader_t			shader;
extern texModInfo_t		texMods[MAX_SHADER_STAGES][TR_MAX_TEXMODS+1];

qboolean ParseShader( const char **text );
const char *FindShaderInShaderText( const char *shadername );
void ScanAndLoadShaderFiles( void );

#endif // TR_SHADER_PARSE_H
