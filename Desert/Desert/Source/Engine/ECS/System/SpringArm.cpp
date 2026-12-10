#include <Engine/ECS/System/SpringArm.hpp>

#include <Common/Core/Logger.hpp>
#include <Engine/Core/Camera.hpp>
#include <Engine/ECS/Entity.hpp>
#include <Engine/ECS/CameraComponent.hpp>
#include <Engine/ECS/EntityVisibility.hpp>
#include <Engine/ECS/RelationshipComponent.hpp>
#include <Engine/ECS/SkinnedMeshComponent.hpp>
#include <Engine/ECS/SpringArmComponent.hpp>
#include <Engine/ECS/StaticMeshComponent.hpp>
#include <Engine/ECS/TransformComponent.hpp>
#include <Engine/Physics/CharacterControllerComponent.hpp>

#ifndef GLM_ENABLE_EXPERIMENTAL
#define GLM_ENABLE_EXPERIMENTAL
#endif
#include <glm/gtx/euler_angles.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

namespace Desert::ECS::SpringArm
{
    namespace
    {
        // A release closer than this to the unobstructed length is finished: the next frame takes the length.
        constexpr float kReleaseSettledCm = 0.5f;

        // UE FMath::FInterpTo: @p current closes clamp(dt * speed, 0, 1) of its distance to @p target; a speed of
        // 0 or less arrives at once.
        float InterpTo( float current, float target, float dt, float speed )
        {
            if ( speed <= 0.0f )
                return target;
            return current + ( target - current ) * std::clamp( dt * speed, 0.0f, 1.0f );
        }

        // The arm's probe channel in @p world's register; a name the register lacks is logged once per name.
        std::optional<Physics::CollisionChannelId> ProbeChannelOf( SpringArmComponent&          arm,
                                                                   const Physics::PhysicsWorld& world )
        {
            auto channel = world.GetCollisionProfiles().ResolveChannel( arm.Data.ProbeChannel );
            if ( channel.IsSuccess() )
            {
                arm.RefusedProbeChannel.clear();
                return channel.GetValue();
            }
            if ( arm.RefusedProbeChannel != arm.Data.ProbeChannel )
            {
                arm.RefusedProbeChannel = arm.Data.ProbeChannel;
                LOG_ERROR( "[SpringArm] Probe Channel '{}' refused, the arm does not sweep: {}",
                           arm.Data.ProbeChannel, channel.GetError() );
            }
            return std::nullopt;
        }

        // The control rotation of the nearest ancestor of @p entity that has one (the pawn root), or null.
        const Gameplay::ControlRotationComponent* FindControlRotation( const entt::registry& registry,
                                                                       entt::entity          entity )
        {
            for ( entt::entity at = entity; at != entt::null; )
            {
                const auto* relation = registry.try_get<RelationshipComponent>( at );
                at                   = relation != nullptr ? relation->Parent : entt::entity( entt::null );
                if ( at != entt::null )
                    if ( const auto* control = registry.try_get<Gameplay::ControlRotationComponent>( at ) )
                        return control;
            }
            return nullptr;
        }

        // TransformComponent's euler (x, y, z) for @p rotation: glm::quat(euler) is Rz * Ry * Rx, so the angles
        // come from the ZYX decomposition, whose third angle is derived from the first two - the triple always
        // rebuilds @p rotation, also where glm::eulerAngles' independent atan2s disagree (a yaw of +-90 degrees).
        glm::vec3 TransformEulerOf( const glm::quat& rotation )
        {
            float z = 0.0f, y = 0.0f, x = 0.0f;
            glm::extractEulerAngleZYX( glm::mat4_cast( rotation ), z, y, x );
            return { x, y, z };
        }

        // Calls @p visit for every StaticMesh or SkinnedMesh entity at or under @p root (the pawn's drawn parts).
        template <typename Visit>
        void ForEachMeshUnder( const entt::registry& registry, entt::entity root, Visit& visit )
        {
            if ( !registry.valid( root ) )
                return;
            if ( registry.has<StaticMeshComponent>( root ) || registry.has<SkinnedMeshComponent>( root ) )
                visit( root );
            if ( const auto* relation = registry.try_get<RelationshipComponent>( root ) )
                for ( const entt::entity child : relation->Children )
                    ForEachMeshUnder( registry, child, visit );
        }
    } // namespace

