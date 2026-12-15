// Jolt.h MUST be the first Jolt header (it configures the rest). The engine PCH (non-Jolt) is force-
// included before this by the build, which is fine.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/FixedSizeFreeList.h>
#include <Jolt/Core/JobSystemWithBarrier.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Geometry/ConvexHullBuilder.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/EstimateCollisionResponse.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/ScaledShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Physics/Ragdoll/Ragdoll.h>
#include <Jolt/Skeleton/Skeleton.h>
#include <Jolt/RegisterTypes.h>

#include <PhysicsCore/PhysicsWorld.hpp>
#include <PhysicsCore/RagdollDesc.hpp>

#include <Common/Core/JobSystem.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

JPH_SUPPRESS_WARNINGS

static_assert( Desert::Physics::kHeightFieldNoCollision == JPH::HeightFieldShapeConstants::cNoCollisionValue,
               "a hole must be the value Jolt reads as no collision" );

namespace Desert::Physics
{
    // ---- Jolt in centimetres (the one place) ----
    // One world unit is one centimetre (SetGravity takes cm/s^2), while every Jolt default below is tuned for
    // metres. Each setting with a length, speed or force in it is assigned here explicitly: the metre default
    // x 100 (x 100^2 for a squared length), and the unitless ones are assigned too, with the reason they stay,
    // so the census (Engine/CharacterMovement JoltCentimetres) can hold that nothing is left at a metre value.
    namespace
    {
        JPH::PhysicsSettings CentimetrePhysicsSettings()
        {
            JPH::PhysicsSettings s;
            s.mBaumgarte                       = 0.2f;  // fraction of the position error fixed per step: unitless
            s.mSpeculativeContactDistance      = 2.0f;  // 0.02 m
            s.mPenetrationSlop                 = 2.0f;  // 0.02 m
            s.mLinearCastThreshold             = 0.75f; // fraction of the body's inner radius: unitless
            s.mLinearCastMaxPenetration        = 0.25f; // fraction of the body's inner radius: unitless
            s.mManifoldTolerance               = 0.1f;  // 1e-3 m
            s.mMaxPenetrationDistance          = 20.0f; // 0.2 m
            s.mBodyPairCacheMaxDeltaPositionSq = 0.1f * 0.1f;     // (1 mm)^2
            s.mContactPointPreserveLambdaMaxDistSq = 1.0f * 1.0f; // (1 cm)^2
            s.mMinVelocityForRestitution           = 100.0f;      // 1 m/s
            s.mPointVelocitySleepThreshold         = 3.0f;        // 0.03 m/s
            return s;
        }

        void ApplyCentimetreCharacterSettings( JPH::CharacterVirtualSettings& s )
        {
            s.mMaxStrength               = 10000.0f; // 100 N = 100 kg*m/s^2 = 10000 kg*cm/s^2
            s.mPredictiveContactDistance = 10.0f;    // 0.1 m
            s.mCharacterPadding          = 2.0f;     // 0.02 m
            s.mCollisionTolerance        = 0.1f;     // 1e-3 m
            s.mPenetrationRecoverySpeed  = 1.0f;     // fraction of the penetration resolved per update: unitless
            s.mMaxCollisionIterations    = 5;        // a count of sweep loops: unitless
            s.mMaxConstraintIterations   = 15;       // a count of solver loops: unitless
            s.mMinTimeRemaining          = 1.0e-4f;  // seconds: no length in it
        }
        // Shapes. Jolt's cDefaultConvexRadius (0.05 m) is a DEFAULT ARGUMENT of the BoxShape and
        // ConvexHullShapeSettings constructors, not a settings field, so it reaches every shape that does not
        // pass one: every Box / ConvexHull built in this file passes kConvexRadiusCm (census:
        // JoltCentimetres.EveryConvexShapePassesTheCentimetreConvexRadius). A box shrinks it to its smallest
        // half extent itself (BoxShape's constructor), a hull lowers it when the hull needs that. Sphere,
        // Capsule, Mesh and HeightField shapes have no convex radius. Jolt has no Cylinder use here.
        // cCapsuleProjectionSlop (0.02 m, "when a capsule's supporting face is an edge") is a constexpr read
        // inside CapsuleShape::GetSupportingFace and exposed by no settings struct (CharacterVirtualSettings
        // included): it stays 0.02 cm here, i.e. a capsule reports an edge face only when it is 50x closer to
        // perpendicular than in a metre world. Changing it means patching ThirdParty/JoltPhysics.
        constexpr float kConvexRadiusCm = 5.0f; // 0.05 m

        void ApplyCentimetreHullSettings( JPH::ConvexHullShapeSettings& s )
        {
            s.mMaxConvexRadius      = kConvexRadiusCm;
            s.mMaxErrorConvexRadius = 5.0f; // 0.05 m
            s.mHullTolerance        = 0.1f; // 1e-3 m
        }
    } // namespace
    // ---- end Jolt in centimetres ----

    namespace
    {
        // Object layers ARE collision profiles (UE ECollisionChannel + ECollisionResponse, project data):
        // profile p is layer 2p for a static body and 2p+1 for one that moves, so the broad phase can still
        // keep the static tree apart (two broad-phase layers, Jolt's recommended split) and static-static
        // pairs never reach the pair filter. Which profiles meet is the register's answer, nothing here.
        constexpr JPH::ObjectLayer LayerOf( CollisionProfileId profile, bool moving )
        {
            return static_cast<JPH::ObjectLayer>( ( profile << 1u ) | ( moving ? 1u : 0u ) );
        }
        constexpr CollisionProfileId ProfileOf( JPH::ObjectLayer layer )
        {
            return static_cast<CollisionProfileId>( layer >> 1u );
        }
        constexpr bool IsMovingLayer( JPH::ObjectLayer layer )
        {
            return ( layer & 1u ) != 0u;
        }
        static_assert( sizeof( JPH::ObjectLayer ) >= 2 && kMaxProfiles * 2u + 1u < 0xFFFFu,
                       "every profile needs two object layers below Jolt's cObjectLayerInvalid" );

        namespace BroadPhaseLayers
        {
            static constexpr JPH::BroadPhaseLayer NON_MOVING( 0 );
            static constexpr JPH::BroadPhaseLayer MOVING( 1 );
            static constexpr JPH::uint            NUM_LAYERS( 2 );
        } // namespace BroadPhaseLayers

        class BPLayerInterfaceImpl final : public JPH::BroadPhaseLayerInterface
        {
        public:
            JPH::uint GetNumBroadPhaseLayers() const override { return BroadPhaseLayers::NUM_LAYERS; }
            JPH::BroadPhaseLayer GetBroadPhaseLayer( JPH::ObjectLayer inLayer ) const override
            {
                return IsMovingLayer( inLayer ) ? BroadPhaseLayers::MOVING : BroadPhaseLayers::NON_MOVING;
            }
#if defined( JPH_EXTERNAL_PROFILE ) || defined( JPH_PROFILE_ENABLED )
            const char* GetBroadPhaseLayerName( JPH::BroadPhaseLayer ) const override { return "Layer"; }
#endif
        };

        class ObjectVsBroadPhaseLayerFilterImpl final : public JPH::ObjectVsBroadPhaseLayerFilter
        {
        public:
            bool ShouldCollide( JPH::ObjectLayer inLayer1, JPH::BroadPhaseLayer inLayer2 ) const override
            {
                // Coarse only: a static body never looks into the static tree. Profiles decide the rest.
                return IsMovingLayer( inLayer1 ) || inLayer2 == BroadPhaseLayers::MOVING;
            }
        };

        class ObjectLayerPairFilterImpl final : public JPH::ObjectLayerPairFilter
        {
        public:
            explicit ObjectLayerPairFilterImpl( const CollisionProfiles& profiles ) : m_Profiles( profiles )
            {
            }

            bool ShouldCollide( JPH::ObjectLayer inObject1, JPH::ObjectLayer inObject2 ) const override
            {
                if ( !IsMovingLayer( inObject1 ) && !IsMovingLayer( inObject2 ) )
                    return false;
                return m_Profiles.PhysicsResponse( ProfileOf( inObject1 ), ProfileOf( inObject2 ) ) !=
                       CollisionResponse::Ignore;
            }

        private:
            const CollisionProfiles& m_Profiles;
        };

        // What a character capsule is stopped by: Block pairs only. An Overlap pair passes the pair filter
        // (its contacts are wanted) but CharacterVirtual would treat every contact it is handed as solid.
        class BlockingLayerFilter final : public JPH::ObjectLayerFilter
        {
        public:
            BlockingLayerFilter( const CollisionProfiles& profiles, CollisionProfileId self )
                 : m_Profiles( profiles ), m_Self( self )
            {
            }
            [[nodiscard]] bool ShouldCollide( JPH::ObjectLayer inLayer ) const override
            {
                return m_Profiles.PhysicsResponse( m_Self, ProfileOf( inLayer ) ) == CollisionResponse::Block;
            }

        private:
            const CollisionProfiles& m_Profiles;
            CollisionProfileId       m_Self;
        };

        // What a ray cast may find: the profiles that take part in queries.
        class QueryableLayerFilter final : public JPH::ObjectLayerFilter
        {
        public:
            explicit QueryableLayerFilter( const CollisionProfiles& profiles ) : m_Profiles( profiles )
            {
            }
            [[nodiscard]] bool ShouldCollide( JPH::ObjectLayer inLayer ) const override
            {
                return m_Profiles.IsQueryable( ProfileOf( inLayer ) );
            }

        private:
            const CollisionProfiles& m_Profiles;
        };

        // What a channel ray may find: the profiles that BLOCK its channel (UE LineTraceSingleByChannel).
        class ChannelBlockLayerFilter final : public JPH::ObjectLayerFilter
        {
        public:
            ChannelBlockLayerFilter( const CollisionProfiles& profiles, CollisionChannelId channel )
                 : m_Profiles( profiles ), m_Channel( channel )
            {
            }
            [[nodiscard]] bool ShouldCollide( JPH::ObjectLayer inLayer ) const override
            {
                return m_Profiles.QueryResponse( ProfileOf( inLayer ), m_Channel ) == CollisionResponse::Block;
            }

        private:
            const CollisionProfiles& m_Profiles;
            CollisionChannelId       m_Channel;
        };

        Common::BoolResultStr CheckProfile( const CollisionProfiles& profiles, CollisionProfileId profile,
                                            std::string_view what )
        {
            if ( profile == kNoProfile || profile >= profiles.ProfileCount() )
                return Common::MakeFormattedError<bool>(
                     "{} carries no collision profile of this world's register ({} profiles)", what,
                     profiles.ProfileCount() );
            return Common::MakeSuccess( true );
        }

        static void TraceImpl( const char* inFMT, ... )
        {
            va_list list;
            va_start( list, inFMT );
            char buffer[1024];
            vsnprintf( buffer, sizeof( buffer ), inFMT, list );
            va_end( list );
            std::printf( "[Jolt] %s\n", buffer );
        }

        // Jolt's allocator/factory/types are PROCESS-GLOBAL. Register on the first world, unregister on
        // the last, so creating/destroying worlds (scene reloads) doesn't double-register or leak.
        int s_GlobalRefCount = 0;

        inline JPH::Vec3 ToJolt( const glm::vec3& v ) { return JPH::Vec3( v.x, v.y, v.z ); }
        inline JPH::Quat ToJolt( const glm::quat& q ) { return JPH::Quat( q.x, q.y, q.z, q.w ); }
        inline glm::vec3 ToGlm( JPH::RVec3Arg v ) { return glm::vec3( v.GetX(), v.GetY(), v.GetZ() ); }
        inline glm::quat ToGlm( JPH::QuatArg q ) { return glm::quat( q.GetW(), q.GetX(), q.GetY(), q.GetZ() ); }
        // A narrow-phase ray result as a RayHit: the body, the distance along the ray, the point and its normal
        // (@p normalIfGone when the body can no longer be locked).
        [[nodiscard]] RayHit RayHitOf( const JPH::PhysicsSystem& system, const JPH::RRayCast& ray,
                                       const JPH::RayCastResult& result, float maxDistance,
                                       const glm::vec3& normalIfGone = { 0.0f, 1.0f, 0.0f } )
        {
            RayHit hit;
            hit.Body               = result.mBodyID.GetIndexAndSequenceNumber();
            hit.Distance           = result.mFraction * maxDistance;
            const JPH::RVec3 point = ray.GetPointOnRay( result.mFraction );
            hit.Point              = ToGlm( point );
            hit.Normal             = normalIfGone;
            JPH::BodyLockRead lock( system.GetBodyLockInterface(), result.mBodyID );
            if ( lock.Succeeded() )
                hit.Normal = ToGlm(
                     JPH::RVec3( lock.GetBody().GetWorldSpaceSurfaceNormal( result.mSubShapeID2, point ) ) );
            return hit;
        }
        // Encodable height range beyond the grid's own, each side, at creation and at every rebuild. Jolt
        // quantises the whole range to 16 bits, so the headroom costs precision — (range + 2·headroom) /
        // 65534 per step, 0.05 cm on a 1000 cm hill — and buys sculpting room: an edit that stays inside
        // it patches blocks in place, one that leaves it rebuilds the shape (UpdateHeightField).
        constexpr float kHeightFieldHeadroomCm = 1000.0f;

        // Sixteen bits per sample inside a block: the block quantisation is then finer than the global
        // one, so the surface is the grid to within that global step. Eight bits (Jolt's default) would
        // put a steep 4×4 block's samples up to range / 510 off — centimetres on real slopes.
        constexpr JPH::uint32 kHeightFieldBitsPerSample = 16u;

