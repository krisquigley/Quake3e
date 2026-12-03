/*
===========================================================================
Jolt Physics behind the C interface in phys_public.h.

One PhysicsSystem per world, stepped on the calling thread with
JobSystemSingleThreaded so results depend only on the order of calls.
Collision filtering uses Jolt's group/mask object layers (16 + 16 bits).
===========================================================================
*/

#include <Jolt/Jolt.h>

#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/StateRecorder.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/ObjectLayerPairFilterMask.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceMask.h>
#include <Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterMask.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Collision/PhysicsMaterial.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyLock.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "phys_public.h"

using namespace JPH;

#ifndef JPH_CROSS_PLATFORM_DETERMINISTIC
#error "Jolt must be built with CROSS_PLATFORM_DETERMINISTIC (see code/physics/CMakeLists.txt)"
#endif

static_assert( JPH_OBJECT_LAYER_BITS == 32, "phys_jolt.cpp expects 16 group + 16 mask bits" );

namespace {

physPrintFunc_t	phys_print;
bool			phys_initialised;

void PhysPrintf( const char *fmt, ... )
{
	char buf[1024];
	va_list ap;

	va_start( ap, fmt );
	vsnprintf( buf, sizeof( buf ), fmt, ap );
	va_end( ap );

	if ( phys_print )
		phys_print( buf );
}

void JoltTrace( const char *fmt, ... )
{
	char buf[1024];
	va_list ap;

	va_start( ap, fmt );
	vsnprintf( buf, sizeof( buf ), fmt, ap );
	va_end( ap );

	PhysPrintf( "Jolt: %s\n", buf );
}

#ifdef JPH_ENABLE_ASSERTS
bool JoltAssertFailed( const char *expr, const char *msg, const char *file, uint line )
{
	PhysPrintf( "Jolt assert: %s:%u: (%s) %s\n", file, line, expr, msg ? msg : "" );
	return true; // break into the debugger
}
#endif

// broadphase: the static world in one tree, everything that moves in another
const BroadPhaseLayer	BP_STATIC( 0 );
const BroadPhaseLayer	BP_MOVING( 1 );

// a StateRecorder that writes into, or reads from, a byte array
class ByteRecorder final : public StateRecorder
{
public:
	Array<uint8>	data;
	const uint8		*readData = nullptr;
	size_t			readSize = 0;
	size_t			readPos = 0;
	bool			failed = false;

	void			BeginWrite()		{ data.clear(); failed = false; }
	void			BeginRead( const void *buf, size_t size )
	{
		readData = static_cast<const uint8 *>( buf );
		readSize = size;
		readPos = 0;
		failed = false;
	}

	virtual void	WriteBytes( const void *inData, size_t inNumBytes ) override
	{
		const uint8 *p = static_cast<const uint8 *>( inData );
		data.insert( data.end(), p, p + inNumBytes );
	}

	virtual void	ReadBytes( void *outData, size_t inNumBytes ) override
	{
		if ( failed || inNumBytes > readSize - readPos ) {
			failed = true;
			memset( outData, 0, inNumBytes );
			return;
		}
		memcpy( outData, readData + readPos, inNumBytes );
		readPos += inNumBytes;
	}

	virtual bool	IsEOF() const override		{ return readPos >= readSize; }
	virtual bool	IsFailed() const override	{ return failed; }
};

class ContactRecorder final : public ContactListener
{
public:
	Array<physContact_t>	contacts;
	int						maxContacts = 256;
	float					toUnits = 32.0f;

	void Record( const Body &b1, const Body &b2, const ContactManifold &m, int isNew )
	{
		if ( (int)contacts.size() >= maxContacts )
			return;

		physContact_t c;
		const RVec3 p = m.GetWorldSpaceContactPointOn1( 0 );
		const Vec3 n = m.mWorldSpaceNormal;

		c.body1 = b1.GetID().GetIndexAndSequenceNumber();
		c.body2 = b2.GetID().GetIndexAndSequenceNumber();
		c.point[0] = (float)p.GetX() * toUnits;
		c.point[1] = (float)p.GetY() * toUnits;
		c.point[2] = (float)p.GetZ() * toUnits;
		c.normal[0] = n.GetX();
		c.normal[1] = n.GetY();
		c.normal[2] = n.GetZ();
		c.depth = m.mPenetrationDepth * toUnits;
		c.isNew = isNew;
		contacts.push_back( c );
	}