    glm::quat WorldRotationOf( const glm::mat4& world )
    {
        const glm::mat3 basis( glm::normalize( glm::vec3( world[0] ) ), glm::normalize( glm::vec3( world[1] ) ),
                               glm::normalize( glm::vec3( world[2] ) ) );
        return glm::quat_cast( basis );
    }

    float ZoomGoal( const SpringArmComponent& arm )
    {
        return arm.ZoomTarget.value_or( arm.Data.TargetArmLength );
    }

    Common::ResultStr<float> NearPlaneCornerDistance( const CameraComponent& camera )
    {
        if ( !camera.Camera )
            return Common::MakeError<float>( "the camera is not the view Play draws through" );
        const std::optional<float> aspect = camera.Camera->GetViewportAspect();
        if ( !aspect )
            return Common::MakeError<float>( "the viewport it is drawn into has no size yet" );
        const float halfHeight = camera.Data.Near * std::tan( glm::radians( camera.Data.FOV ) * 0.5f );
        const float halfWidth  = halfHeight * *aspect;
        return Common::MakeSuccess(
             std::sqrt( camera.Data.Near * camera.Data.Near + halfHeight * halfHeight + halfWidth * halfWidth ) );
    }

    glm::quat ControlRotationQuat( const Gameplay::ControlRotationComponent& control )
    {
        return glm::angleAxis( control.Yaw, glm::vec3( 0.0f, 1.0f, 0.0f ) ) *
               glm::angleAxis( control.Pitch, glm::vec3( 1.0f, 0.0f, 0.0f ) );
    }

    entt::entity FindArm( const entt::registry& registry, entt::entity root )
    {
        if ( !registry.valid( root ) )
            return entt::null;
        if ( registry.has<SpringArmComponent>( root ) )
            return root;
        if ( const auto* relation = registry.try_get<RelationshipComponent>( root ) )
            for ( const entt::entity child : relation->Children )
                if ( const entt::entity arm = FindArm( registry, child ); arm != entt::null )
                    return arm;
        return entt::null;
    }

    entt::entity FindArmCamera( const entt::registry& registry, entt::entity arm )
    {
        const auto* relation = registry.try_get<RelationshipComponent>( arm );
        if ( relation == nullptr )
            return entt::null;
        for ( const entt::entity child : relation->Children )
            if ( registry.has<CameraComponent>( child ) && registry.has<TransformComponent>( child ) )
                return child;
        return entt::null;
    }

    entt::entity FindArmOwner( const entt::registry& registry, entt::entity arm )
    {
        for ( entt::entity at = arm; at != entt::null; )
        {
            const auto* relation = registry.try_get<RelationshipComponent>( at );
            at                   = relation != nullptr ? relation->Parent : entt::entity( entt::null );
            if ( at != entt::null && registry.has<CharacterControllerComponent>( at ) )
                return at;
        }
        return entt::null;
    }

    bool InsideOwnerCapsule( const entt::registry& registry, entt::entity owner, const Physics::PhysicsWorld& world,
                             const glm::vec3& point )
    {
        const auto* cc        = registry.try_get<CharacterControllerComponent>( owner );
        const auto* transform = registry.try_get<TransformComponent>( owner );
        if ( cc == nullptr || transform == nullptr || cc->RuntimeCharacter == Physics::kInvalidCharacter )
            return false;
        const Physics::CharacterCapsule capsule = world.GetCharacterCapsule( cc->RuntimeCharacter );
        if ( !( capsule.Radius > 0.0f ) )
            return false;
        // The drawn capsule's centre (PlaceDrawnCharacter puts the pawn entity there), its axis world up.
        const glm::vec3 centre( transform->GetWorldTransform()[3] );
        const float     along = std::clamp( point.y - centre.y, -capsule.HalfHeight, capsule.HalfHeight );
        const glm::vec3 apart = point - ( centre + glm::vec3( 0.0f, along, 0.0f ) );
        return glm::dot( apart, apart ) < capsule.Radius * capsule.Radius;
    }

