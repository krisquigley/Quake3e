/*
===========================================================================
trap_SkeletonBatch_KQ: runs a module's buffer of skeleton commands
(code/skeleton/skel_batch.h) with the pose code in code/skeleton/skel.c.

Each module (game, cgame) has its own list of registered models, loaded
through the file system on SB_REGISTER_MODEL and freed in VM_Free, so the
next module starts clean. Poses keep no state.
===========================================================================
*/

#include "vm_local.h"
#include "../skeleton/skel_public.h"
#include "../skeleton/skel_batch.h"

typedef char sb_check_joints[ ( SB_MAX_POSE_JOINTS >= SKEL_MAX_JOINTS && SB_NAME_LEN == SKEL_NAME_LEN ) ? 1 : -1 ];

typedef struct {
	char			name[ SB_NAME_LEN ];
	skelModel_t		*model;			/* NULL: the file was missing or unusable */
} sbModel_t;

typedef struct {
	sbModel_t		models[ SB_MAX_MODELS ];
	int				numModels;
} sbModule_t;

static sbModule_t	sb_modules[ VM_COUNT ];


static void SB_FreeModule( sbModule_t *m ) {
	int i;

	for ( i = 0; i < m->numModels; i++ ) {
		if ( m->models[i].model ) {
			Z_Free( m->models[i].model );
		}
	}
	Com_Memset( m, 0, sizeof( *m ) );
}


static void *SB_Alloc( size_t bytes ) {
	if ( bytes > 0x7fffffff ) {
		return NULL;
	}
	return Z_Malloc( (int)bytes );
}


/* a module address as a pointer, bounds-checked for QVMs */
static byte *SB_Ptr( const vm_t *vm, intptr_t addr, int length ) {
	if ( length < 0 ) {
		Com_Error( ERR_DROP, "trap_SkeletonBatch_KQ: negative length" );
	}
	if ( vm->entryPoint ) {
		return (byte *)addr;
	}
	VM_CheckBounds( vm, (unsigned int)addr, (unsigned int)length );
	return (byte *)vm->dataBase + (unsigned int)addr;
}


static void SB_BadCommand( const char *what, int op, int size ) {
	Com_Error( ERR_DROP, "trap_SkeletonBatch_KQ: %s (op %i, size %i)", what, op, size );
}


static void SB_CheckSize( const sbHeader_t *hdr, int expected ) {
	if ( hdr->size != expected ) {
		SB_BadCommand( "wrong size for this op", hdr->op, hdr->size );
	}
}


static const skelModel_t *SB_Model( const sbModule_t *m, int handle, int op ) {
	if ( handle < 0 || handle >= m->numModels || !m->models[handle].model ) {
		Com_Error( ERR_DROP, "trap_SkeletonBatch_KQ: bad model handle %i (op %i)", handle, op );
	}
	return m->models[handle].model;
}


static int SB_RegisterModel( sbModule_t *m, const char *requested ) {
	char name[ SB_NAME_LEN ], err[128];
	sbModel_t *slot;
	void *buf;
	int i, length;

	Q_strncpyz( name, requested, sizeof( name ) );
	if ( !name[0] ) {
		return SB_INVALID_MODEL;	/* FS_ReadFile would stop the engine */
	}
	for ( i = 0; i < m->numModels; i++ ) {
		if ( !Q_stricmp( m->models[i].name, name ) ) {
			return m->models[i].model ? i : SB_INVALID_MODEL;
		}
	}
	if ( m->numModels >= SB_MAX_MODELS ) {
		Com_Printf( S_COLOR_YELLOW "trap_SkeletonBatch_KQ: no room for %s (%i models)\n", name, SB_MAX_MODELS );
		return SB_INVALID_MODEL;
	}

	/* a missing or bad file takes a slot too, so asking again is cheap */
	slot = &m->models[ m->numModels++ ];
	Q_strncpyz( slot->name, name, sizeof( slot->name ) );
	length = FS_ReadFile( name, &buf );
	if ( length < 0 || !buf ) {
		Com_Printf( S_COLOR_YELLOW "trap_SkeletonBatch_KQ: %s not found\n", name );
		return SB_INVALID_MODEL;
	}
	slot->model = Skel_LoadIQM( buf, length, SB_Alloc, err, sizeof( err ) );
	FS_FreeFile( buf );
	if ( !slot->model ) {
		Com_Printf( S_COLOR_YELLOW "trap_SkeletonBatch_KQ: %s: %s\n", name, err );
		return SB_INVALID_MODEL;
	}
	return m->numModels - 1;
}