        Common::ResultStr<JPH::Ref<JPH::HeightFieldShape>> BuildHeightField( const HeightFieldDesc& desc )
        {
            const uint32_t n = desc.SampleCount;
            if ( n % kHeightFieldBlockSize != 0u || n / kHeightFieldBlockSize < 2u )
                return Common::MakeError<JPH::Ref<JPH::HeightFieldShape>>( std::format(
                     "heightfield of {} samples per side: must be a multiple of {} and at least two blocks", n,
                     kHeightFieldBlockSize ) );
            if ( desc.HeightsCm.size() != static_cast<size_t>( n ) * n )
                return Common::MakeError<JPH::Ref<JPH::HeightFieldShape>>(
                     std::format( "heightfield of {}² samples was given {} heights", n, desc.HeightsCm.size() ) );
            if ( !( desc.SpacingCm > 0.0f ) || !std::isfinite( desc.SpacingCm ) )
                return Common::MakeError<JPH::Ref<JPH::HeightFieldShape>>(
                     std::format( "heightfield spacing {:f} cm is not positive and finite", desc.SpacingCm ) );

            // The range holes leave: Jolt ignores cNoCollisionValue in its own range scan
            // (HeightFieldShapeSettings::DetermineMinAndMaxSample), and a tile that is all hole encodes 0.
            float low  = std::numeric_limits<float>::max();
            float high = std::numeric_limits<float>::lowest();
            for ( const float h : desc.HeightsCm )
                if ( h != kHeightFieldNoCollision )
                {
                    low  = std::min( low, h );
                    high = std::max( high, h );
                }
            if ( low > high )
                low = high = 0.0f;
            JPH::HeightFieldShapeSettings settings( desc.HeightsCm.data(), JPH::Vec3::sZero(),
                                                    JPH::Vec3( desc.SpacingCm, 1.0f, desc.SpacingCm ), n );
            settings.mBlockSize      = kHeightFieldBlockSize;
            settings.mBitsPerSample  = kHeightFieldBitsPerSample;
            settings.mMinHeightValue = low - kHeightFieldHeadroomCm;
            settings.mMaxHeightValue = high + kHeightFieldHeadroomCm;

            const JPH::ShapeSettings::ShapeResult result = settings.Create();
            if ( result.HasError() )
                return Common::MakeError<JPH::Ref<JPH::HeightFieldShape>>(
                     std::string( "Jolt refused the heightfield: " ) + result.GetError().c_str() );
            return Common::MakeSuccess( JPH::Ref<JPH::HeightFieldShape>(
                 static_cast<JPH::HeightFieldShape*>( const_cast<JPH::Shape*>( result.Get().GetPtr() ) ) ) );
        }

        std::string_view ShapeName( ShapeType shape )
        {
            switch ( shape )
            {
                case ShapeType::Box:
                    return "Box";
                case ShapeType::Sphere:
                    return "Sphere";
                case ShapeType::Capsule:
                    return "Capsule";
                case ShapeType::Mesh:
                    return "Mesh";
                case ShapeType::ConvexHull:
                    return "ConvexHull";
            }
            return "unknown";
        }

        uint64_t HashBytes( uint64_t hash, const void* data, size_t size )
        {
            const auto* bytes = static_cast<const unsigned char*>( data );
            for ( size_t i = 0; i < size; ++i )
                hash = ( hash ^ bytes[i] ) * 1099511628211ull;
            return hash;
        }

        // The cache key is the CONTENT (FNV-1a over kind, points and, for Mesh, indices), not the asset that
        // supplied it: two entities on one mesh share a shape, and a mesh edited in place can never be served
        // the shape of its previous self.
        uint64_t CookKey( const BodyDesc& desc )
        {
            const auto kind = static_cast<uint32_t>( desc.Shape );
            uint64_t   hash = HashBytes( 1469598103934665603ull, &kind, sizeof( kind ) );
            hash            = HashBytes( hash, desc.MeshPoints.data(), desc.MeshPoints.size_bytes() );
            if ( desc.Shape == ShapeType::Mesh )
                hash = HashBytes( hash, desc.MeshIndices.data(), desc.MeshIndices.size_bytes() );
            return hash;
        }

        Common::ResultStr<JPH::ShapeRefC> CookConvexHull( std::span<const glm::vec3> points )
        {
            JPH::Array<JPH::Vec3> joltPoints;
            joltPoints.reserve( points.size() );
            for ( const glm::vec3& p : points )
                joltPoints.push_back( ToJolt( p ) );
            // The builder stops at cMaxPointsInHull and keeps the hull within tolerance of the rest, so a
            // dense mesh is simplified here rather than refused.
            JPH::ConvexHullShapeSettings settings( joltPoints, kConvexRadiusCm );
            ApplyCentimetreHullSettings( settings );
            const JPH::ShapeSettings::ShapeResult result = settings.Create();
            if ( result.HasError() )
                return Common::MakeError<JPH::ShapeRefC>( std::format(
                     "Jolt refused the convex hull of {} points: {}", points.size(), result.GetError() ) );
            return Common::MakeSuccess( JPH::ShapeRefC( result.Get() ) );
        }

        Common::ResultStr<JPH::ShapeRefC> CookTriangleMesh( std::span<const glm::vec3> points,
                                                            std::span<const uint32_t>  indices )
        {
            if ( indices.empty() || indices.size() % 3u != 0u )
                return Common::MakeError<JPH::ShapeRefC>( std::format(
                     "Mesh collider has {} indices: needs a positive multiple of three", indices.size() ) );

            JPH::VertexList vertices;
            vertices.reserve( points.size() );
            for ( const glm::vec3& p : points )
                vertices.push_back( JPH::Float3( p.x, p.y, p.z ) );
            JPH::IndexedTriangleList triangles;
            triangles.reserve( indices.size() / 3u );
            for ( size_t i = 0; i < indices.size(); i += 3u )
            {
                for ( size_t k = i; k < i + 3u; ++k )
                    if ( indices[k] >= points.size() )
                        return Common::MakeError<JPH::ShapeRefC>(
                             std::format( "Mesh collider index {} (at {}) is out of range for {} points",
                                          indices[k], k, points.size() ) );
                triangles.push_back( JPH::IndexedTriangle( indices[i], indices[i + 1u], indices[i + 2u] ) );
            }
            const JPH::MeshShapeSettings          settings( std::move( vertices ), std::move( triangles ) );
            const JPH::ShapeSettings::ShapeResult result = settings.Create();
            if ( result.HasError() )
                return Common::MakeError<JPH::ShapeRefC>(
                     std::format( "Jolt refused the triangle mesh of {} points and {} triangles: {}",
                                  points.size(), indices.size() / 3u, result.GetError() ) );
            return Common::MakeSuccess( JPH::ShapeRefC( result.Get() ) );
        }

        // Body user-data bit: the body's contacts are measured (CompoundBodyDesc::ReportContactImpulses).
        constexpr JPH::uint64 kReportImpulsesBit = 1u;
        // Body user-data bit: the body is a character's inner body (CharacterVirtual's mInnerBodyShape), what
        // another body's contacts and overlaps see of the character. Queries skip it: a character's own
        // probes (the spring arm, the crouch check) start inside its capsule.
        constexpr JPH::uint64 kCharacterInnerBit = 2u;

        class NotCharacterBodyFilter final : public JPH::BodyFilter
        {
        public:
            bool ShouldCollideLocked( const JPH::Body& body ) const override
            {
                return ( body.GetUserData() & kCharacterInnerBit ) == 0u;
            }
        };

        // A sweep's filter: no character's inner body, and none of the caller's ignored bodies.
        class SweepBodyFilter final : public JPH::BodyFilter
        {
        public:
            explicit SweepBodyFilter( std::span<const BodyHandle> ignore ) : m_Ignore( ignore )
            {
            }
            bool ShouldCollide( const JPH::BodyID& id ) const override
            {
                const BodyHandle handle = id.GetIndexAndSequenceNumber();
                return std::find( m_Ignore.begin(), m_Ignore.end(), handle ) == m_Ignore.end();
            }
            bool ShouldCollideLocked( const JPH::Body& body ) const override
            {
                return ( body.GetUserData() & kCharacterInnerBit ) == 0u;
            }

        private:
            std::span<const BodyHandle> m_Ignore;
        };

        // Velocity iterations of the impulse estimate: Jolt's own default for EstimateCollisionResponse.
        constexpr JPH::uint kImpulseEstimateIterations = 10u;

        uint32_t PartOf( const JPH::Body& body, const JPH::SubShapeID& id )
        {
            const JPH::Shape* shape = body.GetShape();
            if ( shape->GetType() != JPH::EShapeType::Compound )
                return 0u;
            JPH::SubShapeID remainder;
            return JPH::StaticCast<JPH::CompoundShape>( shape )->GetSubShapeIndexFromID( id, remainder );
        }

        // Jolt keeps a contact's solved impulse to itself (ContactConstraintManager), so the impulse is
        // ESTIMATED from the manifold the moment the contact is made or kept, before the solve — Jolt's own
        // tool for "how hard was this hit" (EstimateCollisionResponse.h). Called on Jolt's worker threads.
        class ImpulseListener final : public JPH::ContactListener
        {
        public:
            JPH::PhysicsSystem*         System   = nullptr;
            const CollisionProfiles*    Profiles = nullptr;
            std::mutex                  Mutex;
            std::vector<ContactImpulse> Contacts;
            std::vector<ContactEvent>   Events; // this step's, under Mutex; sorted and handed over after the step

            // A landscape tile: a static heightfield body and its world-space XZ footprint. Tiles stay separate
            // bodies (UE: one LandscapeHeightfieldCollisionComponent per component); written only between steps
            // (CreateHeightField, RemoveBody), read on the workers during one.
            struct LandscapeTile
            {
                JPH::BodyID Id;
                float       MinX = 0.0f, MinZ = 0.0f, MaxX = 0.0f, MaxZ = 0.0f;
                float       SpacingCm = 0.0f;
                bool        Contains( JPH::RVec3Arg p ) const
                {
                    const float x = static_cast<float>( p.GetX() ), z = static_cast<float>( p.GetZ() );
                    return x >= MinX && x <= MaxX && z >= MinZ && z <= MaxZ;
                }
            };
            std::unordered_map<BodyHandle, LandscapeTile> Tiles;

            // Jolt's InternalEdgeRemovingCollector welds the internal edges of ONE shape; the edge two tiles
            // share is the border of both, so each tile reports it as a real edge and a body rolling over the
            // seam is kicked off it (a hop). The cross-tile half of the same rule: a contact on a tile's border
            // edge or vertex whose normal leans across that border, where the neighbouring tile has a surface,
            // is an internal edge — the neighbour's face contact carries the body, and the edge contact is
            // dropped, as the collector drops a voided feature.
            JPH::ValidateResult OnContactValidate( const JPH::Body& body1, const JPH::Body& body2,
                                                   JPH::RVec3Arg                  baseOffset,
                                                   const JPH::CollideShapeResult& hit ) override
            {
                (void)body1; // the moving body; Jolt orders the static tile second
                const auto own = Tiles.find( body2.GetID().GetIndexAndSequenceNumber() );
                if ( own == Tiles.end() )
                    return JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
                return IsCrossTileInternalEdge( own->second, body2, baseOffset, hit )
                            ? JPH::ValidateResult::RejectContact
                            : JPH::ValidateResult::AcceptContact;
            }

            void OnContactAdded( const JPH::Body& body1, const JPH::Body& body2,
                                 const JPH::ContactManifold& manifold, JPH::ContactSettings& settings ) override
            {
                Respond( body1, body2, settings );
                Record( body1, body2, manifold, settings );
                RecordAdded( body1, body2, manifold, settings );
            }

            // The bodies cannot be read here (one may be gone): the shape pair is looked up among the overlaps
            // RecordAdded counted, and the body pair's last shape pair to part ends its overlap.
            void OnContactRemoved( const JPH::SubShapeIDPair& pair ) override
            {
                const std::lock_guard lock( Mutex );
                const auto            shapes = SensorShapes.find( ShapePairKey( pair ) );
                if ( shapes == SensorShapes.end() )
                    return;
                const uint64_t bodies = shapes->second;
                SensorShapes.erase( shapes );
                const auto count = OverlapCounts.find( bodies );
                if ( count == OverlapCounts.end() || --count->second > 0u )
                    return;
                OverlapCounts.erase( count );
                ContactEvent event;
                event.Kind    = ContactEventKind::EndOverlap;
                event.Body1   = static_cast<BodyHandle>( bodies >> 32u );
                event.Body2   = static_cast<BodyHandle>( bodies & 0xFFFFFFFFu );
                event.Notify1 = true;
                event.Notify2 = true;
                Events.push_back( event );
            }
            void OnContactPersisted( const JPH::Body& body1, const JPH::Body& body2,
                                     const JPH::ContactManifold& manifold,
                                     JPH::ContactSettings&       settings ) override
            {
                Respond( body1, body2, settings );
                Record( body1, body2, manifold, settings );
            }

        private:
            bool IsCrossTileInternalEdge( const LandscapeTile& tile, const JPH::Body& body,
                                          JPH::RVec3Arg baseOffset, const JPH::CollideShapeResult& hit ) const
            {
                // The contact normal out of the tile, towards the other body.
                const JPH::Vec3 out = -hit.mPenetrationAxis.NormalizedOr( JPH::Vec3::sZero() );
                if ( out.IsNearZero() )
                    return false;
                // A face contact is the tile's own surface (the collector's test: within one degree).
                const JPH::RVec3 point = baseOffset + hit.mContactPointOn2;
                if ( out.Dot( body.GetWorldSpaceSurfaceNormal( hit.mSubShapeID2, point ) ) > kFaceContactCos )
                    return false;
                const JPH::Vec3 across( out.GetX(), 0.0f, out.GetZ() );
                if ( across.IsNearZero() )
                    return false;
                // Just past the contact, along the normal's lean: still on this tile = an edge inside it (the
                // collector's business); off it = the tile's border, internal only where a neighbour has ground.
                const JPH::RVec3 beyond = point + across.Normalized() * ( tile.SpacingCm * kSeamProbeOfSpacing );
                if ( tile.Contains( beyond ) )
                    return false;
                for ( const auto& [handle, other] : Tiles )
                {
                    if ( other.Id == tile.Id || !other.Contains( beyond ) )
                        continue;
                    const JPH::BodyLockRead lock( System->GetBodyLockInterfaceNoLock(), other.Id );
                    if ( !lock.Succeeded() )
                        continue;
                    const JPH::Body& neighbour = lock.GetBody();
                    const auto*      field     = static_cast<const JPH::HeightFieldShape*>( neighbour.GetShape() );
                    const JPH::Vec3  local( neighbour.GetWorldTransform().InversedRotationTranslation() * beyond );
                    JPH::Vec3        surface;
                    JPH::SubShapeID  triangle;
                    if ( field->ProjectOntoSurface( local, surface, triangle ) )
                        return true; // the neighbour has ground there, not a hole
                }
                return false;
            }
            static constexpr float kFaceContactCos     = 0.999848f; // cos(1 deg), InternalEdgeRemovingCollector's
            static constexpr float kSeamProbeOfSpacing = 0.01f;     // the probe step past the contact, of a cell

            struct ShapePair
            {
                uint32_t Body1, Sub1, Body2, Sub2;
                bool     operator==( const ShapePair& ) const = default;
            };
            struct ShapePairHash
            {
                size_t operator()( const ShapePair& k ) const
                {
                    const uint64_t a = ( static_cast<uint64_t>( k.Body1 ) << 32u ) | k.Sub1;
                    const uint64_t b = ( static_cast<uint64_t>( k.Body2 ) << 32u ) | k.Sub2;
                    return std::hash<uint64_t>{}( a ) ^ ( std::hash<uint64_t>{}( b ) * 0x9E3779B97F4A7C15ull );
                }
            };
            static ShapePair ShapePairKey( const JPH::SubShapeIDPair& pair )
            {
                return { pair.GetBody1ID().GetIndexAndSequenceNumber(), pair.GetSubShapeID1().GetValue(),
                         pair.GetBody2ID().GetIndexAndSequenceNumber(), pair.GetSubShapeID2().GetValue() };
            }
            static uint64_t BodyPairKey( BodyHandle a, BodyHandle b )
            {
                return ( static_cast<uint64_t>( a ) << 32u ) | b;
            }

