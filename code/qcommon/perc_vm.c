/*
===========================================================================
trap_PerceptionBatch_KQ: runs a game module's buffer of perception commands
(code/qcommon/perc_batch.h): a view cone with a spotting delay, and memory
of where targets were seen or noticed, fading over a few seconds (#374).

The engine keeps no state: every command carries the module's memory of
one observer and one target, and its result the updated memory. All maths
is DM_* (q_math.c), so the results are the same on every platform.
===========================================================================
*/

#include "vm_local.h"
#include "perc_batch.h"

#define PE_DEF_FOV			120.0f
#define PE_DEF_TRACK_FOV	180.0f
#define PE_DEF_EDGE			0.35f
#define PE_DEF_SPOT_TIME	0.25f
#define PE_DEF_SPOT_DIST	512.0f
#define PE_DEF_MOTION		320.0f
#define PE_DEF_MEMORY		4.0f

/* the longest gap between two looks that still counts towards spotting */
#define PE_MAX_STEP			0.5f

typedef struct {
	float	cosHalfFov;
	float	cosHalfTrack;
	float	edgeFactor;
	float	spotTime;
	float	spotDistance;
	float	motionSpeed;
	float	memoryTime;
} peObserver_t;


/* a module address as a pointer, bounds-checked for QVMs */
static byte *PE_Ptr( const vm_t *vm, intptr_t addr, int length ) {
	if ( length < 0 ) {
		Com_Error( ERR_DROP, "trap_PerceptionBatch_KQ: negative length" );
	}
	if ( vm->entryPoint ) {
		return (byte *)addr;
	}
	VM_CheckBounds( vm, (unsigned int)addr, (unsigned int)length );
	return (byte *)vm->dataBase + (unsigned int)addr;
}


static void PE_BadCommand( const char *what, int op, int size ) {
	Com_Error( ERR_DROP, "trap_PerceptionBatch_KQ: %s (op %i, size %i)", what, op, size );
}


static float PE_Clamp( float f, float lo, float hi ) {
	if ( !( f >= lo ) ) {		/* NaN too */
		return lo;
	}
	return f > hi ? hi : f;
}


/* a field, or its default when 0 (or not a number) */
static float PE_Param( float f, float def, float lo, float hi ) {
	if ( !( f > 0.0f ) ) {
		return def;
	}
	return PE_Clamp( f, lo, hi );
}


static float PE_CosHalf( float fovDegrees ) {
	if ( fovDegrees >= 360.0f ) {
		return -2.0f;			/* everything is inside */
	}
	return DM_Cos( (float)DEG2RAD( fovDegrees * 0.5f ) );
}


static void PE_Observer( const peParams_t *p, peObserver_t *o ) {
	float fov, track;

	fov = PE_Param( p->fov, PE_DEF_FOV, 1.0f, 360.0f );
	track = PE_Param( p->trackFov, PE_DEF_TRACK_FOV, 1.0f, 360.0f );
	if ( track < fov ) {
		track = fov;
	}
	o->cosHalfFov = PE_CosHalf( fov );
	o->cosHalfTrack = PE_CosHalf( track );
	/* 0 is a valid edge factor, but 0 means the default: pass a tiny value for "blind at the edge" */
	o->edgeFactor = PE_Param( p->edgeFactor, PE_DEF_EDGE, 0.0f, 1.0f );
	o->spotTime = PE_Param( p->spotTime, PE_DEF_SPOT_TIME, 0.001f, 60.0f );
	o->spotDistance = PE_Param( p->spotDistance, PE_DEF_SPOT_DIST, 1.0f, 65536.0f );
	o->motionSpeed = PE_Param( p->motionSpeed, PE_DEF_MOTION, 1.0f, 65536.0f );
	o->memoryTime = PE_Param( p->memoryTime, PE_DEF_MEMORY, 0.001f, 3600.0f );
}


/* confidence left from start after (now - then) ms */
static float PE_Faded( const peObserver_t *o, float start, int then, int now ) {
	/* in double: a module's memory can hold any times, and int subtraction could overflow */
	float age = (float)( ( (double)now - (double)then ) * 0.001 );

	if ( age < 0.0f ) {
		age = 0.0f;
	}
	return PE_Clamp( start * ( 1.0f - age / o->memoryTime ), 0.0f, 1.0f );
}