/*
Poses a model and writes the asked joints' orientations, moved into world
space by the command's origin and axis, the way the renderer places a tag
on an entity (CG_PositionRotatedEntityOnTag).
*/
static void SB_Pose( const sbModule_t *m, const byte *cmd, const sbHeader_t *hdr, byte *out ) {
	static skelTransform_t pose[ SKEL_MAX_JOINTS ];
	static float mats[ SKEL_MAX_JOINTS ][12];
	skelLayer_t layers[ SB_MAX_LAYERS ];
	const skelModel_t *model;
	sbPose_t c;
	sbPoseResult_t r;
	vec3_t axis[3];
	int i, j, k;

	Com_Memcpy( &c, cmd, sizeof( c ) );
	model = SB_Model( m, c.model, hdr->op );
	for ( i = 0; i < c.numLayers; i++ ) {
		layers[i].anim = c.layers[i].anim;
		layers[i].frame = c.layers[i].frame;
		layers[i].weight = c.layers[i].weight;
		layers[i].rootJoint = c.layers[i].rootJoint;
	}
	if ( !Skel_Pose( model, layers, c.numLayers, pose ) ) {
		SB_BadCommand( "a layer's animation or joint is out of range", hdr->op, hdr->size );
	}
	Skel_ModelSpace( model, pose, mats );

	Com_Memcpy( axis, c.axis, sizeof( axis ) );
	if ( VectorCompare( axis[0], vec3_origin ) && VectorCompare( axis[1], vec3_origin )
		&& VectorCompare( axis[2], vec3_origin ) ) {
		AxisClear( axis );
	}

	r.hdr.op = hdr->op;
	r.hdr.size = sizeof( r ) + c.numJoints * sizeof( sbOrientation_t );
	r.numJoints = c.numJoints;
	Com_Memcpy( out, &r, sizeof( r ) );
	out += sizeof( r );

	for ( i = 0; i < c.numJoints; i++ ) {
		const float *mat;
		sbOrientation_t o;
		vec3_t tagAxis[3];
		int joint;

		Com_Memcpy( &joint, cmd + sizeof( c ) + i * sizeof( int ), sizeof( int ) );
		if ( joint < 0 || joint >= model->numJoints ) {
			SB_BadCommand( "joint index out of range", hdr->op, hdr->size );
		}
		mat = mats[joint];
		/* model space, as R_IQMLerpTag reads the matrix */
		for ( j = 0; j < 3; j++ ) {
			for ( k = 0; k < 3; k++ ) {
				tagAxis[j][k] = mat[ k * 4 + j ];
			}
		}
		/* moved by the entity */
		VectorCopy( c.origin, o.origin );
		for ( j = 0; j < 3; j++ ) {
			VectorMA( o.origin, mat[ j * 4 + 3 ], axis[j], o.origin );
		}
		for ( j = 0; j < 3; j++ ) {
			VectorClear( o.axis[j] );
			for ( k = 0; k < 3; k++ ) {
				VectorMA( o.axis[j], tagAxis[j][k], axis[k], o.axis[j] );
			}
		}
		Com_Memcpy( out, &o, sizeof( o ) );
		out += sizeof( o );
	}
}


