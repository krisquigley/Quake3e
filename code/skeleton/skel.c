/*
===========================================================================
Skeletons and animation poses (#47); see skel_public.h.

IQM reading follows the format's reference (iqm.h in the IQM SDK, and
code/renderercommon/iqm.h here): little-endian, offsets from the start of the
file. Every field is read byte by byte, so the code has no alignment or
byte-order assumptions.
===========================================================================
*/

#include <math.h>
#include <string.h>

#include "skel_public.h"

#define IQM_MAGIC			"INTERQUAKEMODEL"
#define IQM_VERSION			2
#define IQM_HEADER_SIZE		124		/* magic[16], then 27 unsigned ints */
#define IQM_JOINT_SIZE		48		/* name, parent, translate[3], rotate[4], scale[3] */
#define IQM_POSE_SIZE		88		/* parent, mask, channeloffset[10], channelscale[10] */
#define IQM_ANIM_SIZE		20		/* name, first_frame, num_frames, framerate, flags */
#define IQM_LOOP			1

/* header fields, in file order after the magic */
enum {
	H_VERSION, H_FILESIZE, H_FLAGS, H_NUM_TEXT, H_OFS_TEXT,
	H_NUM_MESHES, H_OFS_MESHES, H_NUM_VERTEXARRAYS, H_NUM_VERTEXES, H_OFS_VERTEXARRAYS,
	H_NUM_TRIANGLES, H_OFS_TRIANGLES, H_OFS_ADJACENCY,
	H_NUM_JOINTS, H_OFS_JOINTS, H_NUM_POSES, H_OFS_POSES, H_NUM_ANIMS, H_OFS_ANIMS,
	H_NUM_FRAMES, H_NUM_FRAMECHANNELS, H_OFS_FRAMES, H_OFS_BOUNDS,
	H_NUM_COMMENT, H_OFS_COMMENT, H_NUM_EXTENSIONS, H_OFS_EXTENSIONS,
	H_COUNT
};


static unsigned int ReadU32( const unsigned char *p ) {
	return (unsigned int)p[0] | ( (unsigned int)p[1] << 8 ) | ( (unsigned int)p[2] << 16 ) | ( (unsigned int)p[3] << 24 );
}

static float ReadF32( const unsigned char *p ) {
	unsigned int u = ReadU32( p );
	float f;
	memcpy( &f, &u, sizeof( f ) );
	return f;
}

static unsigned int ReadU16( const unsigned char *p ) {
	return (unsigned int)p[0] | ( (unsigned int)p[1] << 8 );
}


/* true when count records of size bytes at offset lie inside the file */
static int RangeOK( unsigned int offset, unsigned int count, unsigned int size, unsigned int fileSize ) {
	if ( count == 0 ) {
		return 1;
	}
	if ( offset == 0 ) {
		return 0;
	}
	return (unsigned long long)offset + (unsigned long long)count * size <= fileSize;
}


/*
Copies the text-block string at offset into out, cut to SKEL_NAME_LEN - 1
characters as the renderer's tag names are not; 0 if the string isn't
terminated inside the text block.
*/
static int ReadName( const unsigned char *file, const unsigned int *h, unsigned int offset, char *out ) {
	const unsigned char *text;
	unsigned int i;

	if ( offset >= h[H_NUM_TEXT] ) {
		return 0;
	}
	text = file + h[H_OFS_TEXT] + offset;
	for ( i = 0; offset + i < h[H_NUM_TEXT]; i++ ) {
		if ( i < SKEL_NAME_LEN - 1 ) {
			out[i] = (char)text[i];
		}
		if ( !text[i] ) {
			out[ i < SKEL_NAME_LEN - 1 ? i : SKEL_NAME_LEN - 1 ] = 0;
			return 1;
		}
	}
	return 0;
}