            // The overlapping shape pairs, each with its body pair; how many shape pairs each body pair has.
            std::unordered_map<ShapePair, uint64_t, ShapePairHash> SensorShapes;
            std::unordered_map<uint64_t, uint32_t>                 OverlapCounts;

            // A new contact becomes an event (UE: a Hit when a blocking contact begins, a BeginOverlap when the
            // first shape pair of an overlapping body pair touches).
            void RecordAdded( const JPH::Body& body1, const JPH::Body& body2, const JPH::ContactManifold& manifold,
                              const JPH::ContactSettings& settings )
            {
                const CollisionProfileId profile1 = ProfileOf( body1.GetObjectLayer() );
                const CollisionProfileId profile2 = ProfileOf( body2.GetObjectLayer() );
                ContactEvent             event;
                event.Body1  = body1.GetID().GetIndexAndSequenceNumber();
                event.Body2  = body2.GetID().GetIndexAndSequenceNumber();
                event.Normal = ToGlm( manifold.mWorldSpaceNormal );
                glm::vec3 point( 0.0f );
                for ( JPH::uint i = 0; i < manifold.mRelativeContactPointsOn1.size(); ++i )
                    point += ToGlm( manifold.GetWorldSpaceContactPointOn1( i ) );
                if ( !manifold.mRelativeContactPointsOn1.empty() )
                    event.Point = point / static_cast<float>( manifold.mRelativeContactPointsOn1.size() );

                if ( settings.mIsSensor )
                {
                    if ( !Profiles->GeneratesOverlapEvents( profile1 ) ||
                         !Profiles->GeneratesOverlapEvents( profile2 ) )
                        return;
                    event.Kind    = ContactEventKind::BeginOverlap;
                    event.Notify1 = true;
                    event.Notify2 = true;
                    const JPH::SubShapeIDPair pair( body1.GetID(), manifold.mSubShapeID1, body2.GetID(),
                                                    manifold.mSubShapeID2 );
                    const std::lock_guard     lock( Mutex );
                    const uint64_t            bodies = BodyPairKey( event.Body1, event.Body2 );
                    if ( !SensorShapes.emplace( ShapePairKey( pair ), bodies ).second )
                        return;
                    if ( OverlapCounts[bodies]++ == 0u )
                        Events.push_back( event );
                    return;
                }

                event.Notify1 = Profiles->GeneratesHitEvents( profile1 );
                event.Notify2 = Profiles->GeneratesHitEvents( profile2 );
                if ( ( !event.Notify1 && !event.Notify2 ) || manifold.mRelativeContactPointsOn1.empty() )
                    return;
                event.Kind = ContactEventKind::Hit;
                JPH::CollisionEstimationResult estimate;
                JPH::EstimateCollisionResponse(
                     body1, body2, manifold, estimate, settings.mCombinedFriction, settings.mCombinedRestitution,
                     System->GetPhysicsSettings().mMinVelocityForRestitution, kImpulseEstimateIterations );
                for ( JPH::uint i = 0; i < manifold.mRelativeContactPointsOn1.size(); ++i )
                    event.Impulse += estimate.mContactImpulse[i];
                const std::lock_guard lock( Mutex );
                Events.push_back( event );
            }

            // An Overlap pair's contact is a sensor contact: Jolt finds it and does not solve it (UE: the
            // bodies pass through each other; the overlap itself is reported by the event queue).
            void Respond( const JPH::Body& body1, const JPH::Body& body2, JPH::ContactSettings& settings ) const
            {
                if ( Profiles->PhysicsResponse( ProfileOf( body1.GetObjectLayer() ),
                                                ProfileOf( body2.GetObjectLayer() ) ) ==
                     CollisionResponse::Overlap )
                    settings.mIsSensor = true;
            }

            void Record( const JPH::Body& body1, const JPH::Body& body2, const JPH::ContactManifold& manifold,
                         const JPH::ContactSettings& settings )
            {
                if ( ( ( body1.GetUserData() | body2.GetUserData() ) & kReportImpulsesBit ) == 0u ||
                     settings.mIsSensor || manifold.mRelativeContactPointsOn1.empty() )
                    return;

                JPH::CollisionEstimationResult estimate;
                JPH::EstimateCollisionResponse(
                     body1, body2, manifold, estimate, settings.mCombinedFriction, settings.mCombinedRestitution,
                     System->GetPhysicsSettings().mMinVelocityForRestitution, kImpulseEstimateIterations );

                ContactImpulse contact;
                contact.Body1  = body1.GetID().GetIndexAndSequenceNumber();
                contact.Body2  = body2.GetID().GetIndexAndSequenceNumber();
                contact.Part1  = PartOf( body1, manifold.mSubShapeID1 );
                contact.Part2  = PartOf( body2, manifold.mSubShapeID2 );
                contact.Normal = glm::vec3( manifold.mWorldSpaceNormal.GetX(), manifold.mWorldSpaceNormal.GetY(),
                                            manifold.mWorldSpaceNormal.GetZ() );
                glm::vec3 point( 0.0f );
                for ( JPH::uint i = 0; i < manifold.mRelativeContactPointsOn1.size(); ++i )
                {
                    point += ToGlm( manifold.GetWorldSpaceContactPointOn1( i ) );
                    contact.Impulse += estimate.mContactImpulse[i];
                }
                contact.Point = point / static_cast<float>( manifold.mRelativeContactPointsOn1.size() );

                const std::lock_guard lock( Mutex );
                Contacts.push_back( contact );
            }
        };
        // JOLT ON THE ENGINE'S JOB POOL (UE: Chaos runs its solver on the task graph, not on threads of its own).
        // Jolt's sample JobSystemThreadPool was a second pool of hardware_concurrency - 1 threads on the cores
        // Common::JobSystem's workers already own. JobSystemWithBarrier keeps Jolt's barrier: the thread in
        // PhysicsSystem::Update waits there and runs every job of its step no worker has taken yet, so a step
        // completes even with every worker busy (the ParallelRanges argument). A job is a Normal job of the pool:
        // its caller waits for it this frame, as a parallel loop's caller does (JobPriority).
        class EngineJobSystem final : public JPH::JobSystemWithBarrier
        {
        public:
            EngineJobSystem( const JPH::uint maxJobs, const JPH::uint maxBarriers )
                 : JPH::JobSystemWithBarrier( maxBarriers ), m_Pool( Common::JobSystem::Get() )
            {
                m_Jobs.Init( maxJobs, maxJobs );
            }

            // DRAINED BEFORE IT IS GONE (Jolt's JobSystemThreadPool::StopThreads, UE FTaskGraph's shutdown):
            // intake stops, then the destructor waits for every closure the engine pool still holds. Update's
            // waiter runs a job no worker took, which leaves that job's closure queued, still to Release it into
            // m_Jobs, so the step's end is not the closures' end. Each one does end: the pool's workers run every
            // queued job, at the pool's own shutdown too, and a job the pool refused is never counted.
            ~EngineJobSystem() noexcept override
            {
                std::unique_lock<std::mutex> lock( m_InFlightMutex );
                m_Closed = true;
                m_Drained.wait( lock, [this] { return m_InFlight == 0; } );
            }

            EngineJobSystem( const EngineJobSystem& )            = delete;
            EngineJobSystem& operator=( const EngineJobSystem& ) = delete;

            int GetMaxConcurrency() const override
            {
                return static_cast<int>( m_Pool.WorkerCount() ) + 1; // the workers and the thread in Update
            }

            JobHandle CreateJob( const char* name, JPH::ColorArg color, const JobFunction& function,
                                 const JPH::uint32 dependencies ) override
            {
                JPH::uint32 index = m_Jobs.ConstructObject( name, color, this, function, dependencies );
                while ( index == AvailableJobs::cInvalidObjectIndex )
                {
                    // cMaxPhysicsJobs in flight, as Jolt's own pool: wait for one to end and try again.
                    JPH_ASSERT( false, "No jobs available!" );
                    std::this_thread::sleep_for( std::chrono::microseconds( 100 ) );
                    index = m_Jobs.ConstructObject( name, color, this, function, dependencies );
                }
                Job* const job = &m_Jobs.Get( index );
                JobHandle  handle( job ); // a reference before the job is queued: it may end at once
                if ( dependencies == 0 )
                    QueueJob( job );
                return handle;
            }

        protected:
            void QueueJob( Job* job ) override
            {
                {
                    const std::lock_guard<std::mutex> lock( m_InFlightMutex );
                    if ( m_Closed )
                        return; // draining: no intake, the barrier's waiter runs the job itself
                    ++m_InFlight;
                }
                job->AddRef(); // the pool's reference, dropped when the job has run
                const auto run = [this, job]() noexcept
                {
                    job->Execute(); // a job the barrier's waiter already ran returns at once
                    job->Release();
                    Landed();
                };
                if ( !m_Pool.Submit( run, Common::JobPriority::Normal ) )
                {
                    job->Release(); // the pool is shutting down: the barrier's waiter runs the job itself
                    Landed();
                }
            }

            void QueueJobs( Job** jobs, const JPH::uint count ) override
            {
                for ( JPH::uint i = 0; i < count; ++i )
                    QueueJob( jobs[i] );
            }

            void FreeJob( Job* job ) override
            {
                m_Jobs.DestructObject( job );
            }

        private:
            using AvailableJobs = JPH::FixedSizeFreeList<Job>;

            // A closure's last touch of this object. The count and the wake share one lock, so the destructor
            // cannot see zero, return and free the lock between the two (RangeShare::Finish's argument).
            void Landed() noexcept
            {
                const std::lock_guard<std::mutex> lock( m_InFlightMutex );
                if ( --m_InFlight == 0 )
                    m_Drained.notify_all();
            }

            Common::JobSystem&      m_Pool;
            AvailableJobs           m_Jobs;
            std::mutex              m_InFlightMutex;
            std::condition_variable m_Drained;
            JPH::uint               m_InFlight = 0;     // closures in the pool's queues or running, under the lock
            bool                    m_Closed   = false; // the destructor runs: QueueJob takes nothing more
        };
    } // namespace

    struct PhysicsWorld::Impl
    {
        explicit Impl( CollisionProfiles profiles )
             : Profiles( std::move( profiles ) ), ObjectLayerPairFilter( Profiles )
        {
        }

        JPH::PhysicsSystem                  System;
        CollisionProfiles                          Profiles; // before the filters that read it
        std::unique_ptr<JPH::TempAllocatorImpl>    TempAllocator;
        std::unique_ptr<EngineJobSystem>           JobSystem; // destroyed first, by Shutdown (drains its jobs)
        BPLayerInterfaceImpl                BroadPhaseLayerInterface;
        ObjectVsBroadPhaseLayerFilterImpl   ObjectVsBroadPhaseFilter;
        ObjectLayerPairFilterImpl           ObjectLayerPairFilter;

        JPH::BodyInterface* Bodies = nullptr;

        // The heightfields' shapes, held non-const: SetHeights patches the shape the body already carries,
        // and the body only hands back a const reference to it.
        std::unordered_map<BodyHandle, JPH::Ref<JPH::HeightFieldShape>> HeightFields;

        // Mesh and ConvexHull shapes by CookKey: cooking a hull or a BVH is the expensive part of such a body.
        std::unordered_map<uint64_t, JPH::ShapeRefC> CookedShapes;

        // Character controllers (CharacterVirtual). Handle = index into this vector (nulled on remove).
        std::vector<JPH::Ref<JPH::CharacterVirtual>> Characters;
        std::vector<CollisionProfileId>              CharacterProfiles; // parallel to Characters

        // Ragdolls. Handle = index into this vector (slot nulled on remove, so other handles stay valid).
        // A ragdoll joint as the projection reads it: the constraint frames in each body's centre-of-mass space
        // and the same limits the constraint solves (Jolt keeps both to itself, so they are read back once).
        struct RagdollJoint
        {
            JPH::SwingTwistConstraint*    Constraint = nullptr; // owned by the ragdoll; Body1 the parent
            JPH::Quat                     ToBody1    = JPH::Quat::sIdentity(); // constraint space -> parent
            JPH::Quat                     ToBody2    = JPH::Quat::sIdentity(); // constraint space -> child
            JPH::Vec3                     Pivot1     = JPH::Vec3::sZero();
            JPH::Vec3                     Pivot2     = JPH::Vec3::sZero();
            JPH::SwingTwistConstraintPart Limits;
        };
        struct RagdollEntry
        {
            JPH::Ref<JPH::Ragdoll>            Ragdoll;
            RagdollMotion                     Motion = RagdollMotion::Simulated;
            std::vector<RagdollPartTransform> Target; // empty until SetRagdollTarget
            std::vector<RagdollJoint>         Joints; // in part order: a parent's joint before its children's
        };
        std::vector<RagdollEntry> Ragdolls;
        JPH::uint32               NextRagdollGroup = 0; // one collision group per ragdoll, unique in this world

        ImpulseListener              Impulses;
        std::vector<ContactImpulse>  StepContacts; // the last fixed step's, handed out by GetStepContactImpulses
        std::vector<ContactEvent>    StepEvents;   // the last Step call's, handed out by GetContactEvents
        std::function<void( float )> PreStepCallback;
        std::function<void( float )> StepCallback;

        // SetKinematicTarget: the pose each kinematic body is being moved to. Main thread only.
        struct KinematicTarget
        {
            JPH::RVec3 Position;
            JPH::Quat  Rotation;
        };
        std::unordered_map<BodyHandle, KinematicTarget> KinematicTargets;

        // The fixed step's clock. The bank is double: a float bank fed 1/240 four times must reach exactly
        // the step a 1/60 frame reaches, or two frame rates would take their steps a frame apart.
        double   Bank      = 0.0;
        uint64_t StepCount = 0;

        // A force held for every step of the next Step call (added outside a step), see PhysicsWorld.hpp.
        enum class ForceKind : uint8_t
        {
            Force,
            ForceAtPoint,
            Torque,
        };
        struct HeldForce
        {
            JPH::BodyID Body;
            ForceKind   Kind;
            JPH::Vec3   Value;
            JPH::RVec3  Point;
        };
        std::vector<HeldForce> HeldForces;
        bool                   InStep           = false; // inside the pre-step callback: forces act on this step
        bool                   HeldForcesWaited = false; // a Step took no step: the next frame's forces replace

        // The poses before the last step, for the Interpolated getters: the bodies Jolt had active then (a
        // sleeping body does not move, so it needs none), and every character.
        struct Pose
        {
            glm::vec3 Position;
            glm::quat Rotation;
        };
        std::unordered_map<BodyHandle, Pose> PreviousPoses;
        std::vector<glm::vec3>               PreviousCharacterPositions; // parallel to Characters