	virtual void OnContactAdded( const Body &b1, const Body &b2, const ContactManifold &m, ContactSettings & ) override
	{
		Record( b1, b2, m, 1 );
	}

	virtual void OnContactPersisted( const Body &b1, const Body &b2, const ContactManifold &m, ContactSettings & ) override
	{
		Record( b1, b2, m, 0 );
	}
};

/*
A hull's own surface material (Phys_AddCompoundMaterials). These are the
only materials the module puts on shapes, so any material other than
PhysicsMaterial::sDefault is one of them. Jolt keeps materials with the
shapes, not in saved states: they are fixed when the body is added.
*/
class SurfaceMaterial final : public PhysicsMaterial
{
public:
	SurfaceMaterial( float f, float r ) : friction( f ), restitution( r ) { }

	float		friction;
	float		restitution;
};

static inline const SurfaceMaterial *HullMaterial( const Body &body, const SubShapeID &id )
{
	const PhysicsMaterial *m = body.GetShape()->GetMaterial( id );
	return m != PhysicsMaterial::sDefault ? static_cast<const SurfaceMaterial *>( m ) : nullptr;
}

/*
Jolt's default combine (ContactConstraintManager: the geometric mean of the
two frictions, the larger restitution), with a hull's material in place of
its body's values. Pure functions of the two sides, so contacts combine the
same on every machine and after any rollback; without materials they give
exactly Jolt's default.
*/
static float CombineFriction( const Body &b1, const SubShapeID &s1, const Body &b2, const SubShapeID &s2 )
{
	const SurfaceMaterial *m1 = HullMaterial( b1, s1 ), *m2 = HullMaterial( b2, s2 );
	return Sqrt( ( m1 ? m1->friction : b1.GetFriction() ) * ( m2 ? m2->friction : b2.GetFriction() ) );
}

static float CombineRestitution( const Body &b1, const SubShapeID &s1, const Body &b2, const SubShapeID &s2 )
{
	const SurfaceMaterial *m1 = HullMaterial( b1, s1 ), *m2 = HullMaterial( b2, s2 );
	return max( m1 ? m1->restitution : b1.GetRestitution(), m2 ? m2->restitution : b2.GetRestitution() );
}

class MaskLayerFilter final : public ObjectLayerFilter
{
public:
	explicit MaskLayerFilter( uint32 mask ) : mMask( mask ) { }

	virtual bool ShouldCollide( ObjectLayer layer ) const override
	{
		return ( ObjectLayerPairFilterMask::sGetGroup( layer ) & mMask ) != 0;
	}

private:
	uint32 mMask;
};

} // namespace

struct physWorld_s
{
	float								toMeters;
	float								toUnits;

	BroadPhaseLayerInterfaceMask		bpLayers { 2 };
	ObjectVsBroadPhaseLayerFilterMask	objVsBp { bpLayers };
	ObjectLayerPairFilterMask			objPair;

	TempAllocatorImpl					tempAllocator { 8 * 1024 * 1024 };
	JobSystemSingleThreaded				jobSystem { cMaxPhysicsJobs };
	PhysicsSystem						system;
	ContactRecorder						contactRecorder;

	mutable ByteRecorder				recorder;
	int									numBodies = 0;
	bool								needOptimize = false;
	uint64								layoutKey = 0;		// Phys_AddLayoutKey; 0 for none
};

static inline Vec3 ToMeters( const physWorld_t *w, const float v[3] )
{
	return Vec3( v[0] * w->toMeters, v[1] * w->toMeters, v[2] * w->toMeters );
}

static inline void ToUnits( const physWorld_t *w, Vec3Arg v, float out[3] )
{
	out[0] = v.GetX() * w->toUnits;
	out[1] = v.GetY() * w->toUnits;
	out[2] = v.GetZ() * w->toUnits;
}

static inline Quat ToQuat( const float q[4] )
{
	if ( !q || ( q[0] == 0.0f && q[1] == 0.0f && q[2] == 0.0f && q[3] == 0.0f ) )
		return Quat::sIdentity();
	return Quat( q[0], q[1], q[2], q[3] ).Normalized();
}

static inline BodyID ToBodyID( physBody_t body )
{
	return BodyID( body );
}