/* as the renderer's QuatNormalize2: a zero quaternion becomes (0 0 0 -1) */
static void QuatNormalize( const float *in, float *out ) {
	float length = in[0] * in[0] + in[1] * in[1] + in[2] * in[2] + in[3] * in[3];

	if ( length != 0.0f ) {
		float ilength = 1.0f / sqrtf( length );
		out[0] = in[0] * ilength;
		out[1] = in[1] * ilength;
		out[2] = in[2] * ilength;
		out[3] = in[3] * ilength;
	} else {
		out[0] = out[1] = out[2] = 0.0f;
		out[3] = -1.0f;
	}
}


static int Fail( char *err, int errSize, const char *msg ) {
	int i;

	if ( err && errSize > 0 ) {
		for ( i = 0; i < errSize - 1 && msg[i]; i++ ) {
			err[i] = msg[i];
		}
		err[i] = 0;
	}
	return 0;
}


static size_t Align8( size_t n ) {
	return ( n + 7 ) & ~(size_t)7;
}


skelModel_t *Skel_LoadIQM( const void *data, int length, void *( *alloc )( size_t bytes ), char *err, int errSize ) {
	const unsigned char *file = (const unsigned char *)data;
	unsigned int h[H_COUNT];
	unsigned int fileSize, numJoints, numFrames, numAnims, channels = 0, i, j;
	size_t size, ofsNames, ofsParents, ofsBase, ofsChannels, ofsFrames, ofsAnims;
	skelModel_t *m;
	unsigned char *block;
	const unsigned char *frameData;

	if ( err && errSize > 0 ) {
		err[0] = 0;
	}
	if ( !file || length < IQM_HEADER_SIZE ) {
		Fail( err, errSize, "too short for an IQM header" );
		return NULL;
	}
	if ( memcmp( file, IQM_MAGIC, sizeof( IQM_MAGIC ) ) ) {
		Fail( err, errSize, "not an IQM file" );
		return NULL;
	}
	for ( i = 0; i < H_COUNT; i++ ) {
		h[i] = ReadU32( file + 16 + 4 * i );
	}
	if ( h[H_VERSION] != IQM_VERSION ) {
		Fail( err, errSize, "not IQM version 2" );
		return NULL;
	}
	if ( h[H_FILESIZE] < IQM_HEADER_SIZE || h[H_FILESIZE] > (unsigned int)length ) {
		Fail( err, errSize, "file size in the header is wrong" );
		return NULL;
	}
	fileSize = h[H_FILESIZE];

	numJoints = h[H_NUM_JOINTS];
	numFrames = h[H_NUM_FRAMES];
	numAnims = h[H_NUM_ANIMS];
	if ( numJoints == 0 ) {
		Fail( err, errSize, "no joints" );
		return NULL;
	}
	if ( numJoints > SKEL_MAX_JOINTS ) {
		Fail( err, errSize, "too many joints" );
		return NULL;
	}
	if ( numFrames > SKEL_MAX_FRAMES || numAnims > SKEL_MAX_ANIMS ) {
		Fail( err, errSize, "too many frames or animations" );
		return NULL;
	}
	if ( !RangeOK( h[H_OFS_TEXT], h[H_NUM_TEXT], 1, fileSize )
		|| !RangeOK( h[H_OFS_JOINTS], numJoints, IQM_JOINT_SIZE, fileSize )
		|| !RangeOK( h[H_OFS_ANIMS], numAnims, IQM_ANIM_SIZE, fileSize ) ) {
		Fail( err, errSize, "joints, animations or text outside the file" );
		return NULL;
	}
	if ( h[H_NUM_POSES] != 0 && h[H_NUM_POSES] != numJoints ) {
		Fail( err, errSize, "poses and joints differ in number" );
		return NULL;
	}
	if ( h[H_NUM_POSES] == 0 ) {
		numFrames = 0;	/* frames need a pose per joint; without, only the base pose */
	}
	if ( numFrames ) {
		if ( !RangeOK( h[H_OFS_POSES], numJoints, IQM_POSE_SIZE, fileSize ) ) {
			Fail( err, errSize, "poses outside the file" );
			return NULL;
		}
		/* the channels the poses' masks read must be the channels each frame has */
		for ( i = 0; i < numJoints; i++ ) {
			unsigned int mask = ReadU32( file + h[H_OFS_POSES] + i * IQM_POSE_SIZE + 4 );
			for ( j = 0; j < 10; j++ ) {
				channels += ( mask >> j ) & 1;
			}
		}
		if ( channels != h[H_NUM_FRAMECHANNELS] ) {
			Fail( err, errSize, "frame channels don't match the poses" );
			return NULL;
		}
		if ( !RangeOK( h[H_OFS_FRAMES], numFrames * channels, 2, fileSize ) ) {
			Fail( err, errSize, "frames outside the file" );
			return NULL;
		}
	}

	/* everything that can still fail, before allocating */
	for ( i = 0; i < numJoints; i++ ) {
		const unsigned char *joint = file + h[H_OFS_JOINTS] + i * IQM_JOINT_SIZE;
		int parent = (int)ReadU32( joint + 4 );
		char name[ SKEL_NAME_LEN ];

		/* parents first, as the format requires: poses are then built in one pass */
		if ( parent < -1 || parent >= (int)i ) {
			Fail( err, errSize, "a joint's parent doesn't come before it" );
			return NULL;
		}
		if ( !ReadName( file, h, ReadU32( joint ), name ) ) {
			Fail( err, errSize, "bad joint name" );
			return NULL;
		}
	}
	for ( i = 0; i < numAnims; i++ ) {
		const unsigned char *anim = file + h[H_OFS_ANIMS] + i * IQM_ANIM_SIZE;
		unsigned int first = ReadU32( anim + 4 ), count = ReadU32( anim + 8 );
		char name[ SKEL_NAME_LEN ];

		if ( !ReadName( file, h, ReadU32( anim ), name ) ) {
			Fail( err, errSize, "bad animation name" );
			return NULL;
		}
		if ( first > numFrames || count > numFrames - first ) {
			Fail( err, errSize, "an animation's frames are outside the frame list" );
			return NULL;
		}
	}

	/* one block: the model, then its arrays */
	ofsNames = Align8( sizeof( skelModel_t ) );
	ofsParents = Align8( ofsNames + (size_t)numJoints * SKEL_NAME_LEN );
	ofsBase = Align8( ofsParents + (size_t)numJoints * sizeof( int ) );
	ofsChannels = Align8( ofsBase + (size_t)numJoints * sizeof( skelTransform_t ) );
	ofsFrames = Align8( ofsChannels + (size_t)numJoints * sizeof( skelChannels_t ) );
	ofsAnims = Align8( ofsFrames + (size_t)numFrames * channels * sizeof( unsigned short ) );
	size = ofsAnims + (size_t)numAnims * sizeof( skelAnim_t );
	block = (unsigned char *)alloc( size );
	if ( !block ) {
		Fail( err, errSize, "out of memory" );
		return NULL;
	}
	memset( block, 0, size );
	m = (skelModel_t *)block;
	m->numJoints = (int)numJoints;
	m->numFrames = (int)numFrames;
	m->numAnims = (int)numAnims;
	m->numChannels = (int)channels;
	m->jointNames = (char (*)[ SKEL_NAME_LEN ])( block + ofsNames );
	m->parents = (int *)( block + ofsParents );
	m->base = (skelTransform_t *)( block + ofsBase );
	m->channels = (skelChannels_t *)( block + ofsChannels );
	m->frameData = (unsigned short *)( block + ofsFrames );
	m->anims = (skelAnim_t *)( block + ofsAnims );

	for ( i = 0; i < numJoints; i++ ) {
		const unsigned char *joint = file + h[H_OFS_JOINTS] + i * IQM_JOINT_SIZE;
		skelTransform_t *t = &m->base[i];
		float rotate[4];

		ReadName( file, h, ReadU32( joint ), m->jointNames[i] );	/* checked above */
		m->parents[i] = (int)ReadU32( joint + 4 );
		for ( j = 0; j < 3; j++ ) {
			t->translate[j] = ReadF32( joint + 8 + 4 * j );
			t->scale[j] = ReadF32( joint + 36 + 4 * j );
		}
		for ( j = 0; j < 4; j++ ) {
			rotate[j] = ReadF32( joint + 20 + 4 * j );
		}
		QuatNormalize( rotate, t->rotate );
	}

	/* frames stay quantised, as in the file; Sample decodes them */
	if ( numFrames ) {
		int first = 0;
		for ( j = 0; j < numJoints; j++ ) {
			const unsigned char *pose = file + h[H_OFS_POSES] + j * IQM_POSE_SIZE;
			skelChannels_t *c = &m->channels[j];
			unsigned int k;

			c->mask = ReadU32( pose + 4 ) & 0x3ff;
			c->first = first;
			for ( k = 0; k < 10; k++ ) {
				c->offset[k] = ReadF32( pose + 8 + 4 * k );
				c->scale[k] = ReadF32( pose + 48 + 4 * k );
				first += ( c->mask >> k ) & 1;
			}
		}
		frameData = file + h[H_OFS_FRAMES];
		for ( i = 0; i < numFrames * channels; i++ ) {
			m->frameData[i] = (unsigned short)ReadU16( frameData + 2 * i );
		}
	}

	for ( i = 0; i < numAnims; i++ ) {
		const unsigned char *anim = file + h[H_OFS_ANIMS] + i * IQM_ANIM_SIZE;
		skelAnim_t *a = &m->anims[i];

		ReadName( file, h, ReadU32( anim ), a->name );	/* checked above */
		a->firstFrame = (int)ReadU32( anim + 4 );
		a->numFrames = (int)ReadU32( anim + 8 );
		a->framerate = ReadF32( anim + 12 );
		a->loop = ( ReadU32( anim + 16 ) & IQM_LOOP ) ? 1 : 0;
	}

	return m;
}