/* fills the result's memory fields from mem at time now */
static void PE_Recall( const peObserver_t *o, const peMemory_t *mem, int now, peResult_t *r ) {
	float seen = 0.0f, noticed = 0.0f;

	if ( mem->flags & PEM_SPOTTED ) {
		seen = 1.0f;
	} else if ( mem->flags & PEM_SEEN ) {
		seen = PE_Faded( o, 1.0f, mem->seenTime, now );
	}
	if ( mem->flags & PEM_NOTICED ) {
		noticed = PE_Faded( o, mem->noticeConfidence, mem->noticeTime, now );
	}

	r->confidence = seen > noticed ? seen : noticed;
	if ( r->confidence <= 0.0f ) {
		return;
	}
	r->flags |= PER_KNOWN;
	if ( seen >= noticed ) {
		VectorCopy( mem->seenOrigin, r->knownOrigin );
		r->knownRadius = 0.0f;
		r->knownTime = mem->seenTime;
	} else {
		VectorCopy( mem->noticeOrigin, r->knownOrigin );
		r->knownRadius = mem->noticeRadius;
		r->knownTime = mem->noticeTime;
	}
}


static void PE_See( const peSee_t *c, peResult_t *r ) {
	peObserver_t o;
	peMemory_t mem = c->memory;
	vec3_t dir, forward;
	float dist, cosAngle, step, visibility, speed, rate, offCentre, weight, far;
	qboolean inSight, wasSpotted;

	PE_Observer( &c->params, &o );

	/* time since the last look; nothing for the first */
	step = 0.0f;
	if ( mem.updateTime > 0 && c->time > mem.updateTime ) {
		step = (float)( c->time - mem.updateTime ) * 0.001f;
		if ( step > PE_MAX_STEP ) {
			step = PE_MAX_STEP;
		}
	}
	mem.updateTime = c->time;

	VectorSubtract( c->target, c->eye, dir );
	dist = DM_Sqrt( DotProduct( dir, dir ) );
	DM_AngleVectors( c->viewAngles, forward, NULL, NULL );
	cosAngle = dist > 0.001f ? DotProduct( dir, forward ) / dist : 1.0f;
	cosAngle = PE_Clamp( cosAngle, -1.0f, 1.0f );
	r->distance = dist;
	r->angle = (float)RAD2DEG( DM_Atan2( DM_Sqrt( 1.0f - cosAngle * cosAngle ), cosAngle ) );

	wasSpotted = ( mem.flags & PEM_SPOTTED ) ? qtrue : qfalse;
	visibility = PE_Clamp( c->visibility, 0.0f, 1.0f );
	if ( cosAngle >= o.cosHalfFov ) {
		r->flags |= PER_IN_CONE;
	}
	if ( cosAngle >= o.cosHalfTrack ) {
		r->flags |= PER_IN_TRACK;
	}
	/* a spotted target is kept track of in the wider cone */
	inSight = ( visibility > 0.0f && ( r->flags & ( wasSpotted ? PER_IN_TRACK : PER_IN_CONE ) ) ) ? qtrue : qfalse;

	if ( inSight && !wasSpotted ) {
		/* a target seen a moment ago is found again faster */
		if ( mem.flags & PEM_SEEN ) {
			float left = PE_Faded( &o, 1.0f, mem.seenTime, c->time );
			if ( mem.spot < left ) {
				mem.spot = left;
			}
		}
		/* 0 at the centre, 1 at the edge of the cone */
		offCentre = o.cosHalfFov > -1.0f ? ( 1.0f - cosAngle ) / ( 1.0f - o.cosHalfFov ) : ( 1.0f - cosAngle ) * 0.5f;
		offCentre = PE_Clamp( offCentre, 0.0f, 1.0f );
		weight = 1.0f - ( 1.0f - o.edgeFactor ) * offCentre;
		far = dist > o.spotDistance ? dist / o.spotDistance : 1.0f;
		speed = DM_Sqrt( DotProduct( c->velocity, c->velocity ) );
		rate = visibility * weight * ( 1.0f + speed / o.motionSpeed ) / ( o.spotTime * far );
		mem.spot += rate * step;
		if ( mem.spot >= 1.0f ) {
			mem.spot = 1.0f;
			mem.flags |= PEM_SPOTTED;
			mem.spottedTime = c->time;
			r->flags |= PER_NEW;
		}
	} else if ( !inSight ) {
		if ( wasSpotted ) {
			mem.flags &= ~PEM_SPOTTED;
			r->flags |= PER_LOST;
		}
		/* unfinished spotting is lost in a second; a seen target's memory does the rest */
		mem.spot -= step;
		if ( mem.spot < 0.0f ) {
			mem.spot = 0.0f;
		}
	}

	if ( mem.flags & PEM_SPOTTED ) {
		r->flags |= PER_SPOTTED;
		mem.flags |= PEM_SEEN;
		mem.seenTime = c->time;
		VectorCopy( c->target, mem.seenOrigin );
		VectorCopy( c->velocity, mem.seenVelocity );
	}

	PE_Recall( &o, &mem, c->time, r );
	r->memory = mem;
}


/* a number from 0 to 1 that depends only on its arguments */
static float PE_Hash( unsigned int seed, unsigned int time, unsigned int salt ) {
	unsigned int h = seed * 0x9e3779b1u ^ time * 0x85ebca6bu ^ salt * 0xc2b2ae35u;

	h ^= h >> 16;
	h *= 0x7feb352du;
	h ^= h >> 15;
	h *= 0x846ca68bu;
	h ^= h >> 16;
	return (float)( h >> 8 ) * ( 1.0f / 16777216.0f );
}


