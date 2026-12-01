// bg_skeleton.c -- trap_SkeletonBatch_KQ for game and cgame
//
// Discovered like trap_PhysicsBatch_KQ (bg_physics.c): the system call number
// comes from trap_GetValue, and a QVM calls it through a function pointer.

#include "../qcommon/q_shared.h"
#include "bg_public.h"
#include "bg_skeleton.h"

qboolean	trap_GetValue( char *value, int valueSize, const char *key );
void		trap_Cvar_VariableStringBuffer( const char *var_name, char *buffer, int bufsize );
#ifndef Q3_VM
int			trap_SkeletonBatch_KQ( int num, const void *cmds, int cmdBytes, void *results, int resultBytes );
#endif

static int	sb_syscall = -1;		// -1 = not asked yet, 0 = not available

qboolean BG_SkeletonAvailable( void ) {
	char buf[32];

	if ( sb_syscall < 0 ) {
		sb_syscall = 0;
		// an engine without the extension system has no //trap_GetValue cvar
		trap_Cvar_VariableStringBuffer( "//trap_GetValue", buf, sizeof( buf ) );
		if ( atoi( buf ) != 700 ) {
			return qfalse;
		}
		if ( trap_GetValue( buf, sizeof( buf ), "trap_SkeletonBatch_KQ" ) ) {
			sb_syscall = atoi( buf );
		}
	}
	return sb_syscall > 0 ? qtrue : qfalse;
}

int BG_SkeletonBatch( const void *cmds, int cmdBytes, void *results, int resultBytes ) {
	if ( !BG_SkeletonAvailable() ) {
		return 0;
	}
#ifdef Q3_VM
	return ( (int (*)( const void *, int, void *, int ))( ~sb_syscall ) )( cmds, cmdBytes, results, resultBytes );
#else
	return trap_SkeletonBatch_KQ( sb_syscall, cmds, cmdBytes, results, resultBytes );
#endif
}

void BG_SB_Init( sbBuffer_t *buf, void *data, int size ) {
	buf->data = (byte *)data;
	buf->size = size;
	buf->used = 0;
	buf->count = 0;
}

void *BG_SB_Add( sbBuffer_t *buf, int op, int size ) {
	sbHeader_t *hdr;

	size = ( size + 3 ) & ~3;
	if ( buf->used + size > buf->size ) {
		return NULL;
	}
	hdr = (sbHeader_t *)( buf->data + buf->used );
	memset( hdr, 0, size );
	hdr->op = op;
	hdr->size = size;
	buf->used += size;
	buf->count++;
	return hdr;
}

int BG_SB_Run( sbBuffer_t *buf, void *results, int resultBytes ) {
	int n = BG_SkeletonBatch( buf->data, buf->used, results, resultBytes );
	buf->used = 0;
	buf->count = 0;
	return n;
}

const sbHeader_t *BG_SB_Result( const void *results, int resultBytes, int n ) {
	const byte *p = (const byte *)results;
	int pos = 0;

	while ( pos + (int)sizeof( sbHeader_t ) <= resultBytes ) {
		const sbHeader_t *hdr = (const sbHeader_t *)( p + pos );
		if ( hdr->size < (int)sizeof( sbHeader_t ) ) {
			return NULL;
		}
		if ( n-- == 0 ) {
			return hdr;
		}
		pos += hdr->size;
	}
	return NULL;
}


/*
===============================================================================

SELF TEST

===============================================================================
*/

#define SK_JOINTS		7
#define SK_FRAMES		13		// the whole frame list of the test model
#define SK_STEPS		4		// poses per frame in the sweeps

static const char *sk_jointNames[ SK_JOINTS ] = {
	"root", "spine", "shoulder_r", "tag_weapon", "shoulder_l", "leg", "blade_tip"
};
static const char *sk_animNames[3] = { "idle", "swing", "still" };
static const int sk_animFirst[3] = { 0, 4, 12 };
static const int sk_animCount[3] = { 4, 8, 1 };
static const int sk_animLoop[3] = { 1, 0, 0 };

static int	sk_cmds[8192];		// ints, so records are 4-byte aligned
static int	sk_results[16384];