        void HoldOrApply( const HeldForce& force )
        {
            if ( InStep )
            {
                Apply( force );
                return;
            }
            if ( HeldForcesWaited )
            {
                HeldForces.clear();
                HeldForcesWaited = false;
            }
            HeldForces.push_back( force );
        }

        void Apply( const HeldForce& force ) const
        {
            switch ( force.Kind )
            {
                case ForceKind::Force:
                    Bodies->AddForce( force.Body, force.Value );
                    break;
                case ForceKind::ForceAtPoint:
                    Bodies->AddForce( force.Body, force.Value, force.Point );
                    break;
                case ForceKind::Torque:
                    Bodies->AddTorque( force.Body, force.Value );
                    break;
            }
        }

        void KeepPoses()
        {
            // Between Jolt updates on the stepping thread, so the active list is stable: read it in place
            // rather than copied into a new vector every fixed step.
            const JPH::BodyID* active = System.GetActiveBodiesUnsafe( JPH::EBodyType::RigidBody );
            const uint32_t     count  = System.GetNumActiveBodies( JPH::EBodyType::RigidBody );
            PreviousPoses.clear();
            for ( uint32_t i = 0; i < count; ++i )
            {
                const JPH::BodyID id = active[i];
                JPH::RVec3        position;
                JPH::Quat  rotation{};
                Bodies->GetPositionAndRotation( id, position, rotation );
                PreviousPoses[id.GetIndexAndSequenceNumber()] = { ToGlm( position ), ToGlm( rotation ) };
            }
            PreviousCharacterPositions.resize( Characters.size() );
            for ( size_t i = 0; i < Characters.size(); ++i )
                if ( Characters[i] != nullptr )
                    PreviousCharacterPositions[i] = ToGlm( Characters[i]->GetPosition() );
        }

        // UE's joint projection (Chaos FPBDJointSolver projection, bEnableProjection on a physics asset's
        // constraints): the limit outranks the contacts. A simulated ragdoll's joint that a step left past its
        // swing/twist limit — a floor contact and the limit fighting over the same body — is put back on the
        // limit after the step: the child is turned to the clamped rotation about the joint, moved so the joint's
        // two pivots meet, and its angular velocity loses the part that drove it out. Parents first, so each
        // child is projected against its parent's final pose.
        void ProjectRagdollLimits()
        {
            for ( RagdollEntry& entry : Ragdolls )
            {
                if ( !entry.Ragdoll || entry.Motion != RagdollMotion::Simulated )
                    continue;
                for ( const RagdollJoint& joint : entry.Joints )
                {
                    const JPH::Body& parent = *joint.Constraint->GetBody1();
                    const JPH::Body& child  = *joint.Constraint->GetBody2();
                    const JPH::Quat  frame1 = parent.GetRotation() * joint.ToBody1;
                    const JPH::Quat  q =
                         ( frame1.Conjugated() * ( child.GetRotation() * joint.ToBody2 ) ).Normalized();
                    JPH::Quat swing, twist;
                    q.GetSwingTwist( swing, twist );
                    JPH::uint clamped = 0u;
                    joint.Limits.ClampSwingTwist( swing, twist, clamped );
                    if ( clamped == 0u )
                        continue;
                    const JPH::Quat rotation =
                         ( frame1 * swing * twist * joint.ToBody2.Conjugated() ).Normalized();
                    const JPH::RVec3 pivot =
                         parent.GetCenterOfMassPosition() + parent.GetRotation() * joint.Pivot1;
                    const JPH::RVec3 com = pivot - rotation * joint.Pivot2;

                    // The turn the projection took back (from the clamped rotation to the one the step left),
                    // as a world axis: relative spin along it is what carried the child past the limit.
                    JPH::Vec3 outAxis;
                    float     outAngle = 0.0f;
                    ( child.GetRotation() * rotation.Conjugated() ).GetAxisAngle( outAxis, outAngle );
                    const JPH::Vec3 relative = child.GetAngularVelocity() - parent.GetAngularVelocity();
                    const float     outward  = outAngle > 0.0f ? relative.Dot( outAxis ) : 0.0f;

                    const JPH::BodyID id = child.GetID();
                    Bodies->SetPositionAndRotation( id, com - rotation * child.GetShape()->GetCenterOfMass(),
                                                    rotation, JPH::EActivation::DontActivate );
                    if ( outward > 0.0f )
                        Bodies->SetAngularVelocity( id, child.GetAngularVelocity() - outAxis * outward );
                }
            }
        }

        // A ragdoll's bodies leave the system before ~Ragdoll destroys them; the vector itself is destroyed
        // before System, which is declared before it.
        ~Impl()
        {
            for ( RagdollEntry& entry : Ragdolls )
                if ( entry.Ragdoll )
                    entry.Ragdoll->RemoveFromPhysicsSystem();
        }

        RagdollEntry* FindRagdoll( RagdollHandle handle )
        {
            return handle < Ragdolls.size() && Ragdolls[handle].Ragdoll ? &Ragdolls[handle] : nullptr;
        }

        // Kinematic ragdolls reach their target at the end of the coming fixed step (UE: kinematic bodies follow
        // the animation through their kinematic target; Jolt: Ragdoll::DriveToPoseUsingKinematics, which is this
        // MoveKinematic per body).
        void DriveKinematicRagdolls( float step )
        {
            for ( RagdollEntry& entry : Ragdolls )
            {
                if ( !entry.Ragdoll || entry.Motion != RagdollMotion::Kinematic || entry.Target.empty() )
                    continue;
                for ( size_t i = 0; i < entry.Target.size(); ++i )
                {
                    const RagdollPartTransform& t = entry.Target[i];
                    Bodies->MoveKinematic( entry.Ragdoll->GetBodyID( static_cast<int>( i ) ),
                                           JPH::RVec3( t.Position.x, t.Position.y, t.Position.z ),
                                           ToJolt( t.Rotation ), step );
                }
            }
        }
    };

    Common::ResultStr<ConvexHullGeometry> BuildConvexHull( std::span<const glm::vec3> points )
    {
        if ( points.size() < 4 )
            return Common::MakeFormattedError<ConvexHullGeometry>( "{} points cannot bound a convex hull",
                                                                   points.size() );
        // The builder allocates through JPH::Allocate; an editor tool can run before any world exists.
        if ( s_GlobalRefCount == 0 )
            JPH::RegisterDefaultAllocator();

        JPH::ConvexHullBuilder::Positions positions;
        positions.reserve( points.size() );
        for ( const glm::vec3& p : points )
            positions.push_back( JPH::Vec3( p.x, p.y, p.z ) );

        JPH::ConvexHullBuilder builder( positions );
        const char*            why    = nullptr;
        const auto             result = builder.Initialize( JPH::ConvexHullShape::cMaxPointsInHull, 0.1f, why );
        if ( result != JPH::ConvexHullBuilder::EResult::Success &&
             result != JPH::ConvexHullBuilder::EResult::MaxVerticesReached )
            return Common::MakeFormattedError<ConvexHullGeometry>( "Jolt cannot build the hull: {}",
                                                                   why ? why : "unknown" );

        // Each face is a convex polygon (its edge loop, counter-clockwise seen from outside): fan it into
        // triangles, and keep only the corners the faces use, renumbered.
        ConvexHullGeometry   hull;
        std::vector<int32_t> remap( positions.size(), -1 );
        const auto           corner = [&]( int source )
        {
            if ( remap[source] < 0 )
            {
                remap[source] = static_cast<int32_t>( hull.Points.size() );
                hull.Points.push_back( points[source] );
            }
            return static_cast<uint32_t>( remap[source] );
        };
        for ( const JPH::ConvexHullBuilder::Face* face : builder.GetFaces() )
        {
            if ( face->mRemoved || !face->mFirstEdge )
                continue;
            const uint32_t                      first = corner( face->mFirstEdge->mStartIdx );
            const JPH::ConvexHullBuilder::Edge* edge  = face->mFirstEdge->mNextEdge;
            while ( edge != face->mFirstEdge && edge->mNextEdge != face->mFirstEdge )
            {
                hull.Indices.push_back( first );
                hull.Indices.push_back( corner( edge->mStartIdx ) );
                hull.Indices.push_back( corner( edge->mNextEdge->mStartIdx ) );
                edge = edge->mNextEdge;
            }
        }
        if ( hull.Indices.empty() )
            return Common::MakeError<ConvexHullGeometry>( "the points are flat: their hull has no volume" );
        return Common::MakeSuccess( std::move( hull ) );
    }

    PhysicsWorld::PhysicsWorld()  = default;
    PhysicsWorld::~PhysicsWorld() { Shutdown(); }

    bool PhysicsWorld::Init( float gravityCmPerS2, CollisionProfiles profiles )
    {
        if ( m_Impl )
            return true;

        if ( s_GlobalRefCount++ == 0 )
        {
            JPH::RegisterDefaultAllocator();
            JPH::Trace = TraceImpl;
            JPH::Factory::sInstance = new JPH::Factory();
            JPH::RegisterTypes();
        }

        m_Impl                = std::make_unique<Impl>( std::move( profiles ) );
        m_Impl->TempAllocator = std::make_unique<JPH::TempAllocatorImpl>( 16 * 1024 * 1024 );

        m_Impl->JobSystem = std::make_unique<EngineJobSystem>( JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers );

        constexpr JPH::uint kMaxBodies            = 65536;
        constexpr JPH::uint kNumBodyMutexes       = 0;
        constexpr JPH::uint kMaxBodyPairs         = 65536;
        constexpr JPH::uint kMaxContactConstraints = 16384;

        m_Impl->System.Init( kMaxBodies, kNumBodyMutexes, kMaxBodyPairs, kMaxContactConstraints,
                             m_Impl->BroadPhaseLayerInterface, m_Impl->ObjectVsBroadPhaseFilter,
                             m_Impl->ObjectLayerPairFilter );
        m_Impl->System.SetPhysicsSettings( CentimetrePhysicsSettings() );
        SetGravity( gravityCmPerS2 );
        m_Impl->Bodies          = &m_Impl->System.GetBodyInterface();
        m_Impl->Impulses.System   = &m_Impl->System;
        m_Impl->Impulses.Profiles = &m_Impl->Profiles;
        m_Impl->System.SetContactListener( &m_Impl->Impulses );
        return true;
    }

    const CollisionProfiles& PhysicsWorld::GetCollisionProfiles() const
    {
        return m_Impl->Profiles;
    }

    void PhysicsWorld::SetGravity( float gravityCmPerS2 )
    {
        if ( !m_Impl )
            return;

        // Down is -Y, and the magnitude arrives in centimetres per second squared because one world unit is
        // one centimetre. The value used to be the literal -981 right here, which made SceneSettings::Gravity
        // a knob that moved nothing: it was authored, saved into 45 scenes and read by no one, while 39 of
        // those scenes carried a metre-era 9.81 that was harmless only because of that.
        m_Impl->System.SetGravity( JPH::Vec3( 0.0f, -gravityCmPerS2, 0.0f ) );
    }

    void PhysicsWorld::Shutdown()
    {
        if ( !m_Impl )
            return;
        // THE JOB SYSTEM GOES FIRST, before the temp allocator, the bodies and the listeners its jobs touch:
        // ~EngineJobSystem waits for every closure the engine pool still holds, so no job of this world runs
        // after any part of it is gone. Impl's member order would destroy it after the members declared below
        // it (the filters, the characters, the ragdolls); the order is said here, once, and not left to that.
        m_Impl->JobSystem.reset();
        m_Impl.reset();

        if ( --s_GlobalRefCount == 0 )
        {
            JPH::UnregisterTypes();
            delete JPH::Factory::sInstance;
            JPH::Factory::sInstance = nullptr;
        }
    }

    void PhysicsWorld::Step( float dt )
    {
        if ( !m_Impl || dt <= 0.0f )
            return;

        Impl&          world = *m_Impl;
        constexpr auto kStep = static_cast<double>( kFixedStepSeconds );
        world.Bank += static_cast<double>( dt );
        uint32_t taken = 0;
        // Counted before the first is taken, so a kinematic body can share its remaining travel over them.
        const auto steps = static_cast<uint32_t>(
             std::min( std::floor( world.Bank / kStep ), static_cast<double>( kMaxStepsPerFrame ) ) );
        world.StepEvents.clear();
        while ( taken < steps )
        {
            world.KeepPoses();
            world.InStep = true;
            if ( world.PreStepCallback )
                world.PreStepCallback( kFixedStepSeconds );
            world.InStep = false;
            // Each kinematic body covers 1/(steps left) of what remains to its target, so it arrives on the
            // call's last fixed step whatever their number, and contacts see it travel rather than teleport.
            const float share = 1.0f / static_cast<float>( steps - taken );
            for ( const auto& [handle, target] : world.KinematicTargets )
            {
                const JPH::BodyID id( handle );
                const JPH::RVec3  from = world.Bodies->GetPosition( id );
                const JPH::Quat   turn = world.Bodies->GetRotation( id );
                world.Bodies->MoveKinematic( id, from + ( target.Position - from ) * share,
                                             turn.SLERP( target.Rotation, share ).Normalized(),
                                             kFixedStepSeconds );
            }
            // Jolt clears a body's forces after every update, so a held force is given again on each step.
            for ( const Impl::HeldForce& force : world.HeldForces )
                world.Apply( force );

            world.Impulses.Contacts.clear();
            world.DriveKinematicRagdolls( kFixedStepSeconds );
            world.System.Update( kFixedStepSeconds, 1, world.TempAllocator.get(), world.JobSystem.get() );
            world.ProjectRagdollLimits();
            world.Bank -= kStep;
            ++world.StepCount;
            ++taken;
            world.StepContacts.swap( world.Impulses.Contacts );
            {
                // The solver's threads found the contacts in no fixed order: sorted, the events of a step are
                // the same on every machine that took it.
                std::vector<ContactEvent>& events = world.Impulses.Events;
                std::stable_sort(
                     events.begin(), events.end(), []( const ContactEvent& a, const ContactEvent& b )
                     { return std::tie( a.Body1, a.Body2, a.Kind ) < std::tie( b.Body1, b.Body2, b.Kind ); } );
                world.StepEvents.insert( world.StepEvents.end(), events.begin(), events.end() );
                events.clear();
            }
            if ( world.StepCallback )
                world.StepCallback( kFixedStepSeconds );
        }
        // UE MaxSubsteps: a hitch longer than the steps allowed loses the rest instead of catching it up.
        // The part of a step already banked is kept, so the next step falls where it would have.
        world.Bank = std::fmod( world.Bank, kStep );

        if ( taken > 0 )
        {
            world.HeldForces.clear();
            world.HeldForcesWaited = false;
        }
        else
            world.HeldForcesWaited = !world.HeldForces.empty();
    }