    bool OwnerMeshDrawn( const entt::registry& registry, entt::entity owner )
    {
        bool drawn = false;
        auto visit = [&registry, &drawn]( entt::entity mesh ) { drawn = drawn || !IsHidden( registry, mesh ); };
        ForEachMeshUnder( registry, owner, visit );
        return drawn;
    }

    ArmSolve Solve( SpringArmComponent& arm, const glm::vec3& origin, const glm::quat& rotation, float dt,
                    const Physics::PhysicsWorld* world, float nearCornerCm )
    {
        const SpringArmData& data      = arm.Data;
        const bool           hadSolved = arm.HasSolved;

        // The wheel zoom: the unobstructed length eases to its goal (the first frame starts there).
        arm.ZoomLength =
             hadSolved ? InterpTo( arm.ZoomLength, ZoomGoal( arm ), dt, data.ZoomInterpSpeed ) : ZoomGoal( arm );

        // UE bEnableCameraLag: VInterpTo of the arm's origin toward where it should be.
        glm::vec3 armOrigin = origin;
        if ( data.EnableCameraLag && hadSolved && data.CameraLagSpeed > 0.0f )
            armOrigin = arm.LaggedOrigin +
                        ( origin - arm.LaggedOrigin ) * glm::clamp( dt * data.CameraLagSpeed, 0.0f, 1.0f );
        arm.LaggedOrigin = armOrigin;
        arm.HasSolved    = true;

        const glm::vec3 desired =
             armOrigin + rotation * glm::vec3( 0.0f, 0.0f, arm.ZoomLength ) + rotation * data.SocketOffset;
        const glm::vec3 path    = desired - origin;
        const float     pathLen = glm::length( path );

        ArmSolve out;
        float    reach = pathLen; // how far the camera may go this frame along the path
        if ( data.DoCollisionTest && world != nullptr && pathLen > 1e-3f )
        {
            const float radius =
                 std::max( data.ProbeSize, nearCornerCm > 0.0f ? nearCornerCm + kNearCornerSkinCm : 0.0f );
            if ( radius > 0.0f )
                if ( const auto channel = ProbeChannelOf( arm, *world ) )
                    if ( const auto hit = world->CastSphere( origin, path, radius, pathLen, *channel ) )
                    {
                        reach       = hit->Distance;
                        out.Blocked = true;
                    }
        }

        // Pull in at once (never a frame inside the wall); a camera that was held short eases back out.
        float length = reach;
        if ( hadSolved && arm.PulledIn && reach > arm.CurrentArmLength )
            length = InterpTo( arm.CurrentArmLength, reach, dt, data.ReleaseInterpSpeed );

        out.CameraPosition   = pathLen > 1e-3f ? origin + path / pathLen * length : desired;
        out.ArmLength        = glm::length( out.CameraPosition - origin );
        arm.DesiredArmLength = pathLen;
        arm.CurrentArmLength = out.ArmLength;
        arm.PulledIn         = out.ArmLength < pathLen - kReleaseSettledCm;
        return out;
    }