int Skel_JointIndex( const skelModel_t *model, const char *name ) {
	int i;

	if ( !model || !name ) {
		return -1;
	}
	for ( i = 0; i < model->numJoints; i++ ) {
		if ( !strcmp( model->jointNames[i], name ) ) {
			return i;
		}
	}
	return -1;
}


/* one joint of one frame, decoded as the renderer does: offset + value * scale per channel */
static void Decode( const skelModel_t *m, int frame, int joint, skelTransform_t *t ) {
	const skelChannels_t *c = &m->channels[joint];
	const unsigned short *d = m->frameData + (size_t)frame * m->numChannels + c->first;
	float v[10];
	int k;

	for ( k = 0; k < 10; k++ ) {
		v[k] = c->offset[k];
		if ( c->mask & ( 1u << k ) ) {
			v[k] += (float)*d++ * c->scale[k];
		}
	}
	t->translate[0] = v[0]; t->translate[1] = v[1]; t->translate[2] = v[2];
	QuatNormalize( v + 3, t->rotate );
	t->scale[0] = v[7]; t->scale[1] = v[8]; t->scale[2] = v[9];
}


/* a + ( b - a ) * frac for every part; b's rotation flipped to a's side */
static void Lerp( const skelTransform_t *a, const skelTransform_t *b, float frac, skelTransform_t *out ) {
	float back = 1.0f - frac, sign, q[4];
	int i;

	sign = a->rotate[0] * b->rotate[0] + a->rotate[1] * b->rotate[1]
		+ a->rotate[2] * b->rotate[2] + a->rotate[3] * b->rotate[3] < 0.0f ? -1.0f : 1.0f;
	for ( i = 0; i < 3; i++ ) {
		out->translate[i] = a->translate[i] * back + b->translate[i] * frac;
		out->scale[i] = a->scale[i] * back + b->scale[i] * frac;
	}
	for ( i = 0; i < 4; i++ ) {
		q[i] = a->rotate[i] * back + sign * b->rotate[i] * frac;
	}
	QuatNormalize( q, out->rotate );
}