typedef struct {
	unsigned int	hash;
	float			intPos, intAxis;		// largest differences from the renderer's tags at whole frames
	float			fracPos, fracAxis;		// and between frames (slerp there, nlerp here)
	float			worldPos, worldAxis;	// whole frames, placed in the world
	int				compared;
} skStats_t;

static unsigned int SK_Hash( unsigned int h, const void *data, int n ) {
	const byte *p = (const byte *)data;
	while ( n-- > 0 ) {
		h = ( h ^ *p++ ) * 16777619u;	// FNV-1a
	}
	return h;
}

static float SK_Max( float a, float b ) {
	return a > b ? a : b;
}

static sbPose_t *SK_AddPose( sbBuffer_t *b, int model ) {
	sbPose_t *c = BG_SB_Add( b, SB_POSE, sizeof( sbPose_t ) + SK_JOINTS * sizeof( int ) );
	int *joints = (int *)( c + 1 );
	int i;

	c->model = model;
	c->numJoints = SK_JOINTS;
	for ( i = 0; i < SK_JOINTS; i++ ) {
		joints[i] = i;
	}
	return c;
}

// the frame a sweep step poses: SK_STEPS per frame, up to the last frame
static float SK_Frame( int k ) {
	return (float)k / SK_STEPS;
}

static void SK_Compare( const sbOrientation_t *got, const orientation_t *tag, const vec3_t origin,
	vec3_t axis[3], float *pos, float *ax ) {
	vec3_t o, a[3];
	int j, k;

	VectorCopy( origin, o );
	for ( j = 0; j < 3; j++ ) {
		VectorMA( o, tag->origin[j], axis[j], o );
	}
	for ( j = 0; j < 3; j++ ) {
		VectorClear( a[j] );
		for ( k = 0; k < 3; k++ ) {
			VectorMA( a[j], tag->axis[j][k], axis[k], a[j] );
		}
	}
	for ( j = 0; j < 3; j++ ) {
		*pos = SK_Max( *pos, fabs( got->origin[j] - o[j] ) );
		for ( k = 0; k < 3; k++ ) {
			*ax = SK_Max( *ax, fabs( got->axis[j][k] - a[j][k] ) );
		}
	}
}

// runs the poses in b, hashes them and, with lerpTag, compares them with the
// renderer's tags; world says whether they were placed with origin and axis
static qboolean SK_RunPoses( sbBuffer_t *b, const float *frames, qboolean world, const vec3_t origin, vec3_t axis[3],
	bgLerpTagFunc_t lerpTag, skStats_t *s ) {
	int n = b->count, i, j;
	int ran = BG_SB_Run( b, sk_results, sizeof( sk_results ) );

	if ( ran != n ) {
		return qfalse;
	}
	for ( i = 0; i < n; i++ ) {
		const sbPoseResult_t *r = (const sbPoseResult_t *)BG_SB_Result( sk_results, sizeof( sk_results ), i );
		const sbOrientation_t *o;
		int start, end;
		float frac;

		if ( !r || r->hdr.op != SB_POSE || r->numJoints != SK_JOINTS
			|| r->hdr.size != (int)sizeof( *r ) + SK_JOINTS * (int)sizeof( sbOrientation_t ) ) {
			return qfalse;
		}
		s->hash = SK_Hash( s->hash, r, r->hdr.size );
		if ( !lerpTag || !frames ) {
			continue;
		}
		o = (const sbOrientation_t *)( r + 1 );
		start = (int)frames[i];
		frac = frames[i] - start;
		end = start + 1 < SK_FRAMES ? start + 1 : start;
		for ( j = 0; j < SK_JOINTS; j++ ) {
			orientation_t tag;
			if ( !lerpTag( &tag, BG_SKELTEST_MODEL, start, end, frac, sk_jointNames[j] ) ) {
				return qfalse;
			}
			if ( world ) {
				SK_Compare( &o[j], &tag, origin, axis, &s->worldPos, &s->worldAxis );
			} else if ( frac == 0.0f ) {
				SK_Compare( &o[j], &tag, origin, axis, &s->intPos, &s->intAxis );
			} else {
				SK_Compare( &o[j], &tag, origin, axis, &s->fracPos, &s->fracAxis );
			}
			s->compared++;
		}
	}
	return qtrue;
}

