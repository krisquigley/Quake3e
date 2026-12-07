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

/*****************************************************************************
 * name:		be_ea.c
 *
 * desc:		elementary actions
 *
 * $Archive: /MissionPack/code/botlib/be_ea.c $
 *
 *****************************************************************************/

#include "../qcommon/q_shared.h"
#include "l_memory.h"
#include "l_libvar.h"
#include "l_script.h"
#include "l_precomp.h"
#include "l_struct.h"
#include "botlib.h"
#include "be_interface.h"
#include "aasfile.h"
#include "be_aas.h"
#include "be_aas_funcs.h"
#include "be_ea.h"

#define MAX_USERMOVE				400
#define MAX_COMMANDARGUMENTS		10

static bot_input_t *botinputs;

//bot_faceMove (#381): while the game AI isn't fighting, the view the bot
//sends turns towards the way it travels, at a human turn speed
#define FM_ATTACKHOLD		1.5f	//seconds after an attack the game keeps the view
#define FM_AIMHOLD			1.0f	//and after its view last aimed at a visible player
#define FM_AIMCONE			30.0f	//degrees between the game's view and a player that count as aiming
#define FM_AIMTURN			90.0f	//degrees a second the game's view turning towards a player counts as aiming
#define FM_AIMRANGE			3000.0f	//players further away are left out
#define FM_TURNGAIN			8.0f	//share of the remaining angle turned per second
#define FM_MAXTURN			360.0f	//degrees a second at most
#define FM_FACING			45.0f	//degrees: a game view this close to the way of travel is kept
#define FM_DIRSMOOTH		0.15f	//seconds: time constant of the travel direction
#define FM_ROUTEAGE			0.5f	//seconds a route direction from BotMoveToGoal stays usable
#define FM_VIEWHOLD			1.0f	//seconds the game keeps the view after movement needed it
#define FM_TELEPORT			160.0f	//units moved in one frame: teleported or respawned
#define FM_MASKBITS			24		//client slots bot_faceMoveClients can name: a libvar is a float
//baseq3's values, which CPMA's game code shares; the melee game's game code
//has to keep them (its eye height, player entity type and dead flag) for
//the fight detection to see its players
#define FM_VIEWHEIGHT		26.0f	//DEFAULT_VIEWHEIGHT
#define FM_ET_PLAYER		1		//ET_PLAYER
#define FM_EF_DEAD			1		//EF_DEAD

typedef struct ea_face_s
{
	float time;					//AAS time of the last update, < 0 for none
	float attacktime;			//last time the game attacked
	float aimtime;				//last time the game's view aimed at a visible player
	float resettime;			//last EA_ResetInput
	float routetime;			//last BotMoveToGoal
	float viewtime;				//last time movement needed the game's view
	vec3_t routedir;			//its direction along the route
	vec3_t gameview;			//the view the game asked for last time
	vec3_t view;				//the view sent
	float travelyaw;			//smoothed direction of travel
	int travelset;				//travelyaw is set
	vec3_t origin;				//where the bot was last time
	int fighting;				//the game is fighting: its view is sent unchanged
	int facing;					//the view sent is this code's
} ea_face_t;

static ea_face_t *eaface;
static libvar_t *bot_faceMove;
static libvar_t *bot_faceMoveClients;	//bit mask of the client slots it is for, 0 all (for A/B tests)
static libvar_t *bot_speedstats;		//the server's bot_speedstats: report the fight state