    void UpdateAll( entt::registry& registry, const Physics::PhysicsWorld* world, float dt, entt::entity viewCamera )
    {
        // The pawn the view camera's arm hangs from, when that camera ends this update inside its capsule.
        entt::entity hiddenOwner = entt::null;

        auto arms = registry.view<SpringArmComponent>();
        for ( const entt::entity entity : arms )
        {
            SpringArmComponent& arm = arms.get<SpringArmComponent>( entity );

            // UE bUsePawnControlRotation: the arm's world rotation is the pawn's control rotation, written as the
            // arm entity's local rotation under its parent so the camera child turns with it.
            if ( arm.Data.UsePawnControlRotation && registry.has<TransformComponent>( entity ) )
                if ( const auto* control = FindControlRotation( registry, entity ) )
                {
                    const glm::quat parent = WorldRotationOf( ParentWorldTransform( registry, entity ) );
                    const glm::quat local  = glm::inverse( parent ) * ControlRotationQuat( *control );
                    ECS::SetLocalRotation( registry, entity, TransformEulerOf( local ) );
                }

            const glm::mat4    armWorld = Entity( entity, registry ).GetWorldTransform();
            const entt::entity camera   = FindArmCamera( registry, entity );
            // A camera without a near plane on screen (not the view, or before the viewport's first size) sweeps
            // Probe Size alone: there is nothing of it to clip yet.
            float nearCorner = 0.0f;
            if ( camera != entt::null )
                if ( const auto corner = NearPlaneCornerDistance( registry.get<CameraComponent>( camera ) );
                     corner.IsSuccess() )
                    nearCorner = corner.GetValue();
            const ArmSolve solve =
                 Solve( arm, glm::vec3( armWorld[3] ), WorldRotationOf( armWorld ), dt, world, nearCorner );

            if ( !registry.has<RelationshipComponent>( entity ) )
                continue;
            const glm::vec3 local( glm::inverse( armWorld ) * glm::vec4( solve.CameraPosition, 1.0f ) );
            for ( const entt::entity child : registry.get<RelationshipComponent>( entity ).Children )
                if ( registry.has<CameraComponent>( child ) && registry.has<TransformComponent>( child ) )
                    ECS::SetLocalTranslation( registry, child, local );

            // Only the arm the view is drawn through hides its pawn: another pawn's camera inside its own
            // capsule sees nothing on screen.
            const auto* viewRelation =
                 registry.valid( viewCamera ) ? registry.try_get<RelationshipComponent>( viewCamera ) : nullptr;
            if ( viewRelation == nullptr || viewRelation->Parent != entity || world == nullptr )
                continue;
            if ( const entt::entity owner = FindArmOwner( registry, entity );
                 owner != entt::null && InsideOwnerCapsule( registry, owner, *world, solve.CameraPosition ) )
                hiddenOwner = owner;
        }

        // UE Lyra OnCameraPenetratingTarget: a view camera the walls pulled in inside its pawn's own capsule
        // would see the mesh from inside; the pawn's meshes hide until it leaves. Every other carrier is
        // cleared (a pawn the view left, an arm or a camera destroyed while inside); the tag is written only on
        // a change, so a steady frame fires no render-state signal.
        std::vector<entt::entity> hide;
        auto                      collect = [&hide]( entt::entity mesh ) { hide.push_back( mesh ); };
        if ( hiddenOwner != entt::null )
            ForEachMeshUnder( registry, hiddenOwner, collect );
        std::vector<entt::entity> shown;
        for ( const entt::entity carrier : registry.view<HiddenFromOwnCameraComponent>() )
            if ( std::find( hide.begin(), hide.end(), carrier ) == hide.end() )
                shown.push_back( carrier );
        for ( const entt::entity carrier : shown )
            registry.remove<HiddenFromOwnCameraComponent>( carrier );
        for ( const entt::entity mesh : hide )
            if ( !registry.has<HiddenFromOwnCameraComponent>( mesh ) )
                registry.emplace<HiddenFromOwnCameraComponent>( mesh );
    }
} // namespace Desert::ECS::SpringArm

namespace Desert::Gameplay
{
    void AddArmZoom( entt::registry& registry, entt::entity pawn, float deltaCm )
    {
        const entt::entity armEntity = ECS::SpringArm::FindArm( registry, pawn );
        if ( armEntity == entt::null )
        {
            LOG_WARN( "[SpringArm] AddArmZoom: entity {} has no SpringArm at or under it; zoom of {:.0f} cm not "
                      "applied",
                      static_cast<uint32_t>( pawn ), deltaCm );
            return;
        }
        ECS::SpringArmComponent& arm  = registry.get<ECS::SpringArmComponent>( armEntity );
        const float              low  = arm.Data.MinArmLength;
        const float              high = std::max( low, arm.Data.MaxArmLength );
        const float              from = std::clamp( ECS::SpringArm::ZoomGoal( arm ), low, high );
        arm.ZoomTarget                = std::clamp( from + deltaCm, low, high );
    }
} // namespace Desert::Gameplay