static void PE_Notice( const peNotice_t *c, peResult_t *r ) {
	peObserver_t o;
	peMemory_t mem = c->memory;
	vec3_t dir;
	float dist, radius, yaw, z, len, horiz;

	PE_Observer( &c->params, &o );

	VectorSubtract( c->origin, c->eye, dir );
	dist = DM_Sqrt( DotProduct( dir, dir ) );
	r->distance = dist;
	radius = PE_Clamp( c->minRadius, 0.0f, 65536.0f ) + PE_Clamp( c->error, 0.0f, 10.0f ) * dist;

	/* a point in the ball of that radius, from the seed: a direction, then a distance */
	yaw = PE_Hash( (unsigned int)c->seed, (unsigned int)c->time, 1 ) * (float)( 2.0 * M_PI );
	z = PE_Hash( (unsigned int)c->seed, (unsigned int)c->time, 2 ) * 2.0f - 1.0f;
	len = radius * PE_Hash( (unsigned int)c->seed, (unsigned int)c->time, 3 );
	horiz = DM_Sqrt( 1.0f - z * z );
	mem.noticeOrigin[0] = c->origin[0] + len * horiz * DM_Cos( yaw );
	mem.noticeOrigin[1] = c->origin[1] + len * horiz * DM_Sin( yaw );
	mem.noticeOrigin[2] = c->origin[2] + len * z;
	mem.noticeRadius = radius;
	mem.noticeConfidence = PE_Clamp( c->confidence, 0.0f, 1.0f );
	mem.noticeTime = c->time;
	mem.flags |= PEM_NOTICED;

	PE_Recall( &o, &mem, c->time, r );
	r->memory = mem;
}


/*
====================
PercVM_Batch

Runs the commands in order and returns how many ran. Stops early, without
running the command, when its result would not fit.
====================
*/
intptr_t PercVM_Batch( vm_t *vm, intptr_t cmdAddr, int cmdBytes, intptr_t resultAddr, int resultBytes ) {
	const byte *cmds;
	byte *results;
	int pos, rpos, count;

	if ( cmdBytes < 0 || resultBytes < 0 ) {
		Com_Error( ERR_DROP, "trap_PerceptionBatch_KQ: negative length" );
	}
	cmds = PE_Ptr( vm, cmdAddr, cmdBytes );
	results = PE_Ptr( vm, resultAddr, resultBytes );

	pos = rpos = count = 0;
	while ( pos < cmdBytes ) {
		const byte *cmd = cmds + pos;
		peHeader_t hdr;
		peResult_t r;
		int expected;

		if ( cmdBytes - pos < (int)sizeof( hdr ) ) {
			PE_BadCommand( "truncated command", 0, cmdBytes - pos );
		}
		Com_Memcpy( &hdr, cmd, sizeof( hdr ) );
		if ( hdr.size < (int)sizeof( hdr ) || ( hdr.size & 3 ) || hdr.size > cmdBytes - pos ) {
			PE_BadCommand( "bad command size", hdr.op, hdr.size );
		}
		switch ( hdr.op ) {
		case PE_SEE: expected = sizeof( peSee_t ); break;
		case PE_NOTICE: expected = sizeof( peNotice_t ); break;
		case PE_RECALL: expected = sizeof( peRecall_t ); break;
		default:
			PE_BadCommand( "unknown op", hdr.op, hdr.size );
			expected = 0;
			break;
		}
		if ( hdr.size != expected ) {
			PE_BadCommand( "wrong size for this op", hdr.op, hdr.size );
		}
		if ( resultBytes - rpos < (int)sizeof( r ) ) {
			break;
		}

		Com_Memset( &r, 0, sizeof( r ) );
		r.hdr.op = hdr.op;
		r.hdr.size = sizeof( r );
		switch ( hdr.op ) {
		case PE_SEE: {
			peSee_t c;
			Com_Memcpy( &c, cmd, sizeof( c ) );
			PE_See( &c, &r );
			break;
		}
		case PE_NOTICE: {
			peNotice_t c;
			Com_Memcpy( &c, cmd, sizeof( c ) );
			PE_Notice( &c, &r );
			break;
		}
		case PE_RECALL: {
			peRecall_t c;
			peObserver_t o;
			Com_Memcpy( &c, cmd, sizeof( c ) );
			PE_Observer( &c.params, &o );
			PE_Recall( &o, &c.memory, c.time, &r );
			r.memory = c.memory;
			break;
		}
		default:
			break;
		}
		Com_Memcpy( results + rpos, &r, sizeof( r ) );

		pos += hdr.size;
		rpos += sizeof( r );
		count++;
	}

	return count;
}