/* the joint-relative pose of one joint in one layer */
static void Sample( const skelModel_t *m, const skelLayer_t *layer, int joint, skelTransform_t *out ) {
	int first, count, loop, f0, f1;
	float frame = layer->frame, frac;

	if ( layer->anim < 0 ) {
		first = 0;
		count = m->numFrames;
		loop = 0;
	} else {
		first = m->anims[ layer->anim ].firstFrame;
		count = m->anims[ layer->anim ].numFrames;
		loop = m->anims[ layer->anim ].loop;
	}
	if ( count <= 0 ) {
		*out = m->base[joint];
		return;
	}
	if ( !( frame - frame == 0.0f ) ) {
		frame = 0.0f;	/* NaN or infinite */
	}

	if ( loop ) {
		/* fmodf is exact, so frame ends in [0, count] for any size; adding
		   count to a tiny negative remainder can round up to count */
		frame = fmodf( frame, (float)count );
		if ( frame < 0.0f ) {
			frame += (float)count;
		}
		f0 = (int)floorf( frame );
		frac = frame - (float)f0;
		if ( f0 >= count ) {	/* rounding at the top end */
			f0 = count - 1;
			frac = 1.0f;
		}
		if ( f0 < 0 ) {
			f0 = 0;
			frac = 0.0f;
		}
		f1 = f0 + 1 < count ? f0 + 1 : 0;
	} else {
		if ( !( frame > 0.0f ) ) {
			frame = 0.0f;
		}
		if ( frame >= (float)( count - 1 ) ) {
			f0 = f1 = count - 1;
			frac = 0.0f;
		} else {
			f0 = (int)floorf( frame );
			frac = frame - (float)f0;
			f1 = f0 + 1;
		}
	}

	if ( frac == 0.0f || f0 == f1 ) {
		Decode( m, first + f0, joint, out );
	} else {
		skelTransform_t a, b;
		Decode( m, first + f0, joint, &a );
		Decode( m, first + f1, joint, &b );
		Lerp( &a, &b, frac, out );
	}
}


