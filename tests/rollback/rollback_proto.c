/*
rollback_proto.c -- issue #44: is rollback netcode workable for physics melee?

Two fighters, each a kinematic capsule with a dynamic Jolt sword that is
driven towards a pose by velocity (so swords deflect off each other and
off bodies), simulated at a fixed 60 Hz on two peers over a simulated
connection. Only inputs go over the wire. Each peer predicts the remote
player's input (repeats the last one, or also extrapolates its aim), and
when the real input arrives and differs, rewinds to that tick and
re-simulates to the present.

Scripted fighters stand in for players: they close in, circle, swing
three kinds of attack, and block when they see a swing coming. They
decide from their own peer's view, mispredictions included, the way a
player would.

Measured per run:
  - rollbacks per second, frames re-simulated
  - correction size: how far the opponent, their sword tip, and your own
    body jump when a rollback lands, with and without blending
  - hits shown and then taken back, and hits that appear late
  - CPU time per frame, including re-simulation
and it checks that both peers end bit-identical to a run that had every
input on time.

    rollback_proto [--latency TICKS] [--jitter TICKS] [--loss PCT] [--delay TICKS]
                   [--predict repeat|aim] [--seconds N] [--seed N] [--matrix]

--matrix runs the comparison table in tests/rollback/README.md.
Exit status 1 if any run's peers don't match the reference run.
*/

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "phys_public.h"

#define TICK_HZ			60
#define DT				( 1.0f / TICK_HZ )
#define MAX_SECONDS		300
#define MAX_TICKS		( MAX_SECONDS * TICK_HZ + 64 )
#define HISTORY			64			/* saved states: the furthest a rollback can reach */
#define SAVE_BYTES		( 64 * 1024 )
#define REDUNDANCY		16			/* each packet carries the last 16 inputs */

#define MOVED_TICKS		6			/* a hit this close to where it was is the same hit, moved */
#define YAW_UNITS		65536		/* yaw in 1/65536 turns */
#define PI_F			3.14159265f

/* ---------------------------------------------------------------------- */
/* inputs */

#define BT_SWING_H		1			/* horizontal swing */
#define BT_SWING_V		2			/* overhead */
#define BT_THRUST		4
#define BT_BLOCK		8

typedef struct {
	int		fwd, right;				/* -1, 0, 1 */
	int		buttons;
	int		yaw;					/* aim, 0..65535 */
} input_t;

/* ---------------------------------------------------------------------- */
/* game state: everything a rollback restores besides the physics world */

typedef struct {
	float	pos[2];
	float	vel[2];					/* knockback, decays */
	int		yaw;
	int		prevButtons;
	int		swing;					/* 0, or 1..3 = BT_SWING_H, V, THRUST as index */
	int		swingFrame;
	int		swingHit;				/* this swing has landed */
	int		block;
	int		stun;
	int		hp;
	int		hits, deaths;
} player_t;

typedef struct {
	player_t	p[2];
} game_t;

/* events in a tick, for counting hits that a rollback adds or takes away */
#define EV_HIT0			1			/* player 0 hit player 1 */
#define EV_HIT1			2
#define EV_BLOCK0		4			/* player 0's attack was blocked */
#define EV_BLOCK1		8
#define EV_CLASH		16

/* windup, strike, recover frames per swing type */
static const int swingTimes[4][3] = { { 0, 0, 0 }, { 8, 10, 8 }, { 10, 8, 8 }, { 6, 6, 8 } };

/* ---------------------------------------------------------------------- */
/* a simulation: physics world + game state + history */

typedef struct {
	physWorld_t		*world;
	physBody_t		body[2], sword[2];
	game_t			game;
	unsigned char	*save[HISTORY];		/* physics state at the start of tick t, slot t % HISTORY */
	int				saveSize[HISTORY];
	game_t			gameSave[HISTORY];
	int				events[MAX_TICKS];
	unsigned long long	hash[MAX_TICKS];	/* state after tick t */
} sim_t;

/* ---------------------------------------------------------------------- */
/* small maths */

