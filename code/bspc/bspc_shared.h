// SPDX-License-Identifier: GPL-2.0-or-later
/*
Quake3e: what the engine's botlib headers need from qcommon/q_shared.h, for
bspc's own translation units, which use bspc's types (l_cmd.h, l_math.h)
instead of q_shared.h. The layouts must match q_shared.h.
*/
#ifndef BSPC_SHARED_H
#define BSPC_SHARED_H

#define __Q_SHARED_H	// the engine's q_shared.h include guard: skip it here

// botlib/l_precomp.h defines pc_token_t for BSPC only when q_shared.h hasn't
// been included; with the guard above set, it is defined here (as q_shared.h does)
#ifndef MAX_TOKENLENGTH
#define MAX_TOKENLENGTH		1024
#endif
typedef struct pc_token_s
{
	int type;
	int subtype;
	int intvalue;
	float floatvalue;
	char string[MAX_TOKENLENGTH];
} pc_token_t;

// engine functions the botlib files call, which q_shared.h and qcommon.h would
// declare; defined in bspc_engine.c. Declared here so that none is implicitly
// int (Sys_FOpen returns a pointer).
#include <stdio.h>
#include <stdarg.h>
FILE *Sys_FOpen( const char *ospath, const char *mode );
int Q_vsnprintf( char *str, size_t size, const char *format, va_list ap );
int Com_sprintf( char *dest, int size, const char *fmt, ... );
void Q_strcat( char *dest, int size, const char *src );

#endif