/*
====================
SkelVM_Batch

Runs the commands in order and returns how many ran. Stops early, without
running the command, when its result would not fit.
====================
*/
intptr_t SkelVM_Batch( vm_t *vm, intptr_t cmdAddr, int cmdBytes, intptr_t resultAddr, int resultBytes ) {
	sbModule_t *m;
	const byte *cmds;
	byte *results;
	int pos, rpos, count;

	if ( (unsigned)vm->index >= VM_COUNT ) {
		Com_Error( ERR_DROP, "trap_SkeletonBatch_KQ: bad module" );
	}
	if ( cmdBytes < 0 || resultBytes < 0 ) {
		Com_Error( ERR_DROP, "trap_SkeletonBatch_KQ: negative length" );
	}

	cmds = SB_Ptr( vm, cmdAddr, cmdBytes );
	results = SB_Ptr( vm, resultAddr, resultBytes );
	m = &sb_modules[ vm->index ];

	pos = rpos = count = 0;
	while ( pos < cmdBytes ) {
		const byte *cmd = cmds + pos;
		sbHeader_t hdr;
		int need;

		if ( cmdBytes - pos < (int)sizeof( hdr ) ) {
			SB_BadCommand( "truncated command", 0, cmdBytes - pos );
		}
		Com_Memcpy( &hdr, cmd, sizeof( hdr ) );
		if ( hdr.size < (int)sizeof( hdr ) || ( hdr.size & 3 ) || hdr.size > cmdBytes - pos ) {
			SB_BadCommand( "bad command size", hdr.op, hdr.size );
		}

		/* check the command and how much room its result needs */
		switch ( hdr.op ) {
		case SB_REGISTER_MODEL:
			SB_CheckSize( &hdr, sizeof( sbRegisterModel_t ) );
			need = sizeof( sbModelResult_t );
			break;
		case SB_JOINT_INDEX:
			SB_CheckSize( &hdr, sizeof( sbJointIndex_t ) );
			need = sizeof( sbResult_t );
			break;
		case SB_ANIM_INFO:
			SB_CheckSize( &hdr, sizeof( sbAnimInfo_t ) );
			need = sizeof( sbAnimResult_t );
			break;
		case SB_POSE: {
			sbPose_t c;
			if ( hdr.size < (int)sizeof( c ) ) {
				SB_BadCommand( "wrong size for this op", hdr.op, hdr.size );
			}
			Com_Memcpy( &c, cmd, sizeof( c ) );
			if ( c.numLayers < 0 || c.numLayers > SB_MAX_LAYERS ) {
				SB_BadCommand( "bad layer count", hdr.op, hdr.size );
			}
			if ( c.numJoints < 0 || c.numJoints > SB_MAX_POSE_JOINTS
				|| hdr.size != (int)sizeof( c ) + c.numJoints * (int)sizeof( int ) ) {
				SB_BadCommand( "bad joint count", hdr.op, hdr.size );
			}
			need = sizeof( sbPoseResult_t ) + c.numJoints * sizeof( sbOrientation_t );
			break;
		}
		default:
			SB_BadCommand( "unknown op", hdr.op, hdr.size );
			need = 0;
			break;
		}
		if ( resultBytes - rpos < need ) {
			break;
		}

		switch ( hdr.op ) {
		case SB_REGISTER_MODEL: {
			sbRegisterModel_t c;
			sbModelResult_t r;
			Com_Memcpy( &c, cmd, sizeof( c ) );
			c.name[ SB_NAME_LEN - 1 ] = 0;
			Com_Memset( &r, 0, sizeof( r ) );
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			r.model = SB_RegisterModel( m, c.name );
			if ( r.model != SB_INVALID_MODEL ) {
				const skelModel_t *model = m->models[ r.model ].model;
				r.numJoints = model->numJoints;
				r.numAnims = model->numAnims;
				r.numFrames = model->numFrames;
			}
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			break;
		}
		case SB_JOINT_INDEX: {
			sbJointIndex_t c;
			sbResult_t r;
			Com_Memcpy( &c, cmd, sizeof( c ) );
			c.name[ SB_NAME_LEN - 1 ] = 0;
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			r.value = Skel_JointIndex( SB_Model( m, c.model, hdr.op ), c.name );
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			break;
		}
		case SB_ANIM_INFO: {
			sbAnimInfo_t c;
			sbAnimResult_t r;
			const skelModel_t *model;
			Com_Memcpy( &c, cmd, sizeof( c ) );
			model = SB_Model( m, c.model, hdr.op );
			if ( c.anim < 0 || c.anim >= model->numAnims ) {
				SB_BadCommand( "animation index out of range", hdr.op, hdr.size );
			}
			Com_Memset( &r, 0, sizeof( r ) );
			r.hdr.op = hdr.op;
			r.hdr.size = need;
			Q_strncpyz( r.name, model->anims[ c.anim ].name, sizeof( r.name ) );
			r.firstFrame = model->anims[ c.anim ].firstFrame;
			r.numFrames = model->anims[ c.anim ].numFrames;
			r.framerate = model->anims[ c.anim ].framerate;
			r.loop = model->anims[ c.anim ].loop;
			Com_Memcpy( results + rpos, &r, sizeof( r ) );
			break;
		}
		case SB_POSE:
			SB_Pose( m, cmd, &hdr, results + rpos );
			break;
		default:
			break;
		}

		pos += hdr.size;
		rpos += need;
		count++;
	}

	return count;
}


void SkelVM_Free( vmIndex_t index ) {
	if ( (unsigned)index < VM_COUNT ) {
		SB_FreeModule( &sb_modules[ index ] );
	}
}