int Skel_Pose( const skelModel_t *model, const skelLayer_t *layers, int numLayers, skelTransform_t *out ) {
	unsigned char covered[ SKEL_MAX_JOINTS ];
	int i, j;

	if ( !model || numLayers < 0 || ( numLayers > 0 && !layers ) ) {
		return 0;
	}
	for ( i = 0; i < numLayers; i++ ) {
		if ( layers[i].anim < -1 || layers[i].anim >= model->numAnims
			|| layers[i].rootJoint < -1 || layers[i].rootJoint >= model->numJoints ) {
			return 0;
		}
	}

	if ( numLayers == 0 || model->numFrames == 0 ) {
		memcpy( out, model->base, (size_t)model->numJoints * sizeof( skelTransform_t ) );
		return 1;
	}

	for ( i = 0; i < numLayers; i++ ) {
		const skelLayer_t *layer = &layers[i];
		float weight = layer->weight;

		if ( i == 0 ) {
			weight = 1.0f;
		} else if ( !( weight > 0.0f ) ) {
			continue;	/* 0, negative or NaN */
		} else if ( weight > 1.0f ) {
			weight = 1.0f;
		}

		for ( j = 0; j < model->numJoints; j++ ) {
			skelTransform_t t;

			if ( layer->rootJoint < 0 || j == layer->rootJoint ) {
				covered[j] = 1;
			} else {
				int parent = model->parents[j];
				covered[j] = parent >= 0 && covered[parent];
			}
			if ( i == 0 ) {
				/* the first layer sets every joint; outside its subtree, the base pose */
				if ( covered[j] ) {
					Sample( model, layer, j, &out[j] );
				} else {
					out[j] = model->base[j];
				}
				continue;
			}
			if ( !covered[j] ) {
				continue;
			}
			Sample( model, layer, j, &t );
			if ( weight >= 1.0f ) {
				out[j] = t;
			} else {
				Lerp( &out[j], &t, weight, &out[j] );
			}
		}
	}
	return 1;
}