//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_Say( int client, const char *str )
{
	botimport.BotClientCommand( client, va( "say %s", str ) );
} //end of the function EA_Say
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_SayTeam( int client, const char *str )
{
	botimport.BotClientCommand( client, va( "say_team %s", str ) );
} //end of the function EA_SayTeam
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_Tell( int client, int clientto, const char *str )
{
	botimport.BotClientCommand( client, va( "tell %d, %s", clientto, str ) );
} //end of the function EA_SayTeam
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_UseItem( int client, const char *it )
{
	botimport.BotClientCommand( client, va( "use %s", it ) );
} //end of the function EA_UseItem
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_DropItem( int client, const char *it )
{
	botimport.BotClientCommand( client, va( "drop %s", it ) );
} //end of the function EA_DropItem
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_UseInv( int client, const char *inv )
{
	botimport.BotClientCommand( client, va( "invuse %s", inv ) );
} //end of the function EA_UseInv
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_DropInv( int client, const char *inv )
{
	botimport.BotClientCommand( client, va( "invdrop %s", inv ) );
} //end of the function EA_DropInv
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Gesture(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_GESTURE;
} //end of the function EA_Gesture
//===========================================================================
//
// Parameter:				-
// Returns:					-
// Changes Globals:		-
//===========================================================================
void EA_Command( int client, const char *command )
{
	botimport.BotClientCommand( client, command );
} //end of the function EA_Command
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_SelectWeapon(int client, int weapon)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->weapon = weapon;
} //end of the function EA_SelectWeapon
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Attack(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_ATTACK;
} //end of the function EA_Attack
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Talk(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_TALK;
} //end of the function EA_Talk
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Use(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_USE;
} //end of the function EA_Use
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Respawn(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_RESPAWN;
} //end of the function EA_Respawn
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Jump(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	if (bi->actionflags & ACTION_JUMPEDLASTFRAME)
	{
		bi->actionflags &= ~ACTION_JUMP;
	} //end if
	else
	{
		bi->actionflags |= ACTION_JUMP;
	} //end if
} //end of the function EA_Jump
//===========================================================================
// Presses jump this frame even if it was pressed the frame before. The
// strafe-jump code uses it to hold jump while falling so the bot jumps
// again the moment it lands, without a frame of ground friction.
//===========================================================================
void EA_JumpHold(int client)
{
	botinputs[client].actionflags |= ACTION_JUMP;
} //end of the function EA_JumpHold
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_DelayedJump(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	if (bi->actionflags & ACTION_JUMPEDLASTFRAME)
	{
		bi->actionflags &= ~ACTION_DELAYEDJUMP;
	} //end if
	else
	{
		bi->actionflags |= ACTION_DELAYEDJUMP;
	} //end if
} //end of the function EA_DelayedJump
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Crouch(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_CROUCH;
} //end of the function EA_Crouch
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Walk(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_WALK;
} //end of the function EA_Walk
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Action(int client, int action)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= action;
} //end of function EA_Action
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveUp(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVEUP;
} //end of the function EA_MoveUp
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveDown(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVEDOWN;
} //end of the function EA_MoveDown
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveForward(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVEFORWARD;
} //end of the function EA_MoveForward
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveBack(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVEBACK;
} //end of the function EA_MoveBack
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveLeft(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVELEFT;
} //end of the function EA_MoveLeft
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_MoveRight(int client)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	bi->actionflags |= ACTION_MOVERIGHT;
} //end of the function EA_MoveRight
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Move(int client, vec3_t dir, float speed)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	VectorCopy(dir, bi->dir);
	//cap speed
	if (speed > MAX_USERMOVE) speed = MAX_USERMOVE;
	else if (speed < -MAX_USERMOVE) speed = -MAX_USERMOVE;
	bi->speed = speed;
} //end of the function EA_Move
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_View(int client, vec3_t viewangles)
{
	bot_input_t *bi;

	bi = &botinputs[client];

	VectorCopy(viewangles, bi->viewangles);
} //end of the function EA_View
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_EndRegular(int client, float thinktime)
{
} //end of the function EA_EndRegular
//===========================================================================
// The direction along the route BotMoveToGoal moves the bot in: the view
// faces it in preference to the move direction, which zig-zags while
// strafe-jumping. viewneeded: the movement uses the view (ladders, water
// jumps, the grapple, rocket jumps), so the game's view is sent unchanged.
//===========================================================================
void EA_RouteDir(int client, const vec3_t dir, int viewneeded)
{
	ea_face_t *f;

	if (!eaface || client < 0 || client >= botlibglobals.maxclients) return;
	f = &eaface[client];
	if (viewneeded) f->viewtime = AAS_Time();
	VectorCopy(dir, f->routedir);
	f->routedir[2] = 0;
	if (VectorNormalize(f->routedir) < 0.1f) return;
	f->routetime = AAS_Time();
} //end of the function EA_RouteDir
//===========================================================================
// bot_faceMove is on for this bot
//===========================================================================
static int EA_FaceMoveOn(int client)
{
	int mask;

	if (!bot_faceMove || !bot_faceMove->value) return qfalse;
	mask = bot_faceMoveClients ? (int) bot_faceMoveClients->value : 0;
	mask &= (1 << FM_MASKBITS) - 1;
	return !mask || (client < FM_MASKBITS && (mask & (1 << client)));
} //end of the function EA_FaceMoveOn
//===========================================================================
// Forgets what was tracked for a client slot: a new bot may take it
//===========================================================================
void EA_FaceReset(int client)
{
	ea_face_t *f;

	if (!eaface || client < 0 || client >= botlibglobals.maxclients) return;
	f = &eaface[client];
	Com_Memset(f, 0, sizeof(*f));
	f->time = -1;
	f->routetime = -999;
	f->viewtime = -999;
} //end of the function EA_FaceReset
//===========================================================================
// True when the game's view aims at a visible player, or turns towards one
// fast: the game is fighting, or about to. Teammates count too: the botlib
// doesn't know the teams, which are the game's, so in team games a bot
// whose view is on a teammate in sight is taken to be fighting.
//===========================================================================
static int EA_FaceAiming(int client, const ea_face_t *f, const vec3_t view, float dt)
{
	aas_entityinfo_t self, ent;
	vec3_t eye, target, dir, forward, oldforward, zero = {0, 0, 0};
	float dist, c, oldc, mincos;
	static const float heights[3] = {8, 28, -16};
	bsp_trace_t trace;
	int i, j;

	AAS_EntityInfo(client, &self);
	VectorCopy(self.origin, eye);
	eye[2] += FM_VIEWHEIGHT;
	AngleVectors(view, forward, NULL, NULL);
	AngleVectors(f->gameview, oldforward, NULL, NULL);
	mincos = cos(DEG2RAD(FM_AIMCONE));
	for (i = 0; i < botlibglobals.maxclients; i++)
	{
		if (i == client) continue;
		AAS_EntityInfo(i, &ent);
		if (!ent.valid || ent.type != FM_ET_PLAYER || (ent.flags & FM_EF_DEAD)) continue;
		VectorCopy(ent.origin, target);
		target[2] += 8;
		VectorSubtract(target, eye, dir);
		dist = VectorNormalize(dir);
		if (dist < 1 || dist > FM_AIMRANGE) continue;
		c = DotProduct(forward, dir);
		if (c < mincos)
		{
			//not aimed at it yet: turning towards it fast?
			if (dt <= 0) continue;
			oldc = DotProduct(oldforward, dir);
			if (oldc > 1) oldc = 1;
			else if (oldc < -1) oldc = -1;
			if (c < -1) c = -1;
			if (RAD2DEG(acos(oldc) - acos(c)) < FM_AIMTURN * dt) continue;
		} //end if
		//any of the feet, the chest or the head in sight
		for (j = 0; j < 3; j++)
		{
			VectorCopy(ent.origin, target);
			target[2] += heights[j];
			trace = AAS_Trace(eye, zero, zero, target, client, CONTENTS_SOLID);
			if (trace.fraction >= 1.0f) return qtrue;
		} //end for
	} //end for
	return qfalse;
} //end of the function EA_FaceAiming
//===========================================================================
// Tracks whether the game is fighting and, with bot_faceMove on and the
// game not fighting, turns the view sent towards the way the bot travels.
// The game's own request in bi is left as it is; only input changes.
//===========================================================================
static void EA_FaceMove(int client, const bot_input_t *bi, bot_input_t *input)
{
	ea_face_t *f;
	aas_entityinfo_t self;
	vec3_t dir, target, d;
	float now, dt, frac, step, maxstep, diff, yaw;
	int i, reset, moving;

	if (!eaface || !AAS_Initialized()) return;
	f = &eaface[client];
	//nothing to do unless it is on for this bot, or bot_speedstats reports
	//the fight state; the next time it is wanted it starts afresh
	if (!EA_FaceMoveOn(client) && !(bot_speedstats && bot_speedstats->value > 0))
	{
		f->time = -1;
		f->facing = qfalse;
		return;
	} //end if
	now = AAS_Time();
	if (f->time >= 0 && now == f->time)
	{
		//asked again in the same frame
		if (f->facing) VectorCopy(f->view, input->viewangles);
		return;
	} //end if
	dt = now - f->time;
	AAS_EntityInfo(client, &self);
	VectorSubtract(self.origin, f->origin, d);
	reset = f->time < 0 || dt <= 0 || dt > 0.5f || !self.valid || (self.flags & FM_EF_DEAD) ||
			VectorLength(d) > FM_TELEPORT;
	VectorCopy(self.origin, f->origin);
	f->time = now;
	if (reset)
	{
		dt = 0;
		f->attacktime = f->aimtime = -999;
		VectorCopy(bi->viewangles, f->gameview);
		f->travelset = qfalse;
	} //end if
	//is the game fighting? Within FM_ATTACKHOLD - FM_AIMHOLD of an attack
	//the attack alone keeps it fighting for longer than an aim would
	if (bi->actionflags & ACTION_ATTACK) f->attacktime = now;
	if (self.valid && now - f->attacktime > FM_ATTACKHOLD - FM_AIMHOLD &&
		EA_FaceAiming(client, f, bi->viewangles, dt)) f->aimtime = now;
	VectorCopy(bi->viewangles, f->gameview);
	f->fighting = now - f->attacktime < FM_ATTACKHOLD || now - f->aimtime < FM_AIMHOLD;
	//moves relative to the view: forward on a ladder, say
	if (bi->actionflags & (ACTION_MOVEFORWARD|ACTION_MOVEBACK|ACTION_MOVELEFT|ACTION_MOVERIGHT))
		f->viewtime = now;
	//the way the bot travels: along its route, else the way it moves
	moving = qfalse;
	if (bi->speed > 0 && !bi->dir[2])
	{
		if (f->routetime >= f->resettime && now - f->routetime < FM_ROUTEAGE &&
			DotProduct(f->routedir, bi->dir) > 0) VectorCopy(f->routedir, dir);
		else VectorCopy(bi->dir, dir);
		dir[2] = 0;
		moving = VectorNormalize(dir) > 0.1f;
	} //end if
	if (moving)
	{
		//smooth the angle, so a reversal turns as fast as a small change
		yaw = RAD2DEG(atan2(dir[1], dir[0]));
		if (!f->travelset) f->travelyaw = yaw;
		else
		{
			frac = dt / FM_DIRSMOOTH;
			if (frac > 1) frac = 1;
			f->travelyaw = AngleMod(f->travelyaw + AngleSubtract(yaw, f->travelyaw) * frac);
		} //end else
		f->travelset = qtrue;
	} //end if
	//the game's view, unchanged: off, fighting, movement that uses the view
	//(swimming or climbing, where the move direction depends on the pitch,
	//ladders, rocket jumps), or just spawned or teleported
	if (!EA_FaceMoveOn(client) || f->fighting || bi->dir[2] || now - f->viewtime < FM_VIEWHOLD || reset)
	{
		f->facing = qfalse;
		VectorCopy(bi->viewangles, f->view);
		return;
	} //end if
	target[YAW] = f->travelyaw;
	if (moving && fabs(AngleSubtract(bi->viewangles[YAW], target[YAW])) > FM_FACING)
	{
		//the game looks away from where the bot goes
		target[PITCH] = 0;
	} //end if
	else
	{
		//standing, or the game already looks the way the bot goes (it may
		//look ahead along the route): drift back to where the game looks
		target[PITCH] = bi->viewangles[PITCH];
		target[YAW] = bi->viewangles[YAW];
	} //end else
	//turn smoothly, slowing down near the target, at a limited speed
	frac = FM_TURNGAIN * dt;
	if (frac > 1) frac = 1;
	maxstep = FM_MAXTURN * dt;
	for (i = 0; i < 2; i++)
	{
		diff = AngleSubtract(target[i], f->view[i]);
		step = diff * frac;
		if (step > maxstep) step = maxstep;
		else if (step < -maxstep) step = -maxstep;
		f->view[i] = AngleMod(f->view[i] + step);
	} //end for
	if (f->view[PITCH] > 180) f->view[PITCH] -= 360;
	f->view[ROLL] = bi->viewangles[ROLL];
	f->facing = qtrue;
	VectorCopy(f->view, input->viewangles);
} //end of the function EA_FaceMove
//===========================================================================
// For bot_speedstats: -1 unknown, else 1 if the game is fighting, plus 2 if
// the view sent is bot_faceMove's.
//===========================================================================
int EA_FaceMoveState(int client)
{
	ea_face_t *f;

	if (!eaface || client < 0 || client >= botlibglobals.maxclients) return -1;
	f = &eaface[client];
	if (f->time < 0 || AAS_Time() - f->time > 0.5f) return -1;
	return (f->fighting ? 1 : 0) | (f->facing ? 2 : 0);
} //end of the function EA_FaceMoveState
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_GetInput(int client, float thinktime, bot_input_t *input)
{
	bot_input_t *bi;

	bi = &botinputs[client];
	bi->thinktime = thinktime;
	Com_Memcpy(input, bi, sizeof(bot_input_t));
	EA_FaceMove(client, bi, input);
} //end of the function EA_GetInput
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_ResetInput(int client)
{
	bot_input_t *bi;
	int jumped;

	bi = &botinputs[client];

	bi->thinktime = 0;
	VectorClear(bi->dir);
	bi->speed = 0;
	jumped = bi->actionflags & ACTION_JUMP;
	bi->actionflags = 0;
	if (jumped) bi->actionflags |= ACTION_JUMPEDLASTFRAME;
	if (eaface) eaface[client].resettime = AAS_Time();
} //end of the function EA_ResetInput
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
int EA_Setup(void)
{
	//initialize the bot inputs
	int i;

	botinputs = (bot_input_t *) GetClearedHunkMemory(
									botlibglobals.maxclients * sizeof(bot_input_t));
	eaface = (ea_face_t *) GetClearedHunkMemory(
									botlibglobals.maxclients * sizeof(ea_face_t));
	for (i = 0; i < botlibglobals.maxclients; i++) EA_FaceReset(i);
	bot_faceMove = LibVar("bot_faceMove", "0");
	bot_faceMoveClients = LibVar("bot_faceMoveClients", "0");
	bot_speedstats = LibVar("bot_speedstats", "0");
	return BLERR_NOERROR;
} //end of the function EA_Setup
//===========================================================================
//
// Parameter:			-
// Returns:				-
// Changes Globals:		-
//===========================================================================
void EA_Shutdown(void)
{
	FreeMemory(botinputs);
	botinputs = NULL;
	FreeMemory(eaface);
	eaface = NULL;
	bot_faceMove = NULL;
	bot_faceMoveClients = NULL;
	bot_speedstats = NULL;
} //end of the function EA_Shutdown