    uint64_t PhysicsWorld::GetStepCount() const
    {
        return m_Impl ? m_Impl->StepCount : 0u;
    }

    double PhysicsWorld::GetSimulatedSeconds() const
    {
        return static_cast<double>( GetStepCount() ) * static_cast<double>( kFixedStepSeconds );
    }

    float PhysicsWorld::GetInterpolationAlpha() const
    {
        if ( !m_Impl )
            return 0.0f;
        return static_cast<float>( m_Impl->Bank / static_cast<double>( kFixedStepSeconds ) );
    }

    void PhysicsWorld::SetPreStepCallback( std::function<void( float )> callback )
    {
        if ( m_Impl )
            m_Impl->PreStepCallback = std::move( callback );
    }

    void PhysicsWorld::SetStepCallback( std::function<void( float )> callback )
    {
        if ( m_Impl )
            m_Impl->StepCallback = std::move( callback );
    }

    std::span<const ContactImpulse> PhysicsWorld::GetStepContactImpulses() const
    {
        if ( !m_Impl )
            return {};
        return m_Impl->StepContacts;
    }

    std::span<const ContactEvent> PhysicsWorld::GetContactEvents() const
    {
        if ( !m_Impl )
            return {};
        return m_Impl->StepEvents;
    }

    Common::ResultStr<BodyHandle> PhysicsWorld::CreateCompoundBody( const CompoundBodyDesc& desc )
    {
        if ( !m_Impl )
            return Common::MakeError<BodyHandle>( "the physics world is not initialised" );
        if ( auto profiled = CheckProfile( m_Impl->Profiles, desc.Profile, "the compound body" ); !profiled )
            return Common::MakeError<BodyHandle>( profiled.GetError() );
        if ( desc.Parts.empty() )
            return Common::MakeError<BodyHandle>( "a compound body needs at least one part" );

        JPH::StaticCompoundShapeSettings compound;
        for ( size_t i = 0; i < desc.Parts.size(); ++i )
        {
            const std::span<const glm::vec3> points = desc.Parts[i];
            if ( points.empty() )
                return Common::MakeError<BodyHandle>( std::format( "compound part {} has no points", i ) );
            BodyDesc part;
            part.Shape         = ShapeType::ConvexHull;
            part.MeshPoints    = points;
            const uint64_t key = CookKey( part );
            JPH::ShapeRefC shape;
            if ( const auto cached = m_Impl->CookedShapes.find( key ); cached != m_Impl->CookedShapes.end() )
                shape = cached->second;
            else
            {
                auto cooked = CookConvexHull( points );
                if ( !cooked.IsSuccess() )
                    return Common::MakeError<BodyHandle>(
                         std::format( "compound part {}: {}", i, cooked.GetError() ) );
                shape = cooked.GetValue();
                m_Impl->CookedShapes.emplace( key, shape );
            }
            compound.AddShape( JPH::Vec3::sZero(), JPH::Quat::sIdentity(), shape );
        }
        // One part: Jolt hands back that part itself (StaticCompoundShapeSettings::Create), reported as Part 0.
        const JPH::ShapeSettings::ShapeResult result = compound.Create();
        if ( result.HasError() )
            return Common::MakeError<BodyHandle>( std::format( "Jolt refused the compound of {} parts: {}",
                                                               desc.Parts.size(), result.GetError() ) );

        const auto motion = [&desc]
        {
            if ( desc.Type == BodyType::Dynamic )
                return JPH::EMotionType::Dynamic;
            if ( desc.Type == BodyType::Kinematic )
                return JPH::EMotionType::Kinematic;
            return JPH::EMotionType::Static;
        }();
        const JPH::ObjectLayer    layer = LayerOf( desc.Profile, desc.Type != BodyType::Static );
        JPH::BodyCreationSettings settings( result.Get(),
                                            JPH::RVec3( desc.Position.x, desc.Position.y, desc.Position.z ),
                                            ToJolt( desc.Rotation ), motion, layer );
        settings.mFriction    = desc.Friction;
        settings.mRestitution = desc.Restitution;
        if ( desc.Type == BodyType::Dynamic )
        {
            settings.mOverrideMassProperties       = JPH::EOverrideMassProperties::CalculateInertia;
            settings.mMassPropertiesOverride.mMass = desc.Mass;
            settings.mLinearVelocity               = ToJolt( desc.LinearVelocity );
            settings.mAngularVelocity              = ToJolt( desc.AngularVelocity );
        }
        if ( desc.ReportContactImpulses )
        {
            settings.mUserData = kReportImpulsesBit;
            // Coplanar manifolds of different parts would be merged into one and keep one part's ID
            // (Body::SetUseManifoldReduction): every part's contact must name its own part.
            settings.mUseManifoldReduction = false;
        }

        const JPH::EActivation activation =
             desc.Type == BodyType::Static ? JPH::EActivation::DontActivate : JPH::EActivation::Activate;
        const JPH::BodyID id = m_Impl->Bodies->CreateAndAddBody( settings, activation );
        if ( id.IsInvalid() )
            return Common::MakeError<BodyHandle>(
                 std::format( "Jolt refused the compound body: {} bodies exist, the world's limit is reached",
                              GetBodyCount() ) );
        return Common::MakeSuccess( static_cast<BodyHandle>( id.GetIndexAndSequenceNumber() ) );
    }

    Common::ResultStr<BodyHandle> PhysicsWorld::CreateBody( const BodyDesc& desc )
    {
        if ( !m_Impl )
            return Common::MakeError<BodyHandle>( "the physics world is not initialised" );
        if ( auto profiled = CheckProfile( m_Impl->Profiles, desc.Profile, "the body" ); !profiled )
            return Common::MakeError<BodyHandle>( profiled.GetError() );

        JPH::ShapeRefC shape;
        switch ( desc.Shape )
        {
            case ShapeType::Sphere:
                shape = new JPH::SphereShape( desc.Radius );
                break;
            case ShapeType::Capsule:
                shape = new JPH::CapsuleShape( desc.HalfHeight, desc.Radius );
                break;
            case ShapeType::Box:
                shape = new JPH::BoxShape( ToJolt( glm::max( desc.HalfExtents, glm::vec3( 1.0f ) ) ),
                                           kConvexRadiusCm );
                break;
            case ShapeType::Mesh:
            case ShapeType::ConvexHull:
            {
                if ( desc.Shape == ShapeType::Mesh && desc.Type == BodyType::Dynamic )
                    return Common::MakeError<BodyHandle>(
                         "a Mesh collider cannot be on a Dynamic body: Jolt's MeshShape has no volume to carry "
                         "mass (use ConvexHull, or make the body Static)" );
                if ( desc.MeshPoints.empty() )
                    return Common::MakeError<BodyHandle>( std::format(
                         "{} collider has no points: its mesh has no vertices", ShapeName( desc.Shape ) ) );
                const uint64_t key    = CookKey( desc );
                const auto     cached = m_Impl->CookedShapes.find( key );
                if ( cached != m_Impl->CookedShapes.end() )
                {
                    shape = cached->second;
                    break;
                }
                auto cooked = desc.Shape == ShapeType::Mesh ? CookTriangleMesh( desc.MeshPoints, desc.MeshIndices )
                                                            : CookConvexHull( desc.MeshPoints );
                if ( !cooked.IsSuccess() )
                    return Common::MakeError<BodyHandle>( cooked.GetError() );
                shape = cooked.GetValue();
                m_Impl->CookedShapes.emplace( key, shape );
                break;
            }
        }

        // A simple shape off the body's origin, or a capsule off Y, is the same shape moved inside the body (UE's
        // FKShapeElem Center/Rotation). Mesh and ConvexHull points already sit where they are.
        const bool simple =
             desc.Shape == ShapeType::Box || desc.Shape == ShapeType::Sphere || desc.Shape == ShapeType::Capsule;
        const bool offAxis = desc.Shape == ShapeType::Capsule && desc.Axis != CapsuleAxis::Y;
        if ( simple && ( offAxis || desc.Center != glm::vec3( 0.0f ) ) )
        {
            // Y onto X: -90 degrees about Z; Y onto Z: +90 degrees about X.
            JPH::Quat onto = JPH::Quat::sIdentity();
            if ( offAxis && desc.Axis == CapsuleAxis::X )
                onto = JPH::Quat::sRotation( JPH::Vec3::sAxisZ(), -JPH::JPH_PI * 0.5f );
            else if ( offAxis )
                onto = JPH::Quat::sRotation( JPH::Vec3::sAxisX(), JPH::JPH_PI * 0.5f );
            const JPH::RotatedTranslatedShapeSettings moved( ToJolt( desc.Center ), onto, shape );
            const JPH::ShapeSettings::ShapeResult     result = moved.Create();
            if ( result.HasError() )
                return Common::MakeError<BodyHandle>(
                     std::format( "{} collider could not be moved to its center: {}", ShapeName( desc.Shape ),
                                  result.GetError() ) );
            shape = result.Get();
        }

        const bool isStatic    = desc.Type == BodyType::Static;
        const auto motion       = desc.Type == BodyType::Dynamic     ? JPH::EMotionType::Dynamic
                                  : desc.Type == BodyType::Kinematic ? JPH::EMotionType::Kinematic
                                                                     : JPH::EMotionType::Static;
        const JPH::ObjectLayer layer        = LayerOf( desc.Profile, !isStatic );

        JPH::BodyCreationSettings settings( shape, JPH::RVec3( desc.Position.x, desc.Position.y, desc.Position.z ),
                                            ToJolt( desc.Rotation ), motion, layer );
        settings.mFriction    = desc.Friction;
        settings.mRestitution = desc.Restitution;
        // A landscape is one heightfield BODY PER TILE, and the border edges of each are active edges: a
        // ball rolling across a seam met the neighbour's edge and hopped (+0.24 cm, then sank 0.38 cm, in the
        // landscape_raycast suite). The run-time check removes that ghost contact; measured smooth to the
        // steady rolling depth. Dynamic bodies only — static and kinematic ones are never pushed by contacts.
        settings.mEnhancedInternalEdgeRemoval = desc.Type == BodyType::Dynamic;
        if ( desc.Type == BodyType::Dynamic && desc.Mass > 0.0f )
        {
            settings.mOverrideMassProperties     = JPH::EOverrideMassProperties::CalculateInertia;
            settings.mMassPropertiesOverride.mMass = desc.Mass;
        }

        const JPH::EActivation activation = isStatic ? JPH::EActivation::DontActivate : JPH::EActivation::Activate;
        const JPH::BodyID      id         = m_Impl->Bodies->CreateAndAddBody( settings, activation );
        if ( id.IsInvalid() )
            return Common::MakeError<BodyHandle>(
                 std::format( "Jolt refused the {} body: {} bodies exist, the world's limit is reached",
                              ShapeName( desc.Shape ), GetBodyCount() ) );
        return Common::MakeSuccess( static_cast<BodyHandle>( id.GetIndexAndSequenceNumber() ) );
    }

    Common::ResultStr<BodyHandle> PhysicsWorld::CreateInstancedStaticBody( const InstancedStaticBodyDesc& desc )
    {
        if ( !m_Impl )
            return Common::MakeError<BodyHandle>( "the physics world is not initialised" );
        if ( auto profiled = CheckProfile( m_Impl->Profiles, desc.Profile, "the instanced body" ); !profiled )
            return Common::MakeError<BodyHandle>( profiled.GetError() );
        if ( desc.Shape != ShapeType::Mesh && desc.Shape != ShapeType::ConvexHull )
            return Common::MakeError<BodyHandle>( std::format(
                 "an instanced body is cooked from its mesh (Mesh or ConvexHull), not a {}", ShapeName( desc.Shape ) ) );
        if ( desc.MeshPoints.empty() )
            return Common::MakeError<BodyHandle>(
                 std::format( "{} collider has no points: its mesh has no vertices", ShapeName( desc.Shape ) ) );
        if ( desc.Instances.empty() )
            return Common::MakeError<BodyHandle>( "an instanced body needs at least one instance" );

        // The one shape every child references, cooked once per content (CreateBody's cache).
        BodyDesc keyed;
        keyed.Shape       = desc.Shape;
        keyed.MeshPoints  = desc.MeshPoints;
        keyed.MeshIndices = desc.MeshIndices;
        const uint64_t key = CookKey( keyed );
        JPH::ShapeRefC source;
        if ( const auto cached = m_Impl->CookedShapes.find( key ); cached != m_Impl->CookedShapes.end() )
            source = cached->second;
        else
        {
            auto cooked = desc.Shape == ShapeType::Mesh ? CookTriangleMesh( desc.MeshPoints, desc.MeshIndices )
                                                        : CookConvexHull( desc.MeshPoints );
            if ( !cooked.IsSuccess() )
                return Common::MakeError<BodyHandle>( cooked.GetError() );
            source = cooked.GetValue();
            m_Impl->CookedShapes.emplace( key, source );
        }

        // The body stands at the instances' mean translation, so the children's offsets stay small floats even far
        // from the world origin.
        glm::dvec3 mean( 0.0 );
        for ( const glm::mat4& m : desc.Instances )
            mean += glm::dvec3( m[3] );
        const glm::vec3 origin = glm::vec3( mean / static_cast<double>( desc.Instances.size() ) );

        JPH::StaticCompoundShapeSettings compound;
        // One ScaledShape per distinct scale, shared by every instance of that scale.
        std::unordered_map<uint64_t, JPH::ShapeRefC> scaled;
        for ( size_t i = 0; i < desc.Instances.size(); ++i )
        {
            const glm::mat4& m = desc.Instances[i];
            glm::vec3 scale( glm::length( glm::vec3( m[0] ) ), glm::length( glm::vec3( m[1] ) ),
                             glm::length( glm::vec3( m[2] ) ) );
            if ( !( scale.x > 0.0f && scale.y > 0.0f && scale.z > 0.0f ) || !std::isfinite( scale.x + scale.y + scale.z ) )
                return Common::MakeError<BodyHandle>( std::format(
                     "instance {} has scale ({}, {}, {}): a collider needs a positive finite scale", i, scale.x,
                     scale.y, scale.z ) );
            glm::mat3 basis( glm::vec3( m[0] ) / scale.x, glm::vec3( m[1] ) / scale.y, glm::vec3( m[2] ) / scale.z );
            if ( glm::determinant( basis ) < 0.0f ) // a mirrored instance: the mirror is the scale's, not a rotation
            {
                scale.x  = -scale.x;
                basis[0] = -basis[0];
            }
            const glm::quat rotation = glm::normalize( glm::quat_cast( basis ) );

            JPH::ShapeRefC child = source;
            if ( glm::any( glm::greaterThan( glm::abs( scale - glm::vec3( 1.0f ) ), glm::vec3( 1e-5f ) ) ) )
            {
                const uint64_t scaleKey = HashBytes( 1469598103934665603ull, &scale, sizeof( scale ) );
                auto           found    = scaled.find( scaleKey );
                if ( found == scaled.end() )
                    found = scaled.emplace( scaleKey, JPH::ShapeRefC( new JPH::ScaledShape( source, ToJolt( scale ) ) ) )
                                 .first;
                child = found->second;
            }
            compound.AddShape( ToJolt( glm::vec3( m[3] ) - origin ), ToJolt( rotation ), child );
        }
        const JPH::ShapeSettings::ShapeResult result = compound.Create( *m_Impl->TempAllocator );
        if ( result.HasError() )
            return Common::MakeError<BodyHandle>( std::format( "Jolt refused the compound of {} instances: {}",
                                                               desc.Instances.size(), result.GetError() ) );

        JPH::BodyCreationSettings settings( result.Get(), JPH::RVec3( origin.x, origin.y, origin.z ),
                                            JPH::Quat::sIdentity(), JPH::EMotionType::Static,
                                            LayerOf( desc.Profile, false ) );
        settings.mFriction    = desc.Friction;
        settings.mRestitution = desc.Restitution;
        const JPH::BodyID id  = m_Impl->Bodies->CreateAndAddBody( settings, JPH::EActivation::DontActivate );
        if ( id.IsInvalid() )
            return Common::MakeError<BodyHandle>(
                 std::format( "Jolt refused the instanced body: {} bodies exist, the world's limit is reached",
                              GetBodyCount() ) );
        return Common::MakeSuccess( static_cast<BodyHandle>( id.GetIndexAndSequenceNumber() ) );
    }