void BG_SkeletonSelfTest( void (*print)( const char *msg ), bgLerpTagFunc_t lerpTag ) {
	static float frames[ SK_FRAMES * SK_STEPS ];
	sbBuffer_t b;
	sbRegisterModel_t *reg;
	sbJointIndex_t *ji;
	sbAnimInfo_t *ai;
	sbPose_t *p;
	const sbModelResult_t *mr;
	skStats_t s;
	vec3_t origin, identity[3], axis[3], angles;
	char line[512];
	const char *setup = "ok";
	qboolean partial = qfalse;
	int i, n, model = SB_INVALID_MODEL;

	if ( !BG_SkeletonAvailable() ) {
		print( "skeltest: trap_SkeletonBatch_KQ not available\n" );
		return;
	}
	memset( &s, 0, sizeof( s ) );
	s.hash = 2166136261u;
	VectorClear( origin );
	AxisClear( identity );		// model space; the commands send an all-zero axis for it

	// models, joints and animations
	BG_SB_Init( &b, sk_cmds, sizeof( sk_cmds ) );
	reg = BG_SB_Add( &b, SB_REGISTER_MODEL, sizeof( *reg ) );
	Q_strncpyz( reg->name, BG_SKELTEST_MODEL, sizeof( reg->name ) );
	reg = BG_SB_Add( &b, SB_REGISTER_MODEL, sizeof( *reg ) );
	Q_strncpyz( reg->name, BG_SKELTEST_MODEL, sizeof( reg->name ) );
	reg = BG_SB_Add( &b, SB_REGISTER_MODEL, sizeof( *reg ) );
	Q_strncpyz( reg->name, "models/skeltest/missing.iqm", sizeof( reg->name ) );
	BG_SB_Add( &b, SB_REGISTER_MODEL, sizeof( *reg ) );	// an empty name: refused, not fatal
	n = BG_SB_Run( &b, sk_results, sizeof( sk_results ) );
	mr = (const sbModelResult_t *)BG_SB_Result( sk_results, sizeof( sk_results ), 0 );
	if ( n != 4 || !mr || mr->model == SB_INVALID_MODEL ) {
		print( "skeltest: " BG_SKELTEST_MODEL " didn't load\n" );
		return;
	}
	model = mr->model;
	if ( mr->numJoints != SK_JOINTS || mr->numFrames != SK_FRAMES || mr->numAnims != 3 ) {
		setup = "model";
	}
	mr = (const sbModelResult_t *)BG_SB_Result( sk_results, sizeof( sk_results ), 1 );
	if ( mr->model != model ) {
		setup = "reregister";
	}
	mr = (const sbModelResult_t *)BG_SB_Result( sk_results, sizeof( sk_results ), 2 );
	if ( mr->model != SB_INVALID_MODEL ) {
		setup = "missing";
	}
	mr = (const sbModelResult_t *)BG_SB_Result( sk_results, sizeof( sk_results ), 3 );
	if ( mr->model != SB_INVALID_MODEL ) {
		setup = "empty name";
	}
	if ( !trap_GetValue( line, sizeof( line ), "trap_SkeletonBatch_KQ_version" ) || atoi( line ) != SB_VERSION ) {
		setup = "version";
	}

	for ( i = 0; i < SK_JOINTS; i++ ) {
		ji = BG_SB_Add( &b, SB_JOINT_INDEX, sizeof( *ji ) );
		ji->model = model;
		Q_strncpyz( ji->name, sk_jointNames[i], sizeof( ji->name ) );
	}
	ji = BG_SB_Add( &b, SB_JOINT_INDEX, sizeof( *ji ) );
	ji->model = model;
	Q_strncpyz( ji->name, "nothing", sizeof( ji->name ) );
	for ( i = 0; i < 3; i++ ) {
		ai = BG_SB_Add( &b, SB_ANIM_INFO, sizeof( *ai ) );
		ai->model = model;
		ai->anim = i;
	}
	n = BG_SB_Run( &b, sk_results, sizeof( sk_results ) );
	if ( n != SK_JOINTS + 4 ) {
		setup = "lookups";
	} else {
		for ( i = 0; i <= SK_JOINTS; i++ ) {
			const sbResult_t *r = (const sbResult_t *)BG_SB_Result( sk_results, sizeof( sk_results ), i );
			if ( r->value != ( i < SK_JOINTS ? i : -1 ) ) {
				setup = "joints";
			}
		}
		for ( i = 0; i < 3; i++ ) {
			const sbAnimResult_t *r = (const sbAnimResult_t *)BG_SB_Result( sk_results, sizeof( sk_results ), SK_JOINTS + 1 + i );
			if ( strcmp( r->name, sk_animNames[i] ) || r->firstFrame != sk_animFirst[i]
				|| r->numFrames != sk_animCount[i] || r->loop != sk_animLoop[i] ) {
				setup = "animations";
			}
		}
	}

	// results that don't fit: the second pose doesn't run
	SK_AddPose( &b, model );
	SK_AddPose( &b, model );
	n = BG_SB_Run( &b, sk_results, sizeof( sbPoseResult_t ) + SK_JOINTS * sizeof( sbOrientation_t ) + 4 );
	partial = n == 1;

	// the whole frame list in model space, against the renderer's tags
	for ( i = 0; i < SK_FRAMES * SK_STEPS - SK_STEPS + 1; i++ ) {
		frames[i] = SK_Frame( i );
		p = SK_AddPose( &b, model );
		p->numLayers = 1;
		p->layers[0].anim = -1;
		p->layers[0].frame = frames[i];
		p->layers[0].rootJoint = -1;
	}
	if ( !SK_RunPoses( &b, frames, qfalse, origin, identity, lerpTag, &s ) ) {
		setup = "model space poses";
	}

	// whole frames placed in the world, as an entity with origin and axis
	VectorSet( origin, 100.0f, -50.0f, 20.0f );
	VectorSet( angles, 30.0f, 60.0f, 10.0f );
	AnglesToAxis( angles, axis );
	for ( i = 0; i < SK_FRAMES; i++ ) {
		frames[i] = (float)i;
		p = SK_AddPose( &b, model );
		p->numLayers = 1;
		p->layers[0].anim = -1;
		p->layers[0].frame = frames[i];
		p->layers[0].rootJoint = -1;
		VectorCopy( origin, p->origin );
		AxisCopy( axis, p->axis );
	}
	if ( !SK_RunPoses( &b, frames, qtrue, origin, axis, lerpTag, &s ) ) {
		setup = "world poses";
	}

	// layered blends of the named animations (hashed only)
	for ( i = 0; i < 40; i++ ) {
		p = SK_AddPose( &b, model );
		p->numLayers = 1 + i % 3;
		p->layers[0].anim = 1;
		p->layers[0].frame = i * 0.37f - 2.0f;
		p->layers[0].rootJoint = -1;
		p->layers[1].anim = 0;
		p->layers[1].frame = i * 0.21f;
		p->layers[1].weight = 0.5f;
		p->layers[1].rootJoint = 2;
		p->layers[2].anim = 2;
		p->layers[2].weight = 0.25f;
		p->layers[2].rootJoint = -1;
		VectorCopy( origin, p->origin );
		AxisCopy( axis, p->axis );
	}
	if ( !SK_RunPoses( &b, NULL, qtrue, origin, axis, NULL, &s ) ) {
		setup = "blended poses";
	}

	Com_sprintf( line, sizeof( line ), "skeltest: setup %s partial %s hash %08x", setup, partial ? "ok" : "FAILED", s.hash );
	if ( lerpTag ) {
		Com_sprintf( line + strlen( line ), sizeof( line ) - strlen( line ),
			" lerptag %i frames %.6f %.6f between %.6f %.6f world %.6f %.6f\n", s.compared,
			s.intPos, s.intAxis, s.fracPos, s.fracAxis, s.worldPos, s.worldAxis );
	} else {
		Q_strcat( line, sizeof( line ), " lerptag none\n" );
	}
	print( line );
}