/* as the renderer's JointToMatrix */
static void JointToMatrix( const skelTransform_t *t, float *mat ) {
	const float *rot = t->rotate, *scale = t->scale, *trans = t->translate;
	float xx = 2.0f * rot[0] * rot[0];
	float yy = 2.0f * rot[1] * rot[1];
	float zz = 2.0f * rot[2] * rot[2];
	float xy = 2.0f * rot[0] * rot[1];
	float xz = 2.0f * rot[0] * rot[2];
	float yz = 2.0f * rot[1] * rot[2];
	float wx = 2.0f * rot[3] * rot[0];
	float wy = 2.0f * rot[3] * rot[1];
	float wz = 2.0f * rot[3] * rot[2];

	mat[ 0] = scale[0] * ( 1.0f - ( yy + zz ) );
	mat[ 1] = scale[0] * ( xy - wz );
	mat[ 2] = scale[0] * ( xz + wy );
	mat[ 3] = trans[0];
	mat[ 4] = scale[1] * ( xy + wz );
	mat[ 5] = scale[1] * ( 1.0f - ( xx + zz ) );
	mat[ 6] = scale[1] * ( yz - wx );
	mat[ 7] = trans[1];
	mat[ 8] = scale[2] * ( xz - wy );
	mat[ 9] = scale[2] * ( yz + wx );
	mat[10] = scale[2] * ( 1.0f - ( xx + yy ) );
	mat[11] = trans[2];
}


/* as the renderer's Matrix34Multiply */
static void Matrix34Multiply( const float *a, const float *b, float *out ) {
	out[ 0] = a[0] * b[0] + a[1] * b[4] + a[ 2] * b[ 8];
	out[ 1] = a[0] * b[1] + a[1] * b[5] + a[ 2] * b[ 9];
	out[ 2] = a[0] * b[2] + a[1] * b[6] + a[ 2] * b[10];
	out[ 3] = a[0] * b[3] + a[1] * b[7] + a[ 2] * b[11] + a[ 3];
	out[ 4] = a[4] * b[0] + a[5] * b[4] + a[ 6] * b[ 8];
	out[ 5] = a[4] * b[1] + a[5] * b[5] + a[ 6] * b[ 9];
	out[ 6] = a[4] * b[2] + a[5] * b[6] + a[ 6] * b[10];
	out[ 7] = a[4] * b[3] + a[5] * b[7] + a[ 6] * b[11] + a[ 7];
	out[ 8] = a[8] * b[0] + a[9] * b[4] + a[10] * b[ 8];
	out[ 9] = a[8] * b[1] + a[9] * b[5] + a[10] * b[ 9];
	out[10] = a[8] * b[2] + a[9] * b[6] + a[10] * b[10];
	out[11] = a[8] * b[3] + a[9] * b[7] + a[10] * b[11] + a[11];
}


void Skel_ModelSpace( const skelModel_t *model, const skelTransform_t *pose, float ( *mats )[12] ) {
	int i;

	for ( i = 0; i < model->numJoints; i++ ) {
		float local[12];

		JointToMatrix( &pose[i], local );
		if ( model->parents[i] >= 0 ) {
			Matrix34Multiply( mats[ model->parents[i] ], local, mats[i] );
		} else {
			memcpy( mats[i], local, sizeof( local ) );
		}
	}
}