    uint32_t PhysicsWorld::GetCookedShapeCount() const
    {
        return m_Impl ? static_cast<uint32_t>( m_Impl->CookedShapes.size() ) : 0u;
    }

    void PhysicsWorld::RemoveBody( BodyHandle handle )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        const JPH::BodyID id( handle );
        m_Impl->KinematicTargets.erase( handle );
        m_Impl->Bodies->RemoveBody( id );
        m_Impl->Bodies->DestroyBody( id );
        m_Impl->HeightFields.erase( handle );
        m_Impl->Impulses.Tiles.erase( handle );
    }

    Common::ResultStr<BodyHandle> PhysicsWorld::CreateHeightField( const HeightFieldDesc& desc )
    {
        if ( !m_Impl )
            return Common::MakeError<BodyHandle>( "the physics world is not initialised" );
        if ( auto profiled = CheckProfile( m_Impl->Profiles, desc.Profile, "the heightfield" ); !profiled )
            return Common::MakeError<BodyHandle>( profiled.GetError() );
        auto shape = BuildHeightField( desc );
        if ( !shape.IsSuccess() )
            return Common::MakeError<BodyHandle>( shape.GetError() );

        JPH::BodyCreationSettings settings(
             shape.GetValue(), JPH::RVec3( desc.Position.x, desc.Position.y, desc.Position.z ),
             JPH::Quat::sIdentity(), JPH::EMotionType::Static, LayerOf( desc.Profile, false ) );
        settings.mFriction   = desc.Friction;
        const JPH::BodyID id = m_Impl->Bodies->CreateAndAddBody( settings, JPH::EActivation::DontActivate );
        if ( id.IsInvalid() )
            return Common::MakeError<BodyHandle>(
                 std::format( "Jolt refused the heightfield body: {} bodies exist, the world's limit is reached",
                              GetBodyCount() ) );
        const BodyHandle handle      = id.GetIndexAndSequenceNumber();
        m_Impl->HeightFields[handle] = shape.GetValue();
        const float extent             = static_cast<float>( desc.SampleCount - 1u ) * desc.SpacingCm;
        m_Impl->Impulses.Tiles[handle] = { id,
                                           desc.Position.x,
                                           desc.Position.z,
                                           desc.Position.x + extent,
                                           desc.Position.z + extent,
                                           desc.SpacingCm };
        return Common::MakeSuccess( BodyHandle( handle ) );
    }

    Common::ResultStr<HeightFieldUpdate> PhysicsWorld::UpdateHeightField( BodyHandle             handle,
                                                                          const HeightFieldDesc& desc, uint32_t x0,
                                                                          uint32_t z0, uint32_t x1, uint32_t z1 )
    {
        if ( !m_Impl )
            return Common::MakeError<HeightFieldUpdate>( "the physics world is not initialised" );
        const auto found = m_Impl->HeightFields.find( handle );
        if ( found == m_Impl->HeightFields.end() )
            return Common::MakeError<HeightFieldUpdate>( std::format( "body {} is not a heightfield", handle ) );
        JPH::HeightFieldShape& shape = *found->second;
        const uint32_t         n     = desc.SampleCount;
        if ( n != shape.GetSampleCount() || desc.HeightsCm.size() != static_cast<size_t>( n ) * n )
            return Common::MakeError<HeightFieldUpdate>(
                 std::format( "heightfield {} has {} samples per side; the update carries {} and {} heights",
                              handle, shape.GetSampleCount(), n, desc.HeightsCm.size() ) );
        if ( !( x0 < x1 && z0 < z1 && x1 <= n && z1 <= n ) )
            return Common::MakeError<HeightFieldUpdate>(
                 std::format( "update rectangle [{}, {}) x [{}, {}) is empty or leaves the {}-sample grid", x0, x1,
                              z0, z1, n ) );

        const JPH::BodyID id( handle );
        const float       lowest  = shape.GetMinHeightValue();
        const float       highest = shape.GetMaxHeightValue();
        bool              inRange = true;
        for ( uint32_t z = z0; z < z1 && inRange; ++z )
            for ( uint32_t x = x0; x < x1; ++x )
            {
                const float h = desc.HeightsCm[static_cast<size_t>( z ) * n + x];
                if ( h != kHeightFieldNoCollision && ( h < lowest || h > highest ) )
                {
                    inRange = false;
                    break;
                }
            }

        HeightFieldUpdate done = HeightFieldUpdate::Patched;
        if ( inRange )
        {
            // Block-aligned, as Jolt requires; the widened samples are rewritten with the values they have.
            const uint32_t b  = kHeightFieldBlockSize;
            const uint32_t bx = x0 / b * b;
            const uint32_t bz = z0 / b * b;
            const uint32_t ex = std::min( ( x1 + b - 1u ) / b * b, n );
            const uint32_t ez = std::min( ( z1 + b - 1u ) / b * b, n );
            shape.SetHeights( bx, bz, ex - bx, ez - bz, desc.HeightsCm.data() + static_cast<size_t>( bz ) * n + bx,
                              static_cast<intptr_t>( n ), *m_Impl->TempAllocator );
            // The body's bounds are cached in the broad phase; the shape changing under it must be said.
            m_Impl->Bodies->NotifyShapeChanged( id, JPH::Vec3::sZero(), false, JPH::EActivation::DontActivate );
        }
        else
        {
            auto rebuilt = BuildHeightField( desc );
            if ( !rebuilt.IsSuccess() )
                return Common::MakeError<HeightFieldUpdate>( rebuilt.GetError() );
            m_Impl->Bodies->SetShape( id, rebuilt.GetValue(), false, JPH::EActivation::DontActivate );
            found->second = rebuilt.GetValue();
            done          = HeightFieldUpdate::Rebuilt;
        }

        // Wake what rests over the change: a sleeping body does not re-test its contacts on its own.
        const JPH::Vec3 lo( desc.Position.x + static_cast<float>( x0 ) * desc.SpacingCm,
                            desc.Position.y + found->second->GetMinHeightValue(),
                            desc.Position.z + static_cast<float>( z0 ) * desc.SpacingCm );
        const JPH::Vec3 hi( desc.Position.x + static_cast<float>( x1 - 1u ) * desc.SpacingCm,
                            desc.Position.y + found->second->GetMaxHeightValue(),
                            desc.Position.z + static_cast<float>( z1 - 1u ) * desc.SpacingCm );
        m_Impl->Bodies->ActivateBodiesInAABox( JPH::AABox( lo, hi ), {}, {} );
        return Common::MakeSuccess( HeightFieldUpdate( done ) );
    }

    std::optional<RayHit> PhysicsWorld::CastRay( const glm::vec3& origin, const glm::vec3& direction,
                                                 float maxDistance ) const
    {
        if ( !m_Impl || !( maxDistance > 0.0f ) || glm::length( direction ) == 0.0f )
            return std::nullopt;
        const glm::vec3     dir = glm::normalize( direction );
        const JPH::RRayCast ray( JPH::RVec3( origin.x, origin.y, origin.z ), ToJolt( dir * maxDistance ) );
        JPH::RayCastResult         result;
        const QueryableLayerFilter queryable( m_Impl->Profiles );
        const NotCharacterBodyFilter notCharacter;
        if ( !m_Impl->System.GetNarrowPhaseQuery().CastRay( ray, result, {}, queryable, notCharacter ) )
            return std::nullopt;
        return RayHitOf( m_Impl->System, ray, result, maxDistance );
    }

    std::optional<RayHit> PhysicsWorld::CastRay( const glm::vec3& origin, const glm::vec3& direction,
                                                 float maxDistance, CollisionChannelId traceChannel,
                                                 ERayFaces faces ) const
    {
        if ( !m_Impl || !( maxDistance > 0.0f ) || glm::length( direction ) == 0.0f )
            return std::nullopt;
        const glm::vec3     dir = glm::normalize( direction );
        const JPH::RRayCast ray( JPH::RVec3( origin.x, origin.y, origin.z ), ToJolt( dir * maxDistance ) );
        JPH::RayCastSettings settings;
        if ( faces == ERayFaces::Both )
        {
            settings.SetBackFaceMode( JPH::EBackFaceMode::CollideWithBackFaces );
            settings.mTreatConvexAsSolid = false;
        }
        JPH::ClosestHitCollisionCollector<JPH::CastRayCollector> collector;
        const ChannelBlockLayerFilter                            blocking( m_Impl->Profiles, traceChannel );
        const NotCharacterBodyFilter                             notCharacter;
        m_Impl->System.GetNarrowPhaseQuery().CastRay( ray, settings, collector, {}, blocking, notCharacter );
        if ( !collector.HadHit() )
            return std::nullopt;
        // Both: a body gone has no side (a zero normal), never a default "up" that reads as a back face.
        return RayHitOf( m_Impl->System, ray, collector.mHit, maxDistance,
                         faces == ERayFaces::Both ? glm::vec3( 0.0f ) : glm::vec3( 0.0f, 1.0f, 0.0f ) );
    }

    float PhysicsWorld::GetGravity() const
    {
        if ( !m_Impl )
            return 0.0f;
        return -m_Impl->System.GetGravity().GetY();
    }

    namespace
    {
        // The one sphere sweep both CastSphere forms run; @p layers decides which profiles it may meet.
        std::optional<RayHit> SweepSphere( JPH::PhysicsSystem& system, const glm::vec3& origin,
                                           const glm::vec3& direction, float radius, float maxDistance,
                                           const JPH::ObjectLayerFilter& layers,
                                           std::span<const BodyHandle>   ignore )
        {
            if ( !( maxDistance > 0.0f ) || !( radius > 0.0f ) || glm::length( direction ) == 0.0f )
                return std::nullopt;
            const glm::vec3                                            dir    = glm::normalize( direction );
            const JPH::RefConst<JPH::Shape>                            sphere = new JPH::SphereShape( radius );
            const JPH::RShapeCast                                      cast( sphere, JPH::Vec3::sReplicate( 1.0f ),
                                                                             JPH::RMat44::sTranslation( JPH::RVec3( origin.x, origin.y, origin.z ) ),
                                                                             ToJolt( dir * maxDistance ) );
            JPH::ShapeCastSettings                                     settings;
            JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> collector;
            const SweepBodyFilter                                      bodies( ignore );
            system.GetNarrowPhaseQuery().CastShape( cast, settings, JPH::RVec3::sZero(), collector, {}, layers,
                                                    bodies );
            if ( !collector.HadHit() )
                return std::nullopt;

            RayHit hit;
            hit.Body             = collector.mHit.mBodyID2.GetIndexAndSequenceNumber();
            hit.Distance         = glm::max( collector.mHit.mFraction, 0.0f ) * maxDistance;
            hit.Point            = ToGlm( JPH::RVec3( collector.mHit.mContactPointOn2 ) );
            const JPH::Vec3 axis = collector.mHit.mPenetrationAxis;
            if ( axis.LengthSq() > 0.0f )
                hit.Normal = ToGlm( JPH::RVec3( -axis.Normalized() ) );
            return hit;
        }
    } // namespace

    std::optional<RayHit> PhysicsWorld::CastSphere( const glm::vec3& origin, const glm::vec3& direction,
                                                    float radius, float maxDistance,
                                                    std::span<const BodyHandle> ignore ) const
    {
        if ( !m_Impl )
            return std::nullopt;
        const QueryableLayerFilter queryable( m_Impl->Profiles );
        return SweepSphere( m_Impl->System, origin, direction, radius, maxDistance, queryable, ignore );
    }

    std::optional<RayHit> PhysicsWorld::CastSphere( const glm::vec3& origin, const glm::vec3& direction,
                                                    float radius, float maxDistance,
                                                    CollisionChannelId          traceChannel,
                                                    std::span<const BodyHandle> ignore ) const
    {
        if ( !m_Impl )
            return std::nullopt;
        const ChannelBlockLayerFilter blocking( m_Impl->Profiles, traceChannel );
        return SweepSphere( m_Impl->System, origin, direction, radius, maxDistance, blocking, ignore );
    }

    bool PhysicsWorld::OverlapsSphere( const glm::vec3& center, float radius, CollisionChannelId channel ) const
    {
        if ( !m_Impl || !( radius > 0.0f ) )
            return false;
        const JPH::RefConst<JPH::Shape>                           sphere = new JPH::SphereShape( radius );
        JPH::CollideShapeSettings                                 settings;
        JPH::AnyHitCollisionCollector<JPH::CollideShapeCollector> collector;
        const ChannelBlockLayerFilter                             blocking( m_Impl->Profiles, channel );
        m_Impl->System.GetNarrowPhaseQuery().CollideShape(
             sphere, JPH::Vec3::sReplicate( 1.0f ),
             JPH::RMat44::sTranslation( JPH::RVec3( center.x, center.y, center.z ) ), settings,
             JPH::RVec3::sZero(), collector, {}, blocking, NotCharacterBodyFilter{} );
        return collector.HadHit();
    }

    bool PhysicsWorld::OverlapsCapsule( const glm::vec3& center, float radius, float halfHeight,
                                        CollisionChannelId channel ) const
    {
        if ( !m_Impl || !( radius > 0.0f ) )
            return false;
        const JPH::RefConst<JPH::Shape> capsule = new JPH::CapsuleShape( glm::max( halfHeight, 0.01f ), radius );
        JPH::CollideShapeSettings       settings;
        JPH::AnyHitCollisionCollector<JPH::CollideShapeCollector> collector;
        const ChannelBlockLayerFilter                             blocking( m_Impl->Profiles, channel );
        m_Impl->System.GetNarrowPhaseQuery().CollideShape(
             capsule, JPH::Vec3::sReplicate( 1.0f ),
             JPH::RMat44::sTranslation( JPH::RVec3( center.x, center.y, center.z ) ), settings,
             JPH::RVec3::sZero(), collector, {}, blocking, NotCharacterBodyFilter{} );
        return collector.HadHit();
    }

    glm::vec3 PhysicsWorld::GetPosition( BodyHandle handle ) const
    {
        if ( !m_Impl || handle == kInvalidBody )
            return glm::vec3( 0.0f );
        return ToGlm( m_Impl->Bodies->GetPosition( JPH::BodyID( handle ) ) );
    }

    glm::quat PhysicsWorld::GetRotation( BodyHandle handle ) const
    {
        if ( !m_Impl || handle == kInvalidBody )
            return glm::quat( 1.0f, 0.0f, 0.0f, 0.0f );
        return ToGlm( m_Impl->Bodies->GetRotation( JPH::BodyID( handle ) ) );
    }

    void PhysicsWorld::SetTransform( BodyHandle handle, const glm::vec3& position, const glm::quat& rotation )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        m_Impl->Bodies->SetPositionAndRotation( JPH::BodyID( handle ),
                                                JPH::RVec3( position.x, position.y, position.z ),
                                                ToJolt( rotation ), JPH::EActivation::Activate );
        m_Impl->PreviousPoses.erase( handle ); // a teleport is drawn where it lands, not swept to it
    }

    glm::vec3 PhysicsWorld::GetInterpolatedPosition( BodyHandle handle ) const
    {
        const glm::vec3 current = GetPosition( handle );
        if ( !m_Impl )
            return current;
        const auto previous = m_Impl->PreviousPoses.find( handle );
        if ( previous == m_Impl->PreviousPoses.end() || previous->second.Position == current )
            return current; // unmoved: exact, so an unchanged pose is no transform write
        return glm::mix( previous->second.Position, current, GetInterpolationAlpha() );
    }

    glm::quat PhysicsWorld::GetInterpolatedRotation( BodyHandle handle ) const
    {
        const glm::quat current = GetRotation( handle );
        if ( !m_Impl )
            return current;
        const auto previous = m_Impl->PreviousPoses.find( handle );
        if ( previous == m_Impl->PreviousPoses.end() || previous->second.Rotation == current )
            return current; // unmoved: exact, as GetInterpolatedPosition
        return glm::slerp( previous->second.Rotation, current, GetInterpolationAlpha() );
    }

    void PhysicsWorld::SetKinematicTarget( BodyHandle handle, const glm::vec3& position,
                                           const glm::quat& rotation )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        const JPH::BodyID id( handle );
        if ( m_Impl->Bodies->GetMotionType( id ) != JPH::EMotionType::Kinematic )
            return;
        m_Impl->KinematicTargets[handle] = { JPH::RVec3( position.x, position.y, position.z ),
                                             ToJolt( rotation ).Normalized() };
    }

    void PhysicsWorld::SetLinearVelocity( BodyHandle handle, const glm::vec3& velocity )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        m_Impl->Bodies->SetLinearVelocity( JPH::BodyID( handle ), ToJolt( velocity ) );
    }

    void PhysicsWorld::TeleportBody( BodyHandle handle, const glm::vec3& position, const glm::quat& rotation )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        SetTransform( handle, position, rotation ); // also drops the interpolation pose
        m_Impl->Bodies->SetLinearAndAngularVelocity( JPH::BodyID( handle ), JPH::Vec3::sZero(),
                                                     JPH::Vec3::sZero() );
        m_Impl->KinematicTargets.erase( handle ); // a pending MoveKinematic would drag it back
    }

    void PhysicsWorld::AddImpulse( BodyHandle handle, const glm::vec3& impulse )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        m_Impl->Bodies->AddImpulse( JPH::BodyID( handle ), ToJolt( impulse ) );
    }

    void PhysicsWorld::AddForce( BodyHandle handle, const glm::vec3& force )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        m_Impl->HoldOrApply(
             { JPH::BodyID( handle ), Impl::ForceKind::Force, ToJolt( force ), JPH::RVec3::sZero() } );
    }

    void PhysicsWorld::AddForceAtPoint( BodyHandle handle, const glm::vec3& force, const glm::vec3& point )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        m_Impl->HoldOrApply( { JPH::BodyID( handle ), Impl::ForceKind::ForceAtPoint, ToJolt( force ),
                               JPH::RVec3( point.x, point.y, point.z ) } );
    }

    void PhysicsWorld::AddTorque( BodyHandle handle, const glm::vec3& torque )
    {
        if ( !m_Impl || handle == kInvalidBody )
            return;
        m_Impl->HoldOrApply(
             { JPH::BodyID( handle ), Impl::ForceKind::Torque, ToJolt( torque ), JPH::RVec3::sZero() } );
    }

    glm::vec3 PhysicsWorld::GetLinearVelocity( BodyHandle handle ) const
    {
        if ( !m_Impl || handle == kInvalidBody )
            return glm::vec3( 0.0f );
        return ToGlm( JPH::RVec3( m_Impl->Bodies->GetLinearVelocity( JPH::BodyID( handle ) ) ) );
    }

    glm::vec3 PhysicsWorld::GetAngularVelocity( BodyHandle handle ) const
    {
        if ( !m_Impl || handle == kInvalidBody )
            return glm::vec3( 0.0f );
        return ToGlm( JPH::RVec3( m_Impl->Bodies->GetAngularVelocity( JPH::BodyID( handle ) ) ) );
    }

    glm::vec3 PhysicsWorld::GetPointVelocity( BodyHandle handle, const glm::vec3& point ) const
    {
        if ( !m_Impl || handle == kInvalidBody )
            return glm::vec3( 0.0f );
        return ToGlm( JPH::RVec3( m_Impl->Bodies->GetPointVelocity( JPH::BodyID( handle ),
                                                                    JPH::RVec3( point.x, point.y, point.z ) ) ) );
    }

    bool PhysicsWorld::IsActive( BodyHandle handle ) const
    {
        if ( !m_Impl || handle == kInvalidBody )
            return false;
        return m_Impl->Bodies->IsActive( JPH::BodyID( handle ) );
    }

    void PhysicsWorld::CollectMovingBodies( std::vector<BodyHandle>& out ) const
    {
        out.clear();
        if ( !m_Impl )
            return;
        // Outside Step (the game thread between frames' steps), so the active list is not being changed.
        const JPH::BodyID* active = m_Impl->System.GetActiveBodiesUnsafe( JPH::EBodyType::RigidBody );
        const uint32_t     count  = m_Impl->System.GetNumActiveBodies( JPH::EBodyType::RigidBody );
        out.reserve( static_cast<size_t>( count ) + m_Impl->PreviousPoses.size() );
        for ( uint32_t i = 0; i < count; ++i )
            out.push_back( active[i].GetIndexAndSequenceNumber() );
        for ( const auto& [handle, pose] : m_Impl->PreviousPoses )
            out.push_back( handle );
    }

    uint32_t PhysicsWorld::GetBodyCount() const
    {
        return m_Impl ? m_Impl->System.GetNumBodies() : 0u;
    }

    uint32_t PhysicsWorld::GetCharacterCount() const
    {
        if ( !m_Impl )
            return 0u;
        return static_cast<uint32_t>( std::count_if( m_Impl->Characters.begin(), m_Impl->Characters.end(),
                                                     []( const auto& c ) { return c != nullptr; } ) );
    }

    // ---- Character controller ----

    Common::ResultStr<CharacterHandle> PhysicsWorld::CreateCharacter( const CharacterDesc& desc )
    {
        if ( !m_Impl )
            return Common::MakeError<CharacterHandle>( "the physics world is not initialised" );
        if ( auto profiled = CheckProfile( m_Impl->Profiles, desc.Profile, "the character" ); !profiled )
            return Common::MakeError<CharacterHandle>( profiled.GetError() );

        JPH::CharacterVirtualSettings settings;
        ApplyCentimetreCharacterSettings( settings );
        settings.mShape =
             new JPH::CapsuleShape( glm::max( desc.HalfHeight, 1.0f ), glm::max( desc.Radius, 1.0f ) );
        settings.mMaxSlopeAngle = glm::radians( desc.MaxSlopeDeg );
        // Keep the contact point a little inside the capsule so the character doesn't get stuck on edges.
        settings.mSupportingVolume = JPH::Plane( JPH::Vec3::sAxisY(), -desc.Radius );
        // The inner body is what other bodies see of the character (UE: the pawn's capsule component), in the
        // character's own profile: a trigger's Overlap answer reports it, a Block answer is pushed by it.
        settings.mInnerBodyShape = settings.mShape;
        settings.mInnerBodyLayer = LayerOf( desc.Profile, true );

        JPH::Ref<JPH::CharacterVirtual> character =
             new JPH::CharacterVirtual( &settings, ToJolt( desc.Position ), JPH::Quat::sIdentity(),
                                        &m_Impl->System );
        if ( !character->GetInnerBodyID().IsInvalid() )
        {
            m_Impl->Bodies->SetUserData( character->GetInnerBodyID(), kCharacterInnerBit );
            // Jolt pairs a KINEMATIC body (the inner body is one) only with dynamic bodies unless the body says
            // otherwise, so a static Trigger volume never heard the pawn walk in: no BeginOverlap, no kill
            // zone, no button (GP1 p3). UE: the pawn's capsule generates overlaps against static volumes.
            JPH::BodyLockWrite lock( m_Impl->System.GetBodyLockInterface(), character->GetInnerBodyID() );
            if ( lock.Succeeded() )
                lock.GetBody().SetCollideKinematicVsNonDynamic( true );
        }

        // Reuse a released slot before growing. Slots used to be append-only, which was harmless while
        // characters lived as long as a Play session, and is a vector that only grows once streaming creates
        // and destroys them with every cell. Reuse is safe because a slot is released only through
        // PhysicsBodyLifetime, which resets the component's handle in the same call — nothing is left
        // holding the old number.
        auto& slots = m_Impl->Characters;
        if ( const auto freeSlot = std::find( slots.begin(), slots.end(), nullptr ); freeSlot != slots.end() )
        {
            *freeSlot                         = character;
            const auto handle                 = static_cast<CharacterHandle>( freeSlot - slots.begin() );
            m_Impl->CharacterProfiles[handle] = desc.Profile;
            if ( handle < m_Impl->PreviousCharacterPositions.size() )
                m_Impl->PreviousCharacterPositions[handle] = desc.Position; // not the slot's last tenant
            return Common::MakeSuccess( handle );
        }
        slots.push_back( character );
        m_Impl->CharacterProfiles.push_back( desc.Profile );
        m_Impl->PreviousCharacterPositions.resize( slots.size(), desc.Position );
        return Common::MakeSuccess( static_cast<CharacterHandle>( slots.size() - 1 ) );
    }

    void PhysicsWorld::RemoveCharacter( CharacterHandle handle )
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() )
            return;
        m_Impl->Characters[handle] = nullptr; // Ref release; slot kept so other handles stay valid
    }

    void PhysicsWorld::UpdateCharacter( CharacterHandle handle, const glm::vec3& velocity, float gravityCmPerS2,
                                        float dt, ECharacterContacts contacts, float followFloorCm )
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] || dt <= 0.0f )
            return;

        auto&                     character = m_Impl->Characters[handle];
        const CollisionProfileId  profile   = m_Impl->CharacterProfiles[handle];
        const BlockingLayerFilter blockedBy( m_Impl->Profiles, profile );
        character->SetLinearVelocity( ToJolt( velocity ) );
        const JPH::BodyFilter        anyBody;
        const NotCharacterBodyFilter notCharacter;
        const JPH::BodyFilter&       bodies = contacts == ECharacterContacts::WorldOnly
                                                   ? static_cast<const JPH::BodyFilter&>( notCharacter )
                                                   : anyBody;
        const auto       layers = m_Impl->System.GetDefaultBroadPhaseLayerFilter( LayerOf( profile, true ) );
        const JPH::RVec3 before = character->GetPosition();
        character->Update( dt, JPH::Vec3( 0.0f, -gravityCmPerS2, 0.0f ), layers, blockedBy, bodies, {},
                           *m_Impl->TempAllocator );
        // A walk that left its floor without rising (downhill faster than the floor press, a step down) follows
        // the floor instead of hopping off it (UE PhysWalking: FindFloor + AdjustFloorHeight; Jolt
        // ExtendedUpdate's stick-to-floor, with the caller's grounded state). A jump rises, so it never sticks.
        if ( followFloorCm > 0.0f && !character->IsSupported() &&
             static_cast<float>( ( character->GetPosition() - before ).GetY() ) <= 1.0e-6f * dt )
            character->StickToFloor( JPH::Vec3( 0.0f, -followFloorCm, 0.0f ), layers, blockedBy, bodies, {},
                                     *m_Impl->TempAllocator );
    }

    BodyHandle PhysicsWorld::GetCharacterBody( CharacterHandle handle ) const
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] )
            return kInvalidBody;
        const JPH::BodyID id = m_Impl->Characters[handle]->GetInnerBodyID();
        return id.IsInvalid() ? kInvalidBody : id.GetIndexAndSequenceNumber();
    }

    glm::vec3 PhysicsWorld::GetCharacterPosition( CharacterHandle handle ) const
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] )
            return glm::vec3( 0.0f );
        return ToGlm( m_Impl->Characters[handle]->GetPosition() );
    }

    glm::vec3 PhysicsWorld::GetInterpolatedCharacterPosition( CharacterHandle handle ) const
    {
        const glm::vec3 current = GetCharacterPosition( handle );
        if ( !m_Impl || handle >= m_Impl->PreviousCharacterPositions.size() || m_Impl->StepCount == 0 )
            return current;
        // A character that stood still in the last step answers its position EXACTLY (mix(p, p, a) is not p
        // to the last bit): an unchanged pose is then no transform write (SetLocalTransform's early-out).
        const glm::vec3& previous = m_Impl->PreviousCharacterPositions[handle];
        if ( previous == current )
            return current;
        return glm::mix( previous, current, GetInterpolationAlpha() );
    }

    bool PhysicsWorld::IsCharacterOnGround( CharacterHandle handle ) const
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] )
            return false;
        return m_Impl->Characters[handle]->GetGroundState() ==
               JPH::CharacterBase::EGroundState::OnGround;
    }

    void PhysicsWorld::SetCharacterPosition( CharacterHandle handle, const glm::vec3& position )
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] )
            return;
        m_Impl->Characters[handle]->SetPosition( ToJolt( position ) );
        if ( handle < m_Impl->PreviousCharacterPositions.size() )
            m_Impl->PreviousCharacterPositions[handle] = position; // a teleport is drawn where it lands
    }
    bool PhysicsWorld::SetCharacterCapsule( CharacterHandle handle, float radius, float halfHeight )
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] )
            return false;
        auto&                           character = m_Impl->Characters[handle];
        const JPH::RefConst<JPH::Shape> capsule =
             new JPH::CapsuleShape( glm::max( halfHeight, 1.0f ), glm::max( radius, 1.0f ) );
        const CollisionProfileId  profile = m_Impl->CharacterProfiles[handle];
        const BlockingLayerFilter blockedBy( m_Impl->Profiles, profile );
        // Jolt's own crouch sample allows the character's padding of penetration and no more.
        if ( !character->SetShape( capsule, 1.5f * character->GetCharacterPadding(),
                                   m_Impl->System.GetDefaultBroadPhaseLayerFilter( LayerOf( profile, true ) ),
                                   blockedBy, {}, {}, *m_Impl->TempAllocator ) )
            return false;
        // What other bodies see of the character changes with it.
        character->SetInnerBodyShape( capsule );
        return true;
    }
    CharacterCapsule PhysicsWorld::GetCharacterCapsule( CharacterHandle handle ) const
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] )
            return {};
        // Every character shape is a CapsuleShape: CreateCharacter and SetCharacterCapsule make no other.
        const auto* capsule = static_cast<const JPH::CapsuleShape*>( m_Impl->Characters[handle]->GetShape() );
        return { capsule->GetRadius(), capsule->GetHalfHeightOfCylinder() };
    }

    CollisionProfileId PhysicsWorld::GetCharacterProfile( CharacterHandle handle ) const
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] )
            return kNoProfile;
        return m_Impl->CharacterProfiles[handle];
    }

    void PhysicsWorld::TeleportCharacter( CharacterHandle handle, const glm::vec3& position )
    {
        if ( !m_Impl || handle >= m_Impl->Characters.size() || !m_Impl->Characters[handle] )
            return;
        SetCharacterPosition( handle, position ); // also lands the interpolation position
        m_Impl->Characters[handle]->SetLinearVelocity( JPH::Vec3::sZero() );
    }
    // ---- Ragdolls ----

    namespace
    {
        JPH::RefConst<JPH::Shape> RagdollPartShape( const RagdollPartDesc& part )
        {
            JPH::RefConst<JPH::Shape> inner;
            switch ( part.Shape )
            {
                case PhysicsBodyShape::Sphere:
                    inner = new JPH::SphereShape( part.Radius );
                    break;
                case PhysicsBodyShape::Capsule:
                    inner = new JPH::CapsuleShape( part.HalfHeight, part.Radius );
                    break;
                case PhysicsBodyShape::Box:
                {
                    // The engine's convex radius (kConvexRadiusCm), never more than half the smallest half extent.
                    const float smallest =
                         std::min( { part.HalfExtents.x, part.HalfExtents.y, part.HalfExtents.z } );
                    inner = new JPH::BoxShape( ToJolt( part.HalfExtents ),
                                               std::min( kConvexRadiusCm, 0.5f * smallest ) );
                    break;
                }
            }
            return new JPH::RotatedTranslatedShape( ToJolt( part.ShapeOffset ), ToJolt( part.ShapeRotation ),
                                                    inner );
        }

        JPH::EMotionType JoltMotion( RagdollMotion motion )
        {
            return motion == RagdollMotion::Kinematic ? JPH::EMotionType::Kinematic : JPH::EMotionType::Dynamic;
        }
    } // namespace

    Common::ResultStr<RagdollHandle> PhysicsWorld::CreateRagdoll( const RagdollDesc& desc,
                                                                  const glm::vec3&   position,
                                                                  const glm::quat& rotation, RagdollMotion motion )
    {
        if ( !m_Impl )
            return Common::MakeError<RagdollHandle>( "the physics world is not initialised" );
        if ( desc.Parts.empty() )
            return Common::MakeError<RagdollHandle>( "the ragdoll has no parts" );

        // The entity's frame is applied once, to the bodies and the constraint frames alike (component -> world).
        const auto toWorldPoint = [&]( const glm::vec3& p )
        {
            const glm::vec3 w = position + rotation * p;
            return JPH::RVec3( w.x, w.y, w.z );
        };
        const auto toWorldAxis = [&]( const glm::vec3& a ) { return ToJolt( glm::normalize( rotation * a ) ); };

        // Every part is in the engine's Ragdoll profile (UE's Ragdoll preset); Build guarantees the register has
        // it.
        const auto             ragdollProfile = m_Impl->Profiles.Resolve( EngineProfiles::kRagdoll );
        const JPH::ObjectLayer layer          = LayerOf( ragdollProfile.GetValue(), /*moving=*/true );

        JPH::Ref<JPH::RagdollSettings> settings = new JPH::RagdollSettings();
        settings->mSkeleton                     = new JPH::Skeleton();
        settings->mParts.resize( desc.Parts.size() );
        for ( size_t i = 0; i < desc.Parts.size(); ++i )
        {
            const RagdollPartDesc& part = desc.Parts[i];
            if ( part.Parent >= static_cast<int32_t>( i ) )
                return Common::MakeError<RagdollHandle>(
                     std::format( "ragdoll part '{}' names part {} as its parent, which does not precede it",
                                  part.Bone, part.Parent ) );
            settings->mSkeleton->AddJoint( part.Bone, part.Parent );

            JPH::RagdollSettings::Part& joltPart = settings->mParts[i];
            joltPart.SetShape( RagdollPartShape( part ) );
            joltPart.mPosition                     = toWorldPoint( part.Position );
            joltPart.mRotation                     = ToJolt( glm::normalize( rotation * part.Rotation ) );
            joltPart.mMotionType                   = JPH::EMotionType::Dynamic;
            joltPart.mObjectLayer                  = layer;
            joltPart.mOverrideMassProperties       = JPH::EOverrideMassProperties::CalculateInertia;
            joltPart.mMassPropertiesOverride.mMass = part.MassKg;
            joltPart.mNumPositionStepsOverride     = kRagdollPositionSolverSteps;

            if ( part.Parent >= 0 && part.HasConstraint )
            {
                const RagdollConstraintDesc&                c     = part.ToParent;
                JPH::Ref<JPH::SwingTwistConstraintSettings> joint = new JPH::SwingTwistConstraintSettings();
                joint->mSpace                                     = JPH::EConstraintSpace::WorldSpace;
                joint->mPosition1                                 = toWorldPoint( c.Position1 );
                joint->mTwistAxis1                                = toWorldAxis( c.TwistAxis1 );
                joint->mPlaneAxis1                                = toWorldAxis( c.PlaneAxis1 );
                joint->mPosition2                                 = toWorldPoint( c.Position2 );
                joint->mTwistAxis2                                = toWorldAxis( c.TwistAxis2 );
                joint->mPlaneAxis2                                = toWorldAxis( c.PlaneAxis2 );
                joint->mNormalHalfConeAngle                       = c.NormalHalfConeAngle;
                joint->mPlaneHalfConeAngle                        = c.PlaneHalfConeAngle;
                joint->mTwistMinAngle                             = c.TwistMinAngle;
                joint->mTwistMaxAngle                             = c.TwistMaxAngle;
                joint->mNumPositionStepsOverride                  = kRagdollPositionSolverSteps;
                joltPart.mToParent                                = joint;
            }
        }
        if ( !settings->Stabilize() )
            return Common::MakeError<RagdollHandle>( "Jolt could not stabilise the ragdoll's masses" );
        settings->DisableParentChildCollisions();
        settings->CalculateBodyIndexToConstraintIndex();
        settings->CalculateConstraintIndexToBodyIdxPair();

        JPH::Ref<JPH::Ragdoll> ragdoll =
             settings->CreateRagdoll( m_Impl->NextRagdollGroup++, 0u, &m_Impl->System );
        if ( ragdoll == nullptr )
            return Common::MakeError<RagdollHandle>( std::format(
                 "Jolt refused the ragdoll's {} bodies: {} bodies exist, the world's limit is reached",
                 desc.Parts.size(), GetBodyCount() ) );
        ragdoll->AddToPhysicsSystem( JPH::EActivation::Activate );

        Impl::RagdollEntry entry;
        entry.Ragdoll = ragdoll;
        for ( size_t i = 0; i < ragdoll->GetConstraintCount(); ++i )
        {
            Impl::RagdollJoint joint;
            joint.Constraint =
                 static_cast<JPH::SwingTwistConstraint*>( ragdoll->GetConstraint( static_cast<int>( i ) ) );
            // Read back in the bodies' centre-of-mass space (LocalToBodyCOM), the space the solver uses.
            const auto local =
                 JPH::StaticCast<JPH::SwingTwistConstraintSettings>( joint.Constraint->GetConstraintSettings() );
            const auto frame = []( JPH::Vec3Arg twistAxis, JPH::Vec3Arg planeAxis )
            {
                return JPH::Mat44( JPH::Vec4( twistAxis, 0.0f ), JPH::Vec4( planeAxis.Cross( twistAxis ), 0.0f ),
                                   JPH::Vec4( planeAxis, 0.0f ), JPH::Vec4( 0.0f, 0.0f, 0.0f, 1.0f ) )
                     .GetQuaternion()
                     .Normalized();
            };
            joint.ToBody1 = frame( local->mTwistAxis1, local->mPlaneAxis1 );
            joint.ToBody2 = frame( local->mTwistAxis2, local->mPlaneAxis2 );
            joint.Pivot1  = JPH::Vec3( local->mPosition1 );
            joint.Pivot2  = JPH::Vec3( local->mPosition2 );
            joint.Limits.SetSwingType( local->mSwingType );
            joint.Limits.SetLimits(
                 joint.Constraint->GetTwistMinAngle(), joint.Constraint->GetTwistMaxAngle(),
                 -joint.Constraint->GetPlaneHalfConeAngle(), joint.Constraint->GetPlaneHalfConeAngle(),
                 -joint.Constraint->GetNormalHalfConeAngle(), joint.Constraint->GetNormalHalfConeAngle() );
            entry.Joints.push_back( joint );
        }
        m_Impl->Ragdolls.push_back( std::move( entry ) );
        const auto handle = static_cast<RagdollHandle>( m_Impl->Ragdolls.size() - 1 );
        SetRagdollMotion( handle, motion );
        return Common::MakeSuccess( handle );
    }

    void PhysicsWorld::RemoveRagdoll( RagdollHandle handle )
    {
        if ( !m_Impl )
            return;
        if ( Impl::RagdollEntry* entry = m_Impl->FindRagdoll( handle ) )
        {
            entry->Ragdoll->RemoveFromPhysicsSystem();
            *entry = Impl::RagdollEntry{}; // the last Ref: ~Ragdoll destroys the bodies and constraints
        }
    }

    uint32_t PhysicsWorld::GetRagdollCount() const
    {
        if ( !m_Impl )
            return 0u;
        return static_cast<uint32_t>( std::count_if( m_Impl->Ragdolls.begin(), m_Impl->Ragdolls.end(),
                                                     []( const auto& r ) { return r.Ragdoll != nullptr; } ) );
    }

    void PhysicsWorld::SetRagdollMotion( RagdollHandle handle, RagdollMotion motion )
    {
        Impl::RagdollEntry* entry = m_Impl ? m_Impl->FindRagdoll( handle ) : nullptr;
        if ( entry == nullptr )
            return;
        entry->Motion = motion;
        for ( const JPH::BodyID& id : entry->Ragdoll->GetBodyIDs() )
            m_Impl->Bodies->SetMotionType( id, JoltMotion( motion ), JPH::EActivation::Activate );
    }

    RagdollMotion PhysicsWorld::GetRagdollMotion( RagdollHandle handle ) const
    {
        const Impl::RagdollEntry* entry = m_Impl ? m_Impl->FindRagdoll( handle ) : nullptr;
        return entry != nullptr ? entry->Motion : RagdollMotion::Simulated;
    }

    void PhysicsWorld::SetRagdollPose( RagdollHandle handle, std::span<const RagdollPartTransform> parts )
    {
        Impl::RagdollEntry* entry = m_Impl ? m_Impl->FindRagdoll( handle ) : nullptr;
        if ( entry == nullptr || parts.size() != entry->Ragdoll->GetBodyCount() )
            return;
        for ( size_t i = 0; i < parts.size(); ++i )
        {
            const JPH::BodyID id = entry->Ragdoll->GetBodyID( static_cast<int>( i ) );
            m_Impl->Bodies->SetPositionAndRotation(
                 id, JPH::RVec3( parts[i].Position.x, parts[i].Position.y, parts[i].Position.z ),
                 ToJolt( parts[i].Rotation ), JPH::EActivation::Activate );
            m_Impl->Bodies->SetLinearAndAngularVelocity( id, JPH::Vec3::sZero(), JPH::Vec3::sZero() );
        }
        entry->Ragdoll->ResetWarmStart();
    }

    void PhysicsWorld::SetRagdollTarget( RagdollHandle handle, std::span<const RagdollPartTransform> parts )
    {
        Impl::RagdollEntry* entry = m_Impl ? m_Impl->FindRagdoll( handle ) : nullptr;
        if ( entry == nullptr || parts.size() != entry->Ragdoll->GetBodyCount() )
            return;
        entry->Target.assign( parts.begin(), parts.end() );
    }

    void PhysicsWorld::GetRagdollPose( RagdollHandle handle, std::vector<RagdollPartTransform>& out ) const
    {
        out.clear();
        const Impl::RagdollEntry* entry = m_Impl ? m_Impl->FindRagdoll( handle ) : nullptr;
        if ( entry == nullptr )
            return;
        out.resize( entry->Ragdoll->GetBodyCount() );
        for ( size_t i = 0; i < out.size(); ++i )
        {
            JPH::RVec3 p;
            JPH::Quat  q;
            m_Impl->Bodies->GetPositionAndRotation( entry->Ragdoll->GetBodyID( static_cast<int>( i ) ), p, q );
            out[i].Position = ToGlm( p );
            out[i].Rotation = ToGlm( q );
        }
    }

    BodyHandle PhysicsWorld::GetRagdollPartBody( RagdollHandle handle, uint32_t part ) const
    {
        const Impl::RagdollEntry* entry = m_Impl ? m_Impl->FindRagdoll( handle ) : nullptr;
        if ( entry == nullptr || part >= entry->Ragdoll->GetBodyCount() )
            return kInvalidBody;
        return entry->Ragdoll->GetBodyID( static_cast<int>( part ) ).GetIndexAndSequenceNumber();
    }
} // namespace Desert::Physics
