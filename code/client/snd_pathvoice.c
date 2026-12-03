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
 * snd_pathvoice.c -- the engine's paths through the HRTF renderer (see
 * snd_pathvoice.h)
 *
 * The input is split once into the paths' three bands (PTH_Split); each
 * path's voice takes the sum of the bands weighted by its gains, which move
 * linearly across the block. A path's arrival glides in the world frame
 * towards the latest search's (time constant PTH_GLIDE_TIME, as the searches
 * come several blocks apart) and is turned into the listener's frame every
 * block, so it follows the listener's head at once. Without a renderer the
 * paths are panned as the mixer pans a sound: 0.5 (1 + left) to the left ear.
 */

#include "snd_pathvoice.h"
#include "../qcommon/qcommon.h"

#define PTH_MATCH_ANGLE		45.0f		// degrees: a path keeps the voice playing within this
#define PTH_GLIDE_TIME		0.05f		// seconds
#define PTH_MAX_BLOCK		1024


void PTHV_Init( pthVoices_t *pv, const sndRenderer_t *renderer, srBus_t *bus, float rate ) {
	Com_Memset( pv, 0, sizeof( *pv ) );
	pv->renderer = renderer;
	pv->bus = bus;
	pv->rate = rate;
	PTH_InitSplit( &pv->split, rate );
}


void PTHV_CreateVoices( pthVoices_t *pv ) {
	int k;
	if ( !pv->renderer )
		return;
	for ( k = 0; k < PTH_MAX_PATHS; k++ ) {
		if ( !pv->v[k].voice )
			pv->v[k].voice = pv->renderer->CreateVoice( pv->bus );
	}
}


void PTHV_Free( pthVoices_t *pv ) {
	int k;
	for ( k = 0; k < PTH_MAX_PATHS; k++ ) {
		if ( pv->v[k].voice && pv->renderer )
			pv->renderer->ReleaseVoice( &pv->v[k].voice );
	}
	Com_Memset( pv, 0, sizeof( *pv ) );
}


qboolean PTHV_Playing( const pthVoices_t *pv ) {
	int k;
	for ( k = 0; k < PTH_MAX_PATHS; k++ ) {
		if ( pv->v[k].live || pv->v[k].playing )
			return qtrue;
	}
	return qfalse;
}


void PTHV_SetPaths( pthVoices_t *pv, const pthPath_t *paths, int n ) {
	const float cosMatch = cosf( DEG2RAD( PTH_MATCH_ANGLE ) );
	qboolean matched[PTH_MAX_PATHS];
	int i, k, b;

	Com_Memset( matched, 0, sizeof( matched ) );
	for ( i = 0; i < n; i++ ) {
		const pthPath_t *p = &paths[i];
		pthVoice_t *v;
		float bestDot = cosMatch;
		int best = -1;
		// the voice playing nearest this path's direction, else a quiet one, else one fading out
		for ( k = 0; k < PTH_MAX_PATHS; k++ ) {
			if ( !matched[k] && pv->v[k].live && DotProduct( pv->v[k].target, p->arrival ) >= bestDot ) {
				bestDot = DotProduct( pv->v[k].target, p->arrival );
				best = k;
			}
		}
		for ( k = 0; best < 0 && k < PTH_MAX_PATHS; k++ ) {
			if ( !matched[k] && !pv->v[k].live && !pv->v[k].playing )
				best = k;
		}
		for ( k = 0; best < 0 && k < PTH_MAX_PATHS; k++ ) {
			if ( !matched[k] && !pv->v[k].live )
				best = k;
		}
		if ( best < 0 )
			continue;
		matched[best] = qtrue;
		v = &pv->v[best];
		if ( !v->playing ) {
			// a new sound from this side: no glide from where an old one was
			VectorCopy( p->arrival, v->dir );
			VectorClear( v->heard );
			for ( b = 0; b < PTH_BANDS; b++ )
				v->gain[b] = 0.0f;
			if ( v->voice )
				pv->renderer->ResetVoice( v->voice );
		}
		VectorCopy( p->arrival, v->target );
		for ( b = 0; b < PTH_BANDS; b++ )
			v->targetGain[b] = p->gain[b];
	}
	for ( k = 0; k < PTH_MAX_PATHS; k++ )
		pv->v[k].live = matched[k];
}


void PTHV_Render( pthVoices_t *pv, const float *mono, vec3_t axis[3], int n, float *outL, float *outR ) {
	float bands[PTH_BANDS][PTH_MAX_BLOCK], in[PTH_MAX_BLOCK], l[PTH_MAX_BLOCK], r[PTH_MAX_BLOCK];
	const float glide = 1.0f - expf( -n / ( pv->rate * PTH_GLIDE_TIME ) );
	const float step = 1.0f / n;
	int i, k, b;

	if ( n > PTH_MAX_BLOCK || !PTHV_Playing( pv ) )
		return;
	for ( i = 0; i < n; i++ ) {
		float s[PTH_BANDS];
		PTH_Split( &pv->split, mono ? mono[i] : 0.0f, s );
		for ( b = 0; b < PTH_BANDS; b++ )
			bands[b][i] = s[b];
	}

	for ( k = 0; k < PTH_MAX_PATHS; k++ ) {
		pthVoice_t *v = &pv->v[k];
		float g1[PTH_BANDS], start[3], end[3];
		qboolean silent = qtrue;
		if ( !v->live && !v->playing )
			continue;

		for ( b = 0; b < PTH_BANDS; b++ ) {
			g1[b] = v->live ? v->targetGain[b] : 0.0f;
			if ( g1[b] > 0.0f )
				silent = qfalse;
		}
		for ( i = 0; i < 3; i++ )
			v->dir[i] += glide * ( v->target[i] - v->dir[i] );
		VectorNormalize( v->dir );
		for ( i = 0; i < 3; i++ )
			end[i] = DotProduct( v->dir, axis[i] );
		if ( VectorCompare( v->heard, vec3_origin ) )
			VectorCopy( end, start );		// the voice's first block
		else
			VectorCopy( v->heard, start );

		for ( i = 0; i < n; i++ ) {
			const float t = step * ( i + 1 );
			float x = 0.0f;
			for ( b = 0; b < PTH_BANDS; b++ )
				x += ( v->gain[b] + ( g1[b] - v->gain[b] ) * t ) * bands[b][i];
			in[i] = x;
		}
		if ( v->voice ) {
			srPose_t ps, pe;
			VectorCopy( start, ps.dir );
			VectorCopy( end, pe.dir );
			ps.width = pe.width = 0.0f;
			ps.distance = pe.distance = 0.0f;	// round corners: never near
			pv->renderer->Process( v->voice, in, &ps, &pe, l, r );
			for ( i = 0; i < n; i++ ) {
				outL[i] += l[i];
				outR[i] += r[i];
			}
		} else {
			const float wl = 0.5f * ( 1.0f + end[1] ), wr = 0.5f * ( 1.0f - end[1] );
			for ( i = 0; i < n; i++ ) {
				outL[i] += in[i] * wl;
				outR[i] += in[i] * wr;
			}
		}

		VectorCopy( end, v->heard );
		for ( b = 0; b < PTH_BANDS; b++ )
			v->gain[b] = g1[b];
		if ( !silent ) {
			v->playing = qtrue;
			v->tail = 1;				// a block of silence through the filters after the gains reach 0
		} else if ( v->tail > 0 ) {
			v->tail--;
		} else {
			v->playing = qfalse;
		}
	}
}