extern "C" {

void Phys_Init( physPrintFunc_t print )
{
	phys_print = print;
	if ( phys_initialised )
		return;

	RegisterDefaultAllocator();
	Trace = JoltTrace;
	JPH_IF_ENABLE_ASSERTS( AssertFailed = JoltAssertFailed; )

	Factory::sInstance = new Factory();
	RegisterTypes();
	phys_initialised = true;
}

void Phys_Shutdown( void )
{
	if ( !phys_initialised )
		return;

	UnregisterTypes();
	delete Factory::sInstance;
	Factory::sInstance = nullptr;
	phys_initialised = false;
}

const char *Phys_Version( void )
{
	static char version[64];
	snprintf( version, sizeof( version ), "Jolt %d.%d.%d (deterministic)",
		JPH_VERSION_MAJOR, JPH_VERSION_MINOR, JPH_VERSION_PATCH );
	return version;
}

physWorld_t *Phys_CreateWorld( const physWorldDesc_t *desc )
{
	physWorldDesc_t d;

	if ( !phys_initialised )
		Phys_Init( nullptr );

	if ( desc )
		d = *desc;
	else
		memset( &d, 0, sizeof( d ) );

	if ( d.maxBodies <= 0 )
		d.maxBodies = 1024;
	if ( d.maxContacts <= 0 )
		d.maxContacts = 256;
	if ( d.unitsPerMeter <= 0.0f )
		d.unitsPerMeter = 32.0f;
	if ( d.gravity[0] == 0.0f && d.gravity[1] == 0.0f && d.gravity[2] == 0.0f )
		d.gravity[2] = -800.0f;

	physWorld_t *w = new physWorld_t;
	w->toUnits = d.unitsPerMeter;
	w->toMeters = 1.0f / d.unitsPerMeter;

	w->bpLayers.ConfigureLayer( BP_STATIC, PHYS_GROUP_WORLD, 0 );
	w->bpLayers.ConfigureLayer( BP_MOVING, PHYS_MASK_ALL & ~PHYS_GROUP_WORLD, 0 );

	w->system.Init( (uint)d.maxBodies, 0, 65536, 10240, w->bpLayers, w->objVsBp, w->objPair );
	w->system.SetGravity( ToMeters( w, d.gravity ) );

	w->contactRecorder.maxContacts = d.maxContacts;
	w->contactRecorder.toUnits = w->toUnits;
	w->contactRecorder.contacts.reserve( (size_t)d.maxContacts );
	w->system.SetContactListener( &w->contactRecorder );
	w->system.SetCombineFriction( CombineFriction );
	w->system.SetCombineRestitution( CombineRestitution );

	return w;
}

void Phys_DestroyWorld( physWorld_t *world )
{
	if ( !world )
		return;

	BodyInterface &bi = world->system.GetBodyInterfaceNoLock();
	BodyIDVector ids;
	world->system.GetBodies( ids );
	for ( const BodyID &id : ids ) {
		bi.RemoveBody( id );
		bi.DestroyBody( id );
	}
	delete world;
}

static ShapeRefC CreateShape( const physWorld_t *w, const physBodyDesc_t *desc )
{
	const float s = w->toMeters;
	ShapeSettings::ShapeResult result;

	switch ( desc->shape ) {
	case PHYS_SHAPE_SPHERE:
		if ( desc->radius <= 0.0f )
			return nullptr;
		result = SphereShapeSettings( desc->radius * s ).Create();
		break;

	case PHYS_SHAPE_BOX: {
		const Vec3 half( desc->halfExtents[0] * s, desc->halfExtents[1] * s, desc->halfExtents[2] * s );
		if ( half.ReduceMin() <= 0.0f )
			return nullptr;
		const float convexRadius = std::min( cDefaultConvexRadius, 0.5f * half.ReduceMin() );
		result = BoxShapeSettings( half, convexRadius ).Create();
		break;
	}

	case PHYS_SHAPE_CAPSULE: {
		if ( desc->radius <= 0.0f || desc->halfHeight <= 0.0f )
			return nullptr;
		// Jolt's capsules run along Y; turn them to run along Z
		const Ref<CapsuleShapeSettings> capsule = new CapsuleShapeSettings( desc->halfHeight * s, desc->radius * s );
		result = RotatedTranslatedShapeSettings( Vec3::sZero(), Quat::sRotation( Vec3::sAxisX(), 0.5f * JPH_PI ), capsule ).Create();
		break;
	}

	case PHYS_SHAPE_CONVEX_HULL: {
		if ( !desc->points || desc->numPoints < 4 )
			return nullptr;
		Array<Vec3> points;
		points.reserve( (size_t)desc->numPoints );
		for ( int i = 0; i < desc->numPoints; i++ )
			points.push_back( ToMeters( w, desc->points + i * 3 ) );
		result = ConvexHullShapeSettings( points ).Create();
		break;
	}

	default:
		return nullptr;
	}

	if ( result.HasError() ) {
		PhysPrintf( "Phys_AddBody: %s\n", result.GetError().c_str() );
		return nullptr;
	}
	return result.Get();
}

static bool ValidIndex( const physWorld_t *world, int index )
{
	if ( index >= 0 && ( index >= (int)world->system.GetMaxBodies() || index > (int)BodyID::cMaxBodyIndex ) ) {
		PhysPrintf( "Phys_AddBodyAt: index %d out of range\n", index );
		return false;
	}
	return true;
}

static physBody_t AddBodyWithShape( physWorld_t *world, const physBodyDesc_t *desc, int index, const ShapeRefC &shape );

static physBody_t AddBody( physWorld_t *world, const physBodyDesc_t *desc, int index )
{
	if ( !world || !desc || !ValidIndex( world, index ) )
		return PHYS_INVALID_BODY;

	ShapeRefC shape = CreateShape( world, desc );
	if ( !shape )
		return PHYS_INVALID_BODY;

	return AddBodyWithShape( world, desc, index, shape );
}

static physBody_t AddBodyWithShape( physWorld_t *world, const physBodyDesc_t *desc, int index, const ShapeRefC &shape )
{
	EMotionType motion;
	uint32 group = desc->group ? desc->group : PHYS_GROUP_DEFAULT;
	const uint32 mask = desc->mask ? desc->mask : PHYS_MASK_ALL;

	switch ( desc->motion ) {
	case PHYS_MOTION_STATIC:
		motion = EMotionType::Static;
		group = ( group | PHYS_GROUP_WORLD ) & PHYS_MASK_ALL;
		break;
	case PHYS_MOTION_KINEMATIC:
		motion = EMotionType::Kinematic;
		break;
	default:
		motion = EMotionType::Dynamic;
		break;
	}
	if ( motion != EMotionType::Static ) {
		group &= PHYS_MASK_ALL & ~PHYS_GROUP_WORLD;
		if ( !group )
			group = PHYS_GROUP_DEFAULT;
	}

	BodyCreationSettings settings( shape, RVec3( ToMeters( world, desc->origin ) ), ToQuat( desc->quat ),
		motion, ObjectLayerPairFilterMask::sGetObjectLayer( group, mask ) );

	settings.mLinearVelocity = ToMeters( world, desc->linearVelocity );
	settings.mAngularVelocity = Vec3( desc->angularVelocity[0], desc->angularVelocity[1], desc->angularVelocity[2] );
	settings.mFriction = desc->friction > 0.0f ? desc->friction : 0.2f;
	settings.mRestitution = desc->restitution;
	settings.mLinearDamping = desc->linearDamping > 0.0f ? desc->linearDamping : 0.05f;
	settings.mAngularDamping = desc->angularDamping > 0.0f ? desc->angularDamping : 0.05f;
	settings.mGravityFactor = desc->gravityFactor > 0.0f ? desc->gravityFactor : 1.0f;
	settings.mAllowSleeping = desc->allowSleeping != 0;
	settings.mIsSensor = desc->isSensor != 0;
	settings.mUserData = desc->userData;
	// kinematic bodies (swords) report contacts with each other and the world
	if ( motion == EMotionType::Kinematic )
		settings.mCollideKinematicVsNonDynamic = true;

	if ( desc->mass > 0.0f && motion == EMotionType::Dynamic ) {
		settings.mOverrideMassProperties = EOverrideMassProperties::CalculateInertia;
		settings.mMassPropertiesOverride.mMass = desc->mass;
	}

	BodyInterface &bi = world->system.GetBodyInterfaceNoLock();
	const EActivation activation = motion == EMotionType::Static ? EActivation::DontActivate : EActivation::Activate;
	BodyID id;

	if ( index >= 0 ) {
		// a fixed handle: index with sequence number 0
		const Body *body = bi.CreateBodyWithID( BodyID( (uint32)index, 0 ), settings );
		if ( !body ) {
			PhysPrintf( "Phys_AddBodyAt: index %d is in use\n", index );
			return PHYS_INVALID_BODY;
		}
		id = body->GetID();
		bi.AddBody( id, activation );
	} else {
		id = bi.CreateAndAddBody( settings, activation );
		if ( id.IsInvalid() ) {
			PhysPrintf( "Phys_AddBody: out of bodies\n" );
			return PHYS_INVALID_BODY;
		}
	}

	world->numBodies++;
	if ( motion == EMotionType::Static )
		world->needOptimize = true;

	return id.GetIndexAndSequenceNumber();
}

physBody_t Phys_AddBody( physWorld_t *world, const physBodyDesc_t *desc )
{
	return AddBody( world, desc, -1 );
}

physBody_t Phys_AddCompound( physWorld_t *world, const physBodyDesc_t *desc, int index,
	const float *points, const int *hullCounts, int numHulls, int *numSkipped )
{
	return Phys_AddCompoundMaterials( world, desc, index, points, hullCounts, numHulls, nullptr, 0, nullptr, numSkipped );
}

physBody_t Phys_AddCompoundMaterials( physWorld_t *world, const physBodyDesc_t *desc, int index,
	const float *points, const int *hullCounts, int numHulls,
	const physMaterial_t *materials, int numMaterials, const int *hullMaterials, int *numSkipped )
{
	int skipped = 0, used = 0, offset = 0;

	if ( numSkipped )
		*numSkipped = 0;
	if ( !world || !desc || !points || !hullCounts || numHulls <= 0 || !ValidIndex( world, index ) )
		return PHYS_INVALID_BODY;
	if ( numMaterials < 0 || ( numMaterials && !materials ) )
		return PHYS_INVALID_BODY;

	// one Jolt material per table entry, shared by the hulls that use it
	Array<RefConst<PhysicsMaterial>> joltMaterials;
	for ( int i = 0; i < numMaterials; i++ ) {
		const float f = materials[i].friction, r = materials[i].restitution;
		// NaN and negatives 0; friction at most 1000 (an infinite one would make NaN)
		joltMaterials.push_back( new SurfaceMaterial( f > 0.0f ? ( f < 1000.0f ? f : 1000.0f ) : 0.0f,
			r > 0.0f ? ( r < 1.0f ? r : 1.0f ) : 0.0f ) );
	}

	// each hull on its own first, so one degenerate brush can't sink the rest
	StaticCompoundShapeSettings compound;
	Array<Vec3> hull;
	for ( int i = 0; i < numHulls; i++ ) {
		const int n = hullCounts[i];
		if ( n < 0 )
			return PHYS_INVALID_BODY;
		hull.clear();
		for ( int j = 0; j < n; j++ )
			hull.push_back( ToMeters( world, points + ( offset + j ) * 3 ) );
		offset += n;

		if ( n < 4 ) {
			skipped++;
			continue;
		}
		// no convex radius: level geometry keeps its exact corners and edges,
		// so neighbouring brushes meet flush instead of with rounded seams
		ConvexHullShapeSettings hullSettings( hull, 0.0f );
		if ( hullMaterials && hullMaterials[i] >= 0 && hullMaterials[i] < numMaterials )
			hullSettings.mMaterial = joltMaterials[ hullMaterials[i] ];
		ShapeSettings::ShapeResult r = hullSettings.Create();
		// Jolt accepts a flat hull; level geometry with no volume is left out
		if ( r.HasError() || r.Get()->GetVolume() < 1.0e-8f ) {
			skipped++;
			continue;
		}
		compound.AddShape( Vec3::sZero(), Quat::sIdentity(), r.Get() );
		used++;
	}

	if ( numSkipped )
		*numSkipped = skipped;
	if ( !used )
		return PHYS_INVALID_BODY;

	ShapeSettings::ShapeResult result = compound.Create();
	if ( result.HasError() ) {
		PhysPrintf( "Phys_AddCompoundMaterials: %s\n", result.GetError().c_str() );
		return PHYS_INVALID_BODY;
	}

	physBodyDesc_t d = *desc;
	d.mass = 0.0f;	// level geometry: static or kinematic, never dynamic
	if ( d.motion == PHYS_MOTION_DYNAMIC )
		d.motion = PHYS_MOTION_KINEMATIC;
	return AddBodyWithShape( world, &d, index, result.Get() );
}

physBody_t Phys_AddBodyAt( physWorld_t *world, const physBodyDesc_t *desc, int index )
{
	if ( index < 0 )
		return PHYS_INVALID_BODY;
	return AddBody( world, desc, index );
}

static bool ValidBody( const physWorld_t *world, physBody_t body )
{
	if ( !world || body == PHYS_INVALID_BODY )
		return false;
	const BodyID id = ToBodyID( body );
	return world->system.GetBodyLockInterfaceNoLock().TryGetBody( id ) != nullptr;
}

void Phys_RemoveBody( physWorld_t *world, physBody_t body )
{
	if ( !ValidBody( world, body ) )
		return;

	BodyInterface &bi = world->system.GetBodyInterfaceNoLock();
	bi.RemoveBody( ToBodyID( body ) );
	bi.DestroyBody( ToBodyID( body ) );
	world->numBodies--;
}

int Phys_NumBodies( const physWorld_t *world )
{
	return world ? world->numBodies : 0;
}

void Phys_SetBodyTransform( physWorld_t *world, physBody_t body, const float origin[3], const float quat[4] )
{
	if ( !origin || !ValidBody( world, body ) )
		return;

	world->system.GetBodyInterfaceNoLock().SetPositionAndRotation( ToBodyID( body ),
		RVec3( ToMeters( world, origin ) ), ToQuat( quat ), EActivation::Activate );
}

void Phys_SetBodyVelocity( physWorld_t *world, physBody_t body, const float linear[3], const float angular[3] )
{
	static const float zero[3] = { 0.0f, 0.0f, 0.0f };

	if ( !ValidBody( world, body ) )
		return;
	if ( !linear )
		linear = zero;
	if ( !angular )
		angular = zero;

	world->system.GetBodyInterfaceNoLock().SetLinearAndAngularVelocity( ToBodyID( body ),
		ToMeters( world, linear ), Vec3( angular[0], angular[1], angular[2] ) );
}

void Phys_AddImpulse( physWorld_t *world, physBody_t body, const float impulse[3], const float point[3] )
{
	if ( !impulse || !ValidBody( world, body ) )
		return;

	// impulse is kg * units / s
	BodyInterface &bi = world->system.GetBodyInterfaceNoLock();
	if ( point )
		bi.AddImpulse( ToBodyID( body ), ToMeters( world, impulse ), RVec3( ToMeters( world, point ) ) );
	else
		bi.AddImpulse( ToBodyID( body ), ToMeters( world, impulse ) );
}

void Phys_MoveKinematic( physWorld_t *world, physBody_t body, const float origin[3], const float quat[4], float deltaTime )
{
	if ( !origin || !ValidBody( world, body ) || deltaTime <= 0.0f )
		return;
	// Jolt has no motion properties for a static body and would crash
	if ( world->system.GetBodyInterfaceNoLock().GetMotionType( ToBodyID( body ) ) == EMotionType::Static )
		return;

	world->system.GetBodyInterfaceNoLock().MoveKinematic( ToBodyID( body ),
		RVec3( ToMeters( world, origin ) ), ToQuat( quat ), deltaTime );
}

int Phys_GetBodyState( const physWorld_t *world, physBody_t body, physBodyState_t *out )
{
	if ( !out || !ValidBody( world, body ) )
		return 0;

	const Body *b = world->system.GetBodyLockInterfaceNoLock().TryGetBody( ToBodyID( body ) );
	const Quat q = b->GetRotation();

	ToUnits( world, Vec3( b->GetPosition() ), out->origin );
	out->quat[0] = q.GetX();
	out->quat[1] = q.GetY();
	out->quat[2] = q.GetZ();
	out->quat[3] = q.GetW();
	ToUnits( world, b->GetLinearVelocity(), out->linearVelocity );
	const Vec3 av = b->GetAngularVelocity();
	out->angularVelocity[0] = av.GetX();
	out->angularVelocity[1] = av.GetY();
	out->angularVelocity[2] = av.GetZ();
	out->active = b->IsActive() ? 1 : 0;
	out->userData = (unsigned int)b->GetUserData();
	return 1;
}

int Phys_Step( physWorld_t *world, float deltaTime, int collisionSteps )
{
	if ( !world || deltaTime <= 0.0f )
		return 0;

	if ( world->needOptimize ) {
		world->system.OptimizeBroadPhase();
		world->needOptimize = false;
	}

	world->contactRecorder.contacts.clear();

	const EPhysicsUpdateError err = world->system.Update( deltaTime, collisionSteps > 0 ? collisionSteps : 1,
		&world->tempAllocator, &world->jobSystem );

	// a fixed order, whatever order the solver reported them in
	Array<physContact_t> &c = world->contactRecorder.contacts;
	std::stable_sort( c.begin(), c.end(), []( const physContact_t &a, const physContact_t &b ) {
		if ( a.body1 != b.body1 )
			return a.body1 < b.body1;
		return a.body2 < b.body2;
	} );

	if ( err != EPhysicsUpdateError::None ) {
		PhysPrintf( "Phys_Step: error 0x%x\n", (unsigned)err );
		return 0;
	}
	return 1;
}

int Phys_NumContacts( const physWorld_t *world )
{
	return world ? (int)world->contactRecorder.contacts.size() : 0;
}

int Phys_GetContacts( const physWorld_t *world, physContact_t *out, int maxContacts )
{
	if ( !world || !out || maxContacts <= 0 )
		return 0;

	const Array<physContact_t> &c = world->contactRecorder.contacts;
	const int n = std::min( maxContacts, (int)c.size() );
	if ( n > 0 )
		memcpy( out, c.data(), sizeof( physContact_t ) * (size_t)n );
	return n;
}

int Phys_CastRay( const physWorld_t *world, const float start[3], const float end[3], unsigned int mask, physRayResult_t *out )
{
	if ( !world || !out || !start || !end )
		return 0;

	const Vec3 from = ToMeters( world, start );
	const Vec3 to = ToMeters( world, end );
	const RRayCast ray( RVec3( from ), to - from );
	RayCastResult hit;
	const MaskLayerFilter layerFilter( mask ? mask : PHYS_MASK_ALL );

	out->body = PHYS_INVALID_BODY;
	out->fraction = 1.0f;
	out->endpos[0] = end[0];
	out->endpos[1] = end[1];
	out->endpos[2] = end[2];
	out->normal[0] = out->normal[1] = out->normal[2] = 0.0f;

	if ( !world->system.GetNarrowPhaseQuery().CastRay( ray, hit, {}, layerFilter ) )
		return 0;

	const RVec3 point = ray.GetPointOnRay( hit.mFraction );
	out->body = hit.mBodyID.GetIndexAndSequenceNumber();
	out->fraction = hit.mFraction;
	ToUnits( world, Vec3( point ), out->endpos );

	const Body *b = world->system.GetBodyLockInterfaceNoLock().TryGetBody( hit.mBodyID );
	if ( b ) {
		const Vec3 n = b->GetWorldSpaceSurfaceNormal( hit.mSubShapeID2, point );
		out->normal[0] = n.GetX();
		out->normal[1] = n.GetY();
		out->normal[2] = n.GetZ();
	}
	return 1;
}

/*
A saved state is a header followed by Jolt's own state stream. Jolt applies
a stream as it reads it, so a bad buffer would be half-restored before it was
found out: the header lets Phys_RestoreState refuse a truncated or corrupt
buffer, or one from a world with different bodies, before touching the world.
*/
struct stateHeader_t
{
	uint32	magic;
	uint32	version;
	uint32	payloadSize;
	uint32	numBodies;
	uint64	layoutHash;		// body IDs and motion types, in ID order, and the layout key
	uint64	payloadHash;
};

static const uint32 STATE_MAGIC = 0x59485051;	// "QPHY"
static const uint32 STATE_VERSION = 1;
static const uint64 FNV_OFFSET = 14695981039346656037ull;

static inline uint64 Fnv1a( uint64 hash, const void *data, size_t size )
{
	const uint8 *p = static_cast<const uint8 *>( data );
	for ( size_t i = 0; i < size; i++ ) {
		hash ^= p[i];
		hash *= 1099511628211ull;
	}
	return hash;
}

// integers in little-endian byte order, so a hash is the same on any host
static inline uint64 FnvU32( uint64 hash, uint32 v )
{
	const uint8 b[4] = { (uint8)v, (uint8)( v >> 8 ), (uint8)( v >> 16 ), (uint8)( v >> 24 ) };
	return Fnv1a( hash, b, sizeof( b ) );
}

static inline uint64 FnvU64( uint64 hash, uint64 v )
{
	return FnvU32( FnvU32( hash, (uint32)v ), (uint32)( v >> 32 ) );
}

static inline uint32 FloatBits( float f )
{
	uint32 u;
	memcpy( &u, &f, sizeof( u ) );
	return u;
}

static uint64 LayoutHash( const physWorld_t *world )
{
	BodyIDVector ids;
	uint64 hash = FNV_OFFSET;

	world->system.GetBodies( ids );
	std::sort( ids.begin(), ids.end() );
	for ( const BodyID &id : ids ) {
		const Body *b = world->system.GetBodyLockInterfaceNoLock().TryGetBody( id );
		const uint32 key[2] = { id.GetIndexAndSequenceNumber(), b ? (uint32)b->GetMotionType() : 0xffu };
		hash = Fnv1a( hash, key, sizeof( key ) );
	}
	return world->layoutKey ? FnvU64( hash, world->layoutKey ) : hash;
}

static void SaveToRecorder( const physWorld_t *world )
{
	world->recorder.BeginWrite();
	world->system.SaveState( world->recorder, EStateRecorderState::All );
}

int Phys_SaveState( const physWorld_t *world, void *buf, int bufSize )
{
	stateHeader_t header;

	if ( !world )
		return 0;

	SaveToRecorder( world );

	const Array<uint8> &payload = world->recorder.data;
	const int size = (int)( sizeof( header ) + payload.size() );
	if ( !buf || bufSize < size )
		return -size;

	header.magic = STATE_MAGIC;
	header.version = STATE_VERSION;
	header.payloadSize = (uint32)payload.size();
	header.numBodies = (uint32)world->numBodies;
	header.layoutHash = LayoutHash( world );
	header.payloadHash = Fnv1a( FNV_OFFSET, payload.data(), payload.size() );

	memcpy( buf, &header, sizeof( header ) );
	memcpy( static_cast<uint8 *>( buf ) + sizeof( header ), payload.data(), payload.size() );
	return size;
}

int Phys_RestoreState( physWorld_t *world, const void *buf, int size )
{
	stateHeader_t header;

	if ( !world || !buf || size < (int)sizeof( header ) )
		return 0;

	memcpy( &header, buf, sizeof( header ) );
	const uint8 *payload = static_cast<const uint8 *>( buf ) + sizeof( header );

	if ( header.magic != STATE_MAGIC || header.version != STATE_VERSION
		|| header.payloadSize != (uint32)size - sizeof( header ) ) {
		PhysPrintf( "Phys_RestoreState: not a saved state, or truncated\n" );
		return 0;
	}
	if ( header.payloadHash != Fnv1a( FNV_OFFSET, payload, header.payloadSize ) ) {
		PhysPrintf( "Phys_RestoreState: saved state is corrupt\n" );
		return 0;
	}
	if ( header.numBodies != (uint32)world->numBodies || header.layoutHash != LayoutHash( world ) ) {
		PhysPrintf( "Phys_RestoreState: saved state is for different bodies\n" );
		return 0;
	}

	world->recorder.BeginRead( payload, header.payloadSize );
	if ( !world->system.RestoreState( world->recorder ) || world->recorder.IsFailed() ) {
		PhysPrintf( "Phys_RestoreState: Jolt refused the saved state\n" );
		return 0;
	}
	world->contactRecorder.contacts.clear();
	return 1;
}

unsigned long long Phys_HashState( const physWorld_t *world )
{
	if ( !world )
		return 0;

	SaveToRecorder( world );
	const uint64 hash = Fnv1a( FNV_OFFSET, world->recorder.data.data(), world->recorder.data.size() );
	return world->layoutKey ? FnvU64( hash, world->layoutKey ) : hash;
}

void Phys_AddLayoutKey( physWorld_t *world, unsigned long long key )
{
	if ( !world || !key )
		return;
	world->layoutKey = world->layoutKey ? FnvU64( world->layoutKey, key ) : key;
	if ( !world->layoutKey )
		world->layoutKey = 1;
}

unsigned long long Phys_HashSurfaceRules( const physSurfaceRule_t *rules, int numRules )
{
	if ( !rules || numRules <= 0 )
		return 0;

	uint64 hash = FnvU32( FNV_OFFSET, (uint32)numRules );
	for ( int i = 0; i < numRules; i++ ) {
		const char *p = rules[i].pattern ? rules[i].pattern : "";
		const uint32 len = (uint32)strlen( p );

		hash = FnvU32( hash, len );
		for ( uint32 j = 0; j < len; j++ ) {
			const uint8 c = (uint8)p[j];
			const uint8 lower = ( c >= 'A' && c <= 'Z' ) ? (uint8)( c + ( 'a' - 'A' ) ) : c;
			hash = Fnv1a( hash, &lower, 1 );
		}
		hash = FnvU32( hash, rules[i].surfaceFlags );
		hash = FnvU32( hash, FloatBits( rules[i].friction ) );
		hash = FnvU32( hash, FloatBits( rules[i].restitution ) );
	}
	return hash ? hash : 1;
}

} // extern "C"