static void QuatMul( const float a[4], const float b[4], float o[4] ) {
	float r[4];
	r[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
	r[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
	r[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
	r[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
	memcpy( o, r, sizeof( r ) );
}

static void QuatRotate( const float q[4], const float v[3], float o[3] ) {
	float t[3], c[3];
	t[0] = 2.0f * ( q[1] * v[2] - q[2] * v[1] );
	t[1] = 2.0f * ( q[2] * v[0] - q[0] * v[2] );
	t[2] = 2.0f * ( q[0] * v[1] - q[1] * v[0] );
	c[0] = q[1] * t[2] - q[2] * t[1];
	c[1] = q[2] * t[0] - q[0] * t[2];
	c[2] = q[0] * t[1] - q[1] * t[0];
	o[0] = v[0] + q[3] * t[0] + c[0];
	o[1] = v[1] + q[3] * t[1] + c[1];
	o[2] = v[2] + q[3] * t[2] + c[2];
}

/* yaw about Z, then pitch (raises the X axis towards Z) */
static void BladeQuat( float yaw, float pitch, float q[4] ) {
	float qz[4] = { 0, 0, sinf( yaw * 0.5f ), cosf( yaw * 0.5f ) };
	float qy[4] = { 0, sinf( -pitch * 0.5f ), 0, cosf( -pitch * 0.5f ) };
	QuatMul( qz, qy, q );
}

static float YawRad( int yaw ) {
	return (float)yaw * ( 2.0f * PI_F / YAW_UNITS );
}

static int YawDelta( int to, int from ) {
	return ( ( to - from + YAW_UNITS / 2 ) & ( YAW_UNITS - 1 ) ) - YAW_UNITS / 2;
}

static float Lerp( float a, float b, float f ) {
	return a + ( b - a ) * f;
}

static unsigned long long Fnv( unsigned long long h, const void *data, int size ) {
	const unsigned char *p = data;
	int i;
	for ( i = 0; i < size; i++ ) {
		h = ( h ^ p[i] ) * 1099511628211ull;
	}
	return h;
}

/* ---------------------------------------------------------------------- */
/* sword poses */

#define BLADE_HALF		24.0f
#define CAPSULE_RADIUS	14.0f
#define CAPSULE_HALF	22.0f
#define CAPSULE_Z		36.0f
#define HILT_Z			44.0f

typedef struct {
	float	yaw, pitch, reach;		/* degrees off the facing, degrees up, hilt forward */
} pose_t;

static const pose_t poseGuard = { 25, 35, 10 };
static const pose_t poseBlock = { 80, 25, 18 };
static const pose_t poseStun = { 30, -20, 6 };
/* per swing type: end of windup, end of strike */
static const pose_t poseSwing[4][2] = {
	{ { 0, 0, 0 }, { 0, 0, 0 } },
	{ { 80, 10, 10 }, { -80, 5, 14 } },		/* horizontal, right to left */
	{ { 5, 95, 6 }, { 5, -30, 16 } },		/* overhead */
	{ { 5, 10, -6 }, { 3, 0, 34 } }			/* thrust */
};

static pose_t PoseLerp( pose_t a, pose_t b, float f ) {
	pose_t r;
	r.yaw = Lerp( a.yaw, b.yaw, f );
	r.pitch = Lerp( a.pitch, b.pitch, f );
	r.reach = Lerp( a.reach, b.reach, f );
	return r;
}

static pose_t PlayerPose( const player_t *pl ) {
	const int *t;
	int f;

	if ( pl->stun ) {
		return poseStun;
	}
	if ( pl->block ) {
		return poseBlock;
	}
	if ( !pl->swing ) {
		return poseGuard;
	}
	t = swingTimes[pl->swing];
	f = pl->swingFrame;
	if ( f < t[0] ) {
		return PoseLerp( poseGuard, poseSwing[pl->swing][0], (float)( f + 1 ) / t[0] );
	}
	f -= t[0];
	if ( f < t[1] ) {
		return PoseLerp( poseSwing[pl->swing][0], poseSwing[pl->swing][1], (float)( f + 1 ) / t[1] );
	}
	f -= t[1];
	return PoseLerp( poseSwing[pl->swing][1], poseGuard, (float)( f + 1 ) / t[2] );
}

static int Striking( const player_t *pl ) {
	const int *t = swingTimes[pl->swing];
	return pl->swing && !pl->stun && pl->swingFrame >= t[0] && pl->swingFrame < t[0] + t[1];
}

static void SwordTarget( const player_t *pl, float center[3], float quat[4] ) {
	pose_t pose = PlayerPose( pl );
	float face = YawRad( pl->yaw );
	float fwd[2] = { cosf( face ), sinf( face ) };
	float right[2] = { sinf( face ), -cosf( face ) };
	float hilt[3], dir[3], x[3] = { 1, 0, 0 };

	hilt[0] = pl->pos[0] + fwd[0] * pose.reach + right[0] * 8.0f;
	hilt[1] = pl->pos[1] + fwd[1] * pose.reach + right[1] * 8.0f;
	hilt[2] = HILT_Z;
	BladeQuat( face - pose.yaw * ( PI_F / 180.0f ), pose.pitch * ( PI_F / 180.0f ), quat );
	QuatRotate( quat, x, dir );
	center[0] = hilt[0] + dir[0] * ( BLADE_HALF + 2.0f );
	center[1] = hilt[1] + dir[1] * ( BLADE_HALF + 2.0f );
	center[2] = hilt[2] + dir[2] * ( BLADE_HALF + 2.0f );
}

/* ---------------------------------------------------------------------- */
/* simulation */

static void SimInit( sim_t *s ) {
	physWorldDesc_t wd;
	physBodyDesc_t d;
	int i;

	memset( s, 0, sizeof( *s ) );
	memset( &wd, 0, sizeof( wd ) );
	wd.maxBodies = 16;
	s->world = Phys_CreateWorld( &wd );

	for ( i = 0; i < 2; i++ ) {
		player_t *pl = &s->game.p[i];
		float c[3], q[4];

		pl->pos[0] = i ? 120.0f : -120.0f;
		pl->yaw = i ? YAW_UNITS / 2 : 0;
		pl->hp = 100;

		memset( &d, 0, sizeof( d ) );
		d.shape = PHYS_SHAPE_CAPSULE;
		d.radius = CAPSULE_RADIUS;
		d.halfHeight = CAPSULE_HALF;
		d.motion = PHYS_MOTION_KINEMATIC;
		d.origin[0] = pl->pos[0];
		d.origin[2] = CAPSULE_Z;
		d.group = 2u << i;					/* bodies: 2, 4 */
		d.mask = 8u << ( 1 - i );			/* hit by the other sword */
		s->body[i] = Phys_AddBodyAt( s->world, &d, i * 2 );

		memset( &d, 0, sizeof( d ) );
		d.shape = PHYS_SHAPE_BOX;
		d.halfExtents[0] = BLADE_HALF;
		d.halfExtents[1] = 1.0f;
		d.halfExtents[2] = 3.0f;
		d.motion = PHYS_MOTION_DYNAMIC;
		d.mass = 1.5f;
		d.friction = 0.3f;
		d.gravityFactor = 1e-6f;
		d.linearDamping = 1e-6f;
		d.angularDamping = 1e-6f;
		SwordTarget( pl, c, q );
		memcpy( d.origin, c, sizeof( c ) );
		memcpy( d.quat, q, sizeof( q ) );
		d.group = 8u << i;					/* swords: 8, 16 */
		d.mask = ( 2u << ( 1 - i ) ) | ( 8u << ( 1 - i ) );	/* the other body and sword */
		s->sword[i] = Phys_AddBodyAt( s->world, &d, i * 2 + 1 );
	}
	for ( i = 0; i < HISTORY; i++ ) {
		s->save[i] = malloc( SAVE_BYTES );
	}
}

static void SimFree( sim_t *s ) {
	int i;
	for ( i = 0; i < HISTORY; i++ ) {
		free( s->save[i] );
	}
	Phys_DestroyWorld( s->world );
}

static unsigned long long SimHash( const sim_t *s ) {
	return Fnv( Phys_HashState( s->world ), &s->game, sizeof( s->game ) );
}

/* drive a sword towards its pose by setting its velocity for this step */
static void DriveSword( sim_t *s, int i ) {
	physBodyState_t st;
	float c[3], q[4], conj[4], dq[4], lin[3], ang[3], len, angle, sinHalf;
	int k;

	SwordTarget( &s->game.p[i], c, q );
	Phys_GetBodyState( s->world, s->sword[i], &st );

	for ( k = 0; k < 3; k++ ) {
		lin[k] = ( c[k] - st.origin[k] ) / DT;
	}
	len = sqrtf( lin[0] * lin[0] + lin[1] * lin[1] + lin[2] * lin[2] );
	if ( len > 2400.0f ) {
		for ( k = 0; k < 3; k++ ) {
			lin[k] *= 2400.0f / len;
		}
	}

	conj[0] = -st.quat[0]; conj[1] = -st.quat[1]; conj[2] = -st.quat[2]; conj[3] = st.quat[3];
	QuatMul( q, conj, dq );
	if ( dq[3] < 0 ) {
		for ( k = 0; k < 4; k++ ) {
			dq[k] = -dq[k];
		}
	}
	if ( dq[3] > 1.0f ) {
		dq[3] = 1.0f;
	}
	angle = 2.0f * acosf( dq[3] );
	sinHalf = sqrtf( 1.0f - dq[3] * dq[3] );
	for ( k = 0; k < 3; k++ ) {
		ang[k] = sinHalf > 1e-5f ? dq[k] / sinHalf * angle / DT : 0.0f;
	}
	len = sqrtf( ang[0] * ang[0] + ang[1] * ang[1] + ang[2] * ang[2] );
	if ( len > 40.0f ) {
		for ( k = 0; k < 3; k++ ) {
			ang[k] *= 40.0f / len;
		}
	}
	Phys_SetBodyVelocity( s->world, s->sword[i], lin, ang );
}

/* one fixed tick; saves the state it starts from first */
static void SimTick( sim_t *s, int tick, const input_t in[2] ) {
	static const float speeds[3] = { 190, 110, 90 };	/* free, swinging, blocking */
	physContact_t contacts[64];
	game_t *g = &s->game;
	int i, k, n, events = 0;
	int touchBody[2] = { 0, 0 }, touchSwords = 0;
	int hit[2] = { 0, 0 }, blocked[2] = { 0, 0 }, clash = 0;

	s->saveSize[tick % HISTORY] = Phys_SaveState( s->world, s->save[tick % HISTORY], SAVE_BYTES );
	s->gameSave[tick % HISTORY] = *g;

	/* players */
	for ( i = 0; i < 2; i++ ) {
		player_t *pl = &g->p[i];
		int pressed = in[i].buttons & ~pl->prevButtons;
		float wish[2] = { 0, 0 };

		pl->prevButtons = in[i].buttons;
		if ( pl->stun ) {
			pl->stun--;
			pl->swing = 0;
			pl->block = 0;
		} else {
			int d, turn;
			float face, fwd[2], right[2], len;

			pl->block = ( in[i].buttons & BT_BLOCK ) && !pl->swing;
			if ( !pl->swing && !pl->block ) {
				int type = ( pressed & BT_SWING_H ) ? 1 : ( pressed & BT_SWING_V ) ? 2 : ( pressed & BT_THRUST ) ? 3 : 0;
				if ( type ) {
					pl->swing = type;
					pl->swingFrame = 0;
					pl->swingHit = 0;
				}
			}
			/* turning is limited, more so mid-swing */
			turn = pl->swing ? YAW_UNITS / 120 : YAW_UNITS / 60;
			d = YawDelta( in[i].yaw, pl->yaw );
			if ( d > turn ) d = turn;
			if ( d < -turn ) d = -turn;
			pl->yaw = ( pl->yaw + d ) & ( YAW_UNITS - 1 );

			face = YawRad( pl->yaw );
			fwd[0] = cosf( face ); fwd[1] = sinf( face );
			right[0] = sinf( face ); right[1] = -cosf( face );
			wish[0] = fwd[0] * in[i].fwd + right[0] * in[i].right;
			wish[1] = fwd[1] * in[i].fwd + right[1] * in[i].right;
			len = sqrtf( wish[0] * wish[0] + wish[1] * wish[1] );
			if ( len > 0.0f ) {
				float speed = speeds[ pl->block ? 2 : pl->swing ? 1 : 0 ];
				wish[0] *= speed / len;
				wish[1] *= speed / len;
			}
		}
		for ( k = 0; k < 2; k++ ) {
			pl->pos[k] += ( wish[k] + pl->vel[k] ) * DT;
			pl->vel[k] *= 0.85f;
			if ( pl->pos[k] > 600.0f ) pl->pos[k] = 600.0f;
			if ( pl->pos[k] < -600.0f ) pl->pos[k] = -600.0f;
		}
		if ( pl->swing ) {
			const int *t = swingTimes[pl->swing];
			if ( ++pl->swingFrame >= t[0] + t[1] + t[2] ) {
				pl->swing = 0;
			}
		}
	}

	/* bodies don't overlap */
	{
		float d[2] = { g->p[1].pos[0] - g->p[0].pos[0], g->p[1].pos[1] - g->p[0].pos[1] };
		float dist = sqrtf( d[0] * d[0] + d[1] * d[1] ), push;
		if ( dist < 2.0f * CAPSULE_RADIUS + 2.0f ) {
			if ( dist < 0.01f ) {
				d[0] = 1.0f; d[1] = 0.0f; dist = 1.0f;
			}
			push = ( 2.0f * CAPSULE_RADIUS + 2.0f - dist ) * 0.5f / dist;
			for ( k = 0; k < 2; k++ ) {
				g->p[0].pos[k] -= d[k] * push;
				g->p[1].pos[k] += d[k] * push;
			}
		}
	}

	/* physics */
	for ( i = 0; i < 2; i++ ) {
		float o[3] = { g->p[i].pos[0], g->p[i].pos[1], CAPSULE_Z }, q[4] = { 0, 0, 0, 1 };
		Phys_MoveKinematic( s->world, s->body[i], o, q, DT );
		DriveSword( s, i );
	}
	Phys_Step( s->world, DT, 2 );

	n = Phys_GetContacts( s->world, contacts, 64 );
	for ( k = 0; k < n; k++ ) {
		physBody_t a = contacts[k].body1, b = contacts[k].body2;
		for ( i = 0; i < 2; i++ ) {
			if ( ( a == s->sword[i] && b == s->body[1 - i] ) || ( b == s->sword[i] && a == s->body[1 - i] ) ) {
				touchBody[i] = 1;
			}
		}
		if ( ( a == s->sword[0] && b == s->sword[1] ) || ( a == s->sword[1] && b == s->sword[0] ) ) {
			touchSwords = 1;
		}
	}

	/* outcomes, decided from the state before any of them apply */
	if ( touchSwords && ( Striking( &g->p[0] ) || Striking( &g->p[1] ) ) ) {
		clash = 1;
	}
	for ( i = 0; i < 2; i++ ) {
		player_t *a = &g->p[i], *v = &g->p[1 - i];
		float d[2], dist, face;
		if ( clash || !touchBody[i] || !Striking( a ) || a->swingHit ) {
			continue;
		}
		d[0] = a->pos[0] - v->pos[0];
		d[1] = a->pos[1] - v->pos[1];
		dist = sqrtf( d[0] * d[0] + d[1] * d[1] ) + 1e-3f;
		face = YawRad( v->yaw );
		if ( v->block && ( cosf( face ) * d[0] + sinf( face ) * d[1] ) / dist > 0.2f ) {
			blocked[i] = 1;
		} else {
			hit[i] = 1;
		}
	}

	if ( clash ) {
		events |= EV_CLASH;
		for ( i = 0; i < 2; i++ ) {
			g->p[i].swing = 0;
			g->p[i].stun = 8;
		}
	}
	for ( i = 0; i < 2; i++ ) {
		player_t *a = &g->p[i], *v = &g->p[1 - i];
		if ( blocked[i] ) {
			events |= i ? EV_BLOCK1 : EV_BLOCK0;
			a->swing = 0;
			a->stun = 14;
		}
		if ( hit[i] ) {
			float d[2] = { v->pos[0] - a->pos[0], v->pos[1] - a->pos[1] };
			float dist = sqrtf( d[0] * d[0] + d[1] * d[1] ) + 1e-3f;
			events |= i ? EV_HIT1 : EV_HIT0;
			a->swingHit = 1;
			a->hits++;
			v->hp -= 20;
			v->stun = 18;
			v->vel[0] = d[0] / dist * 320.0f;
			v->vel[1] = d[1] / dist * 320.0f;
			if ( v->hp <= 0 ) {
				v->hp = 100;
				v->deaths++;
			}
		}
	}

	s->events[tick] = events;
	s->hash[tick] = SimHash( s );
}

static void SimRestore( sim_t *s, int tick ) {
	Phys_RestoreState( s->world, s->save[tick % HISTORY], s->saveSize[tick % HISTORY] );
	s->game = s->gameSave[tick % HISTORY];
}

/* what a player sees: bodies and sword tips, for measuring corrections */
#define ENT_BODY0		0
#define ENT_BODY1		1
#define ENT_TIP0		2
#define ENT_TIP1		3

static void SimEntities( const sim_t *s, float ent[4][3] ) {
	int i;
	for ( i = 0; i < 2; i++ ) {
		physBodyState_t st;
		float x[3] = { BLADE_HALF, 0, 0 }, tip[3];
		ent[ENT_BODY0 + i][0] = s->game.p[i].pos[0];
		ent[ENT_BODY0 + i][1] = s->game.p[i].pos[1];
		ent[ENT_BODY0 + i][2] = CAPSULE_Z;
		Phys_GetBodyState( s->world, s->sword[i], &st );
		QuatRotate( st.quat, x, tip );
		ent[ENT_TIP0 + i][0] = st.origin[0] + tip[0];
		ent[ENT_TIP0 + i][1] = st.origin[1] + tip[1];
		ent[ENT_TIP0 + i][2] = st.origin[2] + tip[2];
	}
}

/* ---------------------------------------------------------------------- */
/* network and peers */

typedef struct {
	int		latency;		/* one way, ticks */
	int		jitter;			/* extra 0..jitter ticks per packet */
	int		lossPct;
	int		delay;			/* input delay, ticks */
	int		predictAim;		/* extrapolate the remote aim, not just repeat */
	int		seconds;
	unsigned int	seed;
	float	blend;			/* fraction of a correction left after each frame */
} config_t;

static input_t	realInput[2][MAX_TICKS];	/* what each player really pressed */
static int		arrival[2][MAX_TICKS];		/* tick player p's input t reaches the other peer */

typedef struct {
	unsigned int	seed;
	int		aimNoise;
	int		yawIn;
	int		strafe, strafeTimer;
	int		blockTimer, cooldown;
	int		fwdFlicker;
} bot_t;

/* a distribution: we keep every sample and sort at the end */
typedef struct {
	float	*v;
	int		n, cap;
} samples_t;

static void Sample( samples_t *s, float v ) {
	if ( s->n == s->cap ) {
		s->cap = s->cap ? s->cap * 2 : 1024;
		s->v = realloc( s->v, s->cap * sizeof( float ) );
	}
	s->v[s->n++] = v;
}

static int CmpFloat( const void *a, const void *b ) {
	float x = *(const float *)a, y = *(const float *)b;
	return x < y ? -1 : x > y;
}

static float Percentile( samples_t *s, float pct ) {
	if ( !s->n ) {
		return 0.0f;
	}
	qsort( s->v, s->n, sizeof( float ), CmpFloat );
	return s->v[ (int)( pct / 100.0f * ( s->n - 1 ) + 0.5f ) ];
}

static int CountAbove( const samples_t *s, float limit ) {
	int i, c = 0;
	for ( i = 0; i < s->n; i++ ) {
		c += s->v[i] > limit;
	}
	return c;
}

#define MAX_HITS		8192

typedef struct {
	int		attacker, tick, frame;
} hit_t;

typedef struct {
	int		me;
	sim_t	sim;
	int		tick;					/* next tick to simulate */
	input_t	used[2][MAX_TICKS];		/* the inputs each simulated tick used */
	int		firstUnknown;			/* remote inputs before this are known */
	bot_t	bot;
	float	offset[4][3];			/* blended correction still being shown */

	/* stats */
	int		rollbacks, resimFrames, maxResim;
	samples_t	jump[4];			/* correction size per rollback, per entity */
	samples_t	blendStep[4];		/* how far the blend moves an entity in a frame */
	samples_t	frameMs;
	hit_t	shown[MAX_HITS];
	int		numShown;
} peer_t;

static unsigned int Rand( unsigned int *seed ) {
	*seed = *seed * 1664525u + 1013904223u;
	return *seed >> 8;
}

static int RandRange( unsigned int *seed, int lo, int hi ) {
	return lo + (int)( Rand( seed ) % (unsigned int)( hi - lo + 1 ) );
}

/* the remote player's input for tick t, as this peer best knows it */
static input_t Predict( const peer_t *p, int t, int predictAim ) {
	int r = 1 - p->me, k = p->firstUnknown - 1;
	input_t in;

	if ( t < p->firstUnknown ) {
		return realInput[r][t];
	}
	if ( k < 0 ) {
		memset( &in, 0, sizeof( in ) );
		return in;
	}
	in = realInput[r][k];
	in.buttons &= BT_BLOCK;			/* attack presses are one frame; don't repeat them */
	if ( predictAim && k > 0 ) {
		int ahead = t - k, d = YawDelta( realInput[r][k].yaw, realInput[r][k - 1].yaw );
		if ( ahead > 6 ) {
			ahead = 6;
		}
		in.yaw = ( in.yaw + d * ahead ) & ( YAW_UNITS - 1 );
	}
	return in;
}

/* a scripted fighter: decides from what its own peer currently shows */
static input_t BotThink( peer_t *p ) {
	bot_t *b = &p->bot;
	const player_t *me = &p->sim.game.p[p->me], *opp = &p->sim.game.p[1 - p->me];
	float d[2] = { opp->pos[0] - me->pos[0], opp->pos[1] - me->pos[1] };
	float dist = sqrtf( d[0] * d[0] + d[1] * d[1] );
	int aim, step, maxStep;
	input_t in;

	memset( &in, 0, sizeof( in ) );

	/* aim: towards the opponent with a wandering error, at mouse speed */
	b->aimNoise += RandRange( &b->seed, -80, 80 );
	if ( b->aimNoise > 1400 ) b->aimNoise = 1400;
	if ( b->aimNoise < -1400 ) b->aimNoise = -1400;
	aim = ( (int)( atan2f( d[1], d[0] ) * ( YAW_UNITS / ( 2.0f * PI_F ) ) ) + b->aimNoise ) & ( YAW_UNITS - 1 );
	maxStep = RandRange( &b->seed, 500, 1300 );
	step = YawDelta( aim, b->yawIn );
	if ( step > maxStep ) step = maxStep;
	if ( step < -maxStep ) step = -maxStep;
	b->yawIn = ( b->yawIn + step ) & ( YAW_UNITS - 1 );
	in.yaw = b->yawIn;

	/* footwork: keep at sword range, circle, step in and out */
	if ( dist > 80.0f ) {
		in.fwd = 1;
	} else if ( dist < 45.0f ) {
		in.fwd = -1;
	} else {
		if ( Rand( &b->seed ) % 100 < 6 ) {
			b->fwdFlicker = RandRange( &b->seed, -1, 1 );
		}
		in.fwd = b->fwdFlicker;
	}
	if ( --b->strafeTimer <= 0 ) {
		b->strafe = RandRange( &b->seed, -1, 1 );
		b->strafeTimer = RandRange( &b->seed, 15, 50 );
	}
	in.right = b->strafe;

	/* defence: block some of the swings it sees coming */
	if ( b->blockTimer > 0 ) {
		b->blockTimer--;
		in.buttons |= BT_BLOCK;
	} else if ( opp->swing && opp->swingFrame < swingTimes[opp->swing][0] && Rand( &b->seed ) % 100 < 12 ) {
		b->blockTimer = RandRange( &b->seed, 15, 30 );
		in.buttons |= BT_BLOCK;
	}

	/* attack */
	if ( b->cooldown > 0 ) {
		b->cooldown--;
	} else if ( dist < 85.0f && !me->swing && !me->stun && !( in.buttons & BT_BLOCK ) && Rand( &b->seed ) % 12 == 0 ) {
		static const int types[3] = { BT_SWING_H, BT_SWING_V, BT_THRUST };
		in.buttons |= types[ Rand( &b->seed ) % 3 ];
		b->cooldown = RandRange( &b->seed, 20, 45 );
	}
	return in;
}

static void PeerInit( peer_t *p, int me, const config_t *c ) {
	memset( p, 0, sizeof( *p ) );
	p->me = me;
	SimInit( &p->sim );
	p->bot.seed = c->seed * 7919u + (unsigned int)me * 104729u + 1u;
	p->bot.yawIn = me ? YAW_UNITS / 2 : 0;
}

static void PeerFree( peer_t *p ) {
	int i;
	SimFree( &p->sim );
	for ( i = 0; i < 4; i++ ) {
		free( p->jump[i].v );
		free( p->blendStep[i].v );
	}
	free( p->frameMs.v );
}

/*
Every hit this peer ever shows, with the frame it first showed it. A hit by
the same attacker within MOVED_TICKS of one already shown is the same hit
(a swing lands once, and swings are 20+ ticks apart).
*/
static void NoteHits( peer_t *p, int t, int frame ) {
	int a, k;
	for ( a = 0; a < 2; a++ ) {
		if ( !( p->sim.events[t] & ( a ? EV_HIT1 : EV_HIT0 ) ) ) {
			continue;
		}
		for ( k = p->numShown - 1; k >= 0; k-- ) {
			if ( p->shown[k].attacker == a && abs( p->shown[k].tick - t ) <= MOVED_TICKS ) {
				break;
			}
		}
		if ( k < 0 && p->numShown < MAX_HITS ) {
			p->shown[p->numShown].attacker = a;
			p->shown[p->numShown].tick = t;
			p->shown[p->numShown].frame = frame;
			p->numShown++;
		}
	}
}

/* rewind to tick r and re-simulate up to the present with what we now know */
static void Rollback( peer_t *p, int r ) {
	float before[4][3], after[4][3];
	int t, e, k;

	SimEntities( &p->sim, before );
	SimRestore( &p->sim, r );
	for ( t = r; t < p->tick; t++ ) {
		SimTick( &p->sim, t, (const input_t *)( input_t[2] ){ p->used[0][t], p->used[1][t] } );
		NoteHits( p, t, p->tick );
	}
	SimEntities( &p->sim, after );

	p->rollbacks++;
	p->resimFrames += p->tick - r;
	if ( p->tick - r > p->maxResim ) {
		p->maxResim = p->tick - r;
	}
	for ( e = 0; e < 4; e++ ) {
		float d[3], len;
		for ( k = 0; k < 3; k++ ) {
			d[k] = before[e][k] - after[e][k];
			p->offset[e][k] += d[k];
		}
		len = sqrtf( d[0] * d[0] + d[1] * d[1] + d[2] * d[2] );
		if ( len > 0.01f ) {
			Sample( &p->jump[e], len );
		}
	}
}

static double NowMs( void ) {
	struct timespec ts;
	clock_gettime( CLOCK_MONOTONIC, &ts );
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* take in the inputs that have arrived; roll back if any differ from what was used */
static void PeerReceive( peer_t *p, int now, int predictAim ) {
	int r = 1 - p->me, oldFirst = p->firstUnknown, earliest = p->tick, t;

	while ( p->firstUnknown < MAX_TICKS && arrival[r][p->firstUnknown] <= now ) {
		p->firstUnknown++;
	}
	if ( p->firstUnknown == oldFirst ) {
		return;
	}
	/* the newly known inputs, and the predictions after them, may differ from what was used */
	for ( t = oldFirst; t < p->tick; t++ ) {
		input_t in = Predict( p, t, predictAim );
		if ( memcmp( &in, &p->used[r][t], sizeof( in ) ) ) {
			if ( t < earliest ) {
				earliest = t;
			}
			p->used[r][t] = in;
		}
	}
	if ( earliest < p->tick ) {
		if ( p->tick - earliest >= HISTORY ) {
			fprintf( stderr, "rollback of %d ticks is past the saved history\n", p->tick - earliest );
			exit( 2 );
		}
		Rollback( p, earliest );
	}
}

static void PeerFrame( peer_t *p, int now, const config_t *c, unsigned int *netSeed ) {
	double start = NowMs();
	int t, k, e, packetArrival;
	input_t in;

	PeerReceive( p, now, c->predictAim );

	/* this player's input, for delay ticks from now; sent with the last few */
	in = BotThink( p );
	realInput[p->me][now + c->delay] = in;
	p->used[p->me][now + c->delay] = in;
	if ( (int)( Rand( netSeed ) % 100 ) >= c->lossPct ) {
		packetArrival = now + c->latency + ( c->jitter ? RandRange( netSeed, 0, c->jitter ) : 0 );
		for ( t = now + c->delay - REDUNDANCY + 1; t <= now + c->delay; t++ ) {
			if ( t >= 0 && packetArrival < arrival[p->me][t] ) {
				arrival[p->me][t] = packetArrival;
			}
		}
	}

	/* the tick itself */
	p->used[1 - p->me][now] = Predict( p, now, c->predictAim );
	SimTick( &p->sim, now, (const input_t *)( input_t[2] ){ p->used[0][now], p->used[1][now] } );
	NoteHits( p, now, now );
	p->tick = now + 1;

	/* blended corrections ease out */
	for ( e = 0; e < 4; e++ ) {
		float step[3], len;
		for ( k = 0; k < 3; k++ ) {
			step[k] = p->offset[e][k] * ( 1.0f - c->blend );
			p->offset[e][k] -= step[k];
		}
		len = sqrtf( step[0] * step[0] + step[1] * step[1] + step[2] * step[2] );
		if ( len > 0.01f ) {
			Sample( &p->blendStep[e], len );
		}
	}

	Sample( &p->frameMs, (float)( NowMs() - start ) );
}

/* ---------------------------------------------------------------------- */
/* a run */

typedef struct {
	float	rollbacksPerSec, resimAvg;
	int		resimMax;
	float	oppJumpP95, oppJumpMax, oppJumpsBigPerMin;
	float	tipJumpP95, tipJumpMax;
	float	selfJumpP95, selfJumpMax;
	float	oppBlendMax, oppBlendBigPerMin;
	float	hitsPerMin, falsePerMin, latePerMin, lateAvgFrames, onMeLatePerMin;
	int		lateMaxFrames;
	float	frameAvgMs, frameP99Ms, frameMaxMs;
	float	tickUs;
	int		deterministic;
} result_t;

#define BIG_JUMP		8.0f		/* game units: about 25 cm, clearly visible at sword range */

static void Run( const config_t *c, result_t *res ) {
	static peer_t peers[2];
	static sim_t ref;
	unsigned int netSeed = c->seed * 31u + 17u;
	int ticks = c->seconds * TICK_HZ, t, i, e;
	float minutes = c->seconds / 60.0f;
	double refStart;

	for ( i = 0; i < 2; i++ ) {
		for ( t = 0; t < MAX_TICKS; t++ ) {
			arrival[i][t] = t < c->delay ? 0 : 0x7fffffff;
		}
		memset( realInput[i], 0, sizeof( realInput[i] ) );
	}
	for ( i = 0; i < 2; i++ ) {
		PeerInit( &peers[i], i, c );
	}

	for ( t = 0; t < ticks; t++ ) {
		/* both peers run their frame at the same moment; they don't share anything but packets */
		PeerFrame( &peers[0], t, c, &netSeed );
		PeerFrame( &peers[1], t, c, &netSeed );
	}
	/* let every packet arrive, so both peers settle on the true history */
	for ( i = 0; i < 2; i++ ) {
		for ( t = 0; t < ticks + c->delay; t++ ) {
			arrival[i][t] = 0;
		}
	}
	for ( i = 0; i < 2; i++ ) {
		int r = peers[i].rollbacks, f = peers[i].resimFrames;
		PeerReceive( &peers[i], ticks, c->predictAim );
		peers[i].rollbacks = r;			/* not part of the measurement */
		peers[i].resimFrames = f;
	}

	/* the reference: every input on time */
	SimInit( &ref );
	refStart = NowMs();
	for ( t = 0; t < ticks; t++ ) {
		SimTick( &ref, t, (const input_t *)( input_t[2] ){ realInput[0][t], realInput[1][t] } );
	}
	res->tickUs = (float)( ( NowMs() - refStart ) * 1000.0 / ticks );
	res->deterministic = 1;
	for ( i = 0; i < 2; i++ ) {
		for ( t = 0; t < ticks; t++ ) {
			if ( peers[i].sim.hash[t] != ref.hash[t] ) {
				fprintf( stderr, "peer %d differs from the reference at tick %d\n", i, t );
				res->deterministic = 0;
				break;
			}
		}
	}

	/* every hit each peer showed, against the hits that really happened */
	{
		int falseHits = 0, late = 0, lateFrames = 0, lateMax = 0, onMe = 0;
		for ( i = 0; i < 2; i++ ) {
			peer_t *p = &peers[i];
			static char matched[MAX_HITS];
			int k;
			memset( matched, 0, sizeof( matched ) );
			for ( t = 0; t < ticks; t++ ) {
				int a;
				for ( a = 0; a < 2; a++ ) {
					if ( !( ref.events[t] & ( a ? EV_HIT1 : EV_HIT0 ) ) ) {
						continue;
					}
					for ( k = 0; k < p->numShown; k++ ) {
						if ( !matched[k] && p->shown[k].attacker == a && abs( p->shown[k].tick - t ) <= MOVED_TICKS ) {
							break;
						}
					}
					if ( k == p->numShown ) {
						continue;	/* can't happen: the final history is the reference */
					}
					matched[k] = 1;
					if ( p->shown[k].frame > t ) {
						late++;
						lateFrames += p->shown[k].frame - t;
						if ( p->shown[k].frame - t > lateMax ) {
							lateMax = p->shown[k].frame - t;
						}
						onMe += a != i;
					}
				}
			}
			for ( k = 0; k < p->numShown; k++ ) {
				falseHits += !matched[k];
			}
		}
		res->falsePerMin = falseHits / 2.0f / minutes;
		res->latePerMin = late / 2.0f / minutes;
		res->lateAvgFrames = late ? (float)lateFrames / late : 0.0f;
		res->lateMaxFrames = lateMax;
		res->onMeLatePerMin = onMe / 2.0f / minutes;
	}
	SimFree( &ref );

	/* both peers' view pooled: "opp" is the other player from where each peer sits */
	{
		samples_t opp = { 0 }, tip = { 0 }, self = { 0 }, oppBlend = { 0 }, ms = { 0 };
		int rollbacks = 0, resim = 0, maxResim = 0;
		for ( i = 0; i < 2; i++ ) {
			peer_t *p = &peers[i];
			int o = 1 - i;
			for ( e = 0; e < p->jump[ENT_BODY0 + o].n; e++ ) Sample( &opp, p->jump[ENT_BODY0 + o].v[e] );
			for ( e = 0; e < p->jump[ENT_TIP0 + o].n; e++ ) Sample( &tip, p->jump[ENT_TIP0 + o].v[e] );
			for ( e = 0; e < p->jump[ENT_BODY0 + i].n; e++ ) Sample( &self, p->jump[ENT_BODY0 + i].v[e] );
			for ( e = 0; e < p->blendStep[ENT_BODY0 + o].n; e++ ) Sample( &oppBlend, p->blendStep[ENT_BODY0 + o].v[e] );
			for ( e = 0; e < p->frameMs.n; e++ ) Sample( &ms, p->frameMs.v[e] );
			rollbacks += p->rollbacks;
			resim += p->resimFrames;
			if ( p->maxResim > maxResim ) maxResim = p->maxResim;
		}
		res->rollbacksPerSec = rollbacks / 2.0f / c->seconds;
		res->resimAvg = rollbacks ? (float)resim / rollbacks : 0.0f;
		res->resimMax = maxResim;
		res->oppJumpP95 = Percentile( &opp, 95 );
		res->oppJumpMax = Percentile( &opp, 100 );
		res->oppJumpsBigPerMin = CountAbove( &opp, BIG_JUMP ) / 2.0f / minutes;
		res->tipJumpP95 = Percentile( &tip, 95 );
		res->tipJumpMax = Percentile( &tip, 100 );
		res->selfJumpP95 = Percentile( &self, 95 );
		res->selfJumpMax = Percentile( &self, 100 );
		res->oppBlendMax = Percentile( &oppBlend, 100 );
		res->oppBlendBigPerMin = CountAbove( &oppBlend, BIG_JUMP ) / 2.0f / minutes;
		res->hitsPerMin = ( peers[0].sim.game.p[0].hits + peers[0].sim.game.p[1].hits ) / minutes;
		res->frameAvgMs = 0;
		for ( e = 0; e < ms.n; e++ ) res->frameAvgMs += ms.v[e];
		res->frameAvgMs /= ms.n ? ms.n : 1;
		res->frameP99Ms = Percentile( &ms, 99 );
		res->frameMaxMs = Percentile( &ms, 100 );
		free( opp.v ); free( tip.v ); free( self.v ); free( oppBlend.v ); free( ms.v );
	}

	for ( i = 0; i < 2; i++ ) {
		PeerFree( &peers[i] );
	}
}

/* ---------------------------------------------------------------------- */

static const char *header =
	"| one way | jitter | loss | delay | predict | rollbacks/s | resim avg / max | opp jump p95 / max | opp jumps >8u /min | blended max /frame | sword tip p95 | own body p95 | hits /min | false hits /min | late hits /min (avg / max frames) | frame ms p99 / max | same as reference |\n"
	"|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n";

static void PrintRow( const config_t *c, const result_t *r ) {
	printf( "| %d ms | %d ms | %d%% | %d (%d ms) | %s | %.1f | %.1f / %d | %.1f / %.1f | %.1f | %.1f | %.1f | %.1f | %.1f | %.2f | %.1f (%.1f / %d) | %.2f / %.2f | %s |\n",
		c->latency * 1000 / TICK_HZ, c->jitter * 1000 / TICK_HZ, c->lossPct, c->delay, c->delay * 1000 / TICK_HZ,
		c->predictAim ? "aim" : "repeat",
		r->rollbacksPerSec, r->resimAvg, r->resimMax,
		r->oppJumpP95, r->oppJumpMax, r->oppJumpsBigPerMin, r->oppBlendMax,
		r->tipJumpP95, r->selfJumpP95,
		r->hitsPerMin, r->falsePerMin, r->latePerMin, r->lateAvgFrames, r->lateMaxFrames,
		r->frameP99Ms, r->frameMaxMs, r->deterministic ? "yes" : "**NO**" );
	fflush( stdout );
}

int main( int argc, char **argv ) {
	config_t c;
	result_t r;
	int i, matrix = 0, failed = 0;

	memset( &c, 0, sizeof( c ) );
	c.latency = 3;		/* 50 ms each way: a 100 ms round trip */
	c.seconds = 120;
	c.seed = 1;
	c.blend = 0.8f;
	for ( i = 1; i < argc; i++ ) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : "0";
		if ( !strcmp( a, "--latency" ) ) { c.latency = atoi( v ); i++; }
		else if ( !strcmp( a, "--jitter" ) ) { c.jitter = atoi( v ); i++; }
		else if ( !strcmp( a, "--loss" ) ) { c.lossPct = atoi( v ); i++; }
		else if ( !strcmp( a, "--delay" ) ) { c.delay = atoi( v ); i++; }
		else if ( !strcmp( a, "--predict" ) ) { c.predictAim = !strcmp( v, "aim" ); i++; }
		else if ( !strcmp( a, "--seconds" ) ) { c.seconds = atoi( v ); i++; }
		else if ( !strcmp( a, "--seed" ) ) { c.seed = (unsigned int)atoi( v ); i++; }
		else if ( !strcmp( a, "--blend" ) ) { c.blend = (float)atof( v ); i++; }
		else if ( !strcmp( a, "--matrix" ) ) { matrix = 1; }
		else { fprintf( stderr, "unknown option %s\n", a ); return 2; }
	}
	if ( c.seconds < 1 || c.seconds > MAX_SECONDS || c.latency < 1 || c.delay < 0 || c.delay > 30
		|| c.latency + c.jitter + REDUNDANCY >= HISTORY ) {
		fprintf( stderr, "out of range\n" );
		return 2;
	}

	Phys_Init( NULL );
	printf( "%s", header );
	if ( !matrix ) {
		Run( &c, &r );
		PrintRow( &c, &r );
		failed = !r.deterministic;
	} else {
		static const int setups[][3] = {	/* one way ticks, jitter ticks, loss % */
			{ 3, 0, 0 }, { 3, 1, 2 }, { 6, 0, 0 }, { 6, 2, 5 }
		};
		int s, d, pa;
		for ( s = 0; s < (int)( sizeof( setups ) / sizeof( setups[0] ) ); s++ ) {
			for ( pa = 0; pa < 2; pa++ ) {
				for ( d = 0; d <= 3; d++ ) {
					config_t m = c;
					m.latency = setups[s][0];
					m.jitter = setups[s][1];
					m.lossPct = setups[s][2];
					m.delay = d;
					m.predictAim = pa;
					Run( &m, &r );
					PrintRow( &m, &r );
					failed |= !r.deterministic;
				}
			}
		}
	}
	printf( "\nBlended: instead of jumping, the shown position closes %.0f%% of the gap to the corrected one each frame. "
		"One tick costs %.0f us without rollback.\n", ( 1.0f - c.blend ) * 100.0f, r.tickUs );
	Phys_Shutdown();
	return failed;
}
