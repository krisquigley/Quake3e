// SPDX-License-Identifier: GPL-2.0-or-later
/*
Quake3e (#143): the engine's botlib headers that define the AAS world, for
bspc's own translation units.

aas_t (botlib/be_aas_def.h) holds char arrays of MAX_PATH, which the engine's
botlib files compile as MAX_QPATH (64), while bspc's l_utils.h makes MAX_PATH
8192 for its own file names. bspc and botlib share the one aasworld, so here
MAX_PATH is 64 while be_aas_def.h is read, and bspc's value is restored after.
bspc_engine.c checks at start-up that both sides agree on sizeof(aas_t).
*/
#ifndef BSPC_AAS_WORLD_H
#define BSPC_AAS_WORLD_H

#include "botlib/be_aas.h"

#pragma push_macro("MAX_PATH")
#undef MAX_PATH
#define MAX_PATH 64		// MAX_QPATH in the engine's q_shared.h
#include "botlib/be_aas_def.h"
#pragma pop_macro("MAX_PATH")

// sizeof(aas_t) as the engine's botlib files see it (bspc_engine.c)
extern const size_t bspc_engine_aas_size;

#endif
