// PawnProbe (NAMAQ-PAWN, contract Gameplay/PawnControl.hpp): the numbers acceptance reads for the local pawn and
// its camera, sampled once per frame after SpringArm::UpdateAll and printed per scenario frame by Report.
//
// The local pawn: the one entity with a CharacterControllerComponent, an EnhancedInputPlayerComponent (the
// local player's input contexts, Pawn_Player root) and a ControlRotationComponent. None or several is a refusal
// that reaches the log and the report line; a measure that was not taken is left out of the line, so
// frames_metric.py refuses it instead of reading a zero nobody measured.
//
// Keys (cm, cm/s, degrees, frame counts):
//   spawndrop   capsule centre at the first sample minus its height at the first frame on the ground (kept).
//   speed       horizontal speed of the drawn capsule, smoothed over kSpeedSmoothingS.
//   apex        the largest height above the last take-off (the last grounded centre) in the window.
//   armpop      frames whose arm length (zoom, or the release after a pull-in) closed its whole remaining gap
//               of more than kPopCm in one frame: a jump instead of an ease. The pull-in is instant by design.
//   lookexcess  the largest per-frame step of the view beyond the control rotation's own step (the camera
//               follows the aim), or of the body's yaw while no move input is held (the pawn does not spin
//               with the mouse), above kLookNoiseDeg.
//   blocked     frames with move input held and a horizontal speed below kBlockedSpeedCmS.
//   inside      frames whose camera, as a sphere of its near-plane corner radius, overlaps a body that blocks
//               the Camera channel, or whose camera point is inside the pawn's own capsule while a mesh of the
//               pawn is still drawn (the view is the mesh's inside; SpringArm::UpdateAll hides it there).
//   groundangle the steepest floor under the grounded pawn in the window.
//   blockername what the capsule's side above its step height, swept along the move direction, met on the last frame the pawn was held back
//               (move input held, speed under kHeldBackFraction of the speed the move asked), or none.

#include <Engine/Gameplay/PawnControl.hpp>

#include <Common/Core/Logger.hpp>
#include <Engine/ECS/CameraComponent.hpp>
#include <Engine/ECS/Entity.hpp>
#include <Engine/ECS/SpringArmComponent.hpp>
#include <Engine/ECS/System/SpringArm.hpp>
#include <Engine/ECS/TagComponent.hpp>
#include <Engine/Input/EnhancedInputPlayerComponent.hpp>
#include <Engine/Physics/CharacterControllerComponent.hpp>
#include <Engine/Physics/RigidBodyComponent.hpp>
#include <PhysicsCore/CollisionProfiles.hpp>
#include <PhysicsCore/PhysicsWorld.hpp>

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <optional>

namespace Desert::PawnProbe
{
    namespace
    {
        constexpr float kMoveHeld          = 0.1f;  ///< |MoveInput| above this is move input held
        constexpr float kBlockedSpeedCmS   = 50.0f; ///< contract: blocked = move held and slower than this
        constexpr float kHeldBackFraction  = 0.9f;  ///< held back: slower than this share of the asked speed
        constexpr float kBlockerReachCm    = 20.0f; ///< how far ahead of the capsule the blocker sweep looks
        constexpr float kBlockerRadiusFrac = 0.9f;  ///< the blocker sweep's sphere, a share of the capsule radius
        constexpr float kPopCm             = 5.0f;  ///< a length step at most this long is never a pop
        constexpr float kPopClosedFraction = 0.95f; ///< a step closing this share of its gap at once is a pop
        constexpr float kSpeedSmoothingS   = 0.25f; ///< the speed's exponential time constant
        constexpr float kLookNoiseDeg      = 0.05f; ///< float noise of a rotation read back through euler angles
        constexpr float kIdleSettleS       = 0.1f;  ///< the drawn body's last turn step (one physics step behind)

        struct ProbeWindow
        {
            uint32_t             Inside        = 0;
            uint32_t             InsideSamples = 0;
            float                LookExcessDeg = 0.0f;
            uint32_t             LookSamples   = 0;
            uint32_t             ArmPops       = 0;
            uint32_t             ArmSamples    = 0;
            uint32_t             Blocked       = 0;
            std::optional<float> ApexCm;
            std::optional<float> GroundAngleDeg;
            std::string          BlockerName;
        };

        // Per world (the registry's context): two worlds in one process probe their own pawns.
        struct ProbeState
        {
            entt::entity Pawn = entt::null;
            std::string  Refusal;        // why no pawn is probed; logged once per text
            std::string  InsideRefusal;  // why inside is not measured; logged once per text

            bool      HasPrevious     = false;
            glm::vec3 PreviousCentre  = { 0.0f, 0.0f, 0.0f };
            float     PreviousBodyYaw = 0.0f;

            bool      HasViewOffset      = false;
            glm::quat PreviousViewOffset = { 1.0f, 0.0f, 0.0f, 0.0f }; // control^-1 * view

            bool  HasArmPrevious     = false;
            float PreviousArmLength  = 0.0f;
            float PreviousZoomLength = 0.0f;
            bool  PreviousPulledIn   = false;

            std::optional<float> SpawnY;
            std::optional<float> SpawnDrop;
            bool                 HasStood    = false;
            float                LastGroundY = 0.0f;
            std::optional<float> TakeOffY;

            float SpeedCmS = 0.0f;
            float IdleS    = 0.0f; // how long no move input has been held

            ProbeWindow Window;
        };

        entt::entity FindLocalPawn( entt::registry& registry, std::string& refusal )
        {
            auto pawns = registry.view<ECS::CharacterControllerComponent, ECS::EnhancedInputPlayerComponent,
                                       Gameplay::ControlRotationComponent>();
            entt::entity found = entt::null;
            std::size_t  count = 0;
            for ( const entt::entity pawn : pawns )
            {
                found = pawn;
                ++count;
            }
            if ( count == 1 )
                return found;
            refusal = count == 0
                           ? std::string( "no entity has a CharacterController, an EnhancedInputPlayer and a "
                                          "control rotation (no local pawn in Play)" )
                           : std::format( "{} entities have a CharacterController, an EnhancedInputPlayer and "
                                          "a control rotation; the local pawn is not one of them alone",
                                          count );
            return entt::null;
        }

        float BodyYawOf( const glm::mat4& world )
        {
            const glm::vec3 forward = -glm::vec3( world[2] );
            return std::atan2( -forward.x, -forward.z );
        }

        float AngleBetweenDeg( const glm::quat& a, const glm::quat& b )
        {
            const float cosHalf = std::clamp( std::abs( glm::dot( a, b ) ), 0.0f, 1.0f );
            return glm::degrees( 2.0f * std::acos( cosHalf ) );
        }

        // The name of the entity whose rigid body is @p body, or body#<id> for a body no entity names (a
        // landscape, a foliage compound).
        std::string BodyName( entt::registry& registry, Physics::BodyHandle body )
        {
            auto bodies = registry.view<ECS::RigidBodyComponent>();
            for ( const entt::entity entity : bodies )
                if ( bodies.get<ECS::RigidBodyComponent>( entity ).RuntimeBody == body )
                {
                    const auto* tag = registry.try_get<ECS::TagComponent>( entity );
                    if ( tag != nullptr && !tag->Tag.empty() )
                    {
                        std::string name = tag->Tag;
                        std::replace( name.begin(), name.end(), ' ', '_' );
                        return name;
                    }
                }
            return std::format( "body#{}", body );
        }

        std::optional<Physics::CollisionChannelId> PawnChannelOf( const Physics::PhysicsWorld& world )
        {
            const Physics::CollisionProfiles& profiles = world.GetCollisionProfiles();
            const auto                        pawn     = profiles.Resolve( Physics::EngineProfiles::kPawn );
            if ( !pawn.IsSuccess() )
                return std::nullopt;
            return profiles.ObjectChannelOf( pawn.GetValue() );
        }

        void SampleArm( ProbeState& s, entt::registry& registry, const Physics::PhysicsWorld& world,
                        entt::entity pawn, const Gameplay::ControlRotationComponent& control )
        {
            const entt::entity armEntity = ECS::SpringArm::FindArm( registry, pawn );
            if ( armEntity == entt::null )
                return;
            const ECS::SpringArmComponent& arm = registry.get<ECS::SpringArmComponent>( armEntity );
            if ( !arm.HasSolved )
                return;

            if ( s.HasArmPrevious )
            {
                ++s.Window.ArmSamples;
                const float growth = arm.CurrentArmLength - s.PreviousArmLength;
                const float gap    = arm.DesiredArmLength - s.PreviousArmLength;
                if ( s.PreviousPulledIn && growth > kPopCm && growth >= kPopClosedFraction * gap )
                    ++s.Window.ArmPops; // the release snapped out
                const float zoomStep = std::abs( arm.ZoomLength - s.PreviousZoomLength );
                const float zoomGap  = std::abs( ECS::SpringArm::ZoomGoal( arm ) - s.PreviousZoomLength );
                if ( zoomStep > kPopCm && zoomStep >= kPopClosedFraction * zoomGap )
                    ++s.Window.ArmPops; // the zoom jumped
            }
            s.HasArmPrevious     = true;
            s.PreviousArmLength  = arm.CurrentArmLength;
            s.PreviousZoomLength = arm.ZoomLength;
            s.PreviousPulledIn   = arm.PulledIn;

            const entt::entity camera = ECS::SpringArm::FindArmCamera( registry, armEntity );
            if ( camera == entt::null )
                return;
            const glm::mat4 cameraWorld = ECS::Entity( camera, registry ).GetWorldTransform();

            const glm::quat aim    = ECS::SpringArm::ControlRotationQuat( control );
            const glm::quat offset = glm::inverse( aim ) * ECS::SpringArm::WorldRotationOf( cameraWorld );
            if ( s.HasViewOffset )
            {
                ++s.Window.LookSamples;
                s.Window.LookExcessDeg = std::max(
                     s.Window.LookExcessDeg, AngleBetweenDeg( offset, s.PreviousViewOffset ) - kLookNoiseDeg );
            }
            s.HasViewOffset      = true;
            s.PreviousViewOffset = offset;

            const auto radius =
                 ECS::SpringArm::NearPlaneCornerDistance( registry.get<ECS::CameraComponent>( camera ) );
            if ( !radius.IsSuccess() )
            {
                const std::string refusal = "the near-plane corner radius: " + radius.GetError();
                if ( s.InsideRefusal != refusal )
                    LOG_ERROR( "[PawnProbe] inside is not measured: {}", refusal );
                s.InsideRefusal = refusal;
                return;
            }
            const auto channel =
                 world.GetCollisionProfiles().ResolveChannel( Physics::EngineTraceChannels::kCamera );
            if ( !channel.IsSuccess() )
            {
                const std::string refusal = "the Camera channel: " + channel.GetError();
                if ( s.InsideRefusal != refusal )
                    LOG_ERROR( "[PawnProbe] inside is not measured: {}", refusal );
                s.InsideRefusal = refusal;
                return;
            }
            ++s.Window.InsideSamples;
            const glm::vec3 cameraAt( cameraWorld[3] );
            const bool      inWorld = world.OverlapsSphere( cameraAt, radius.GetValue(), channel.GetValue() );
            const bool      inOwnDrawnPawn = ECS::SpringArm::InsideOwnerCapsule( registry, pawn, world, cameraAt ) &&
                                        ECS::SpringArm::OwnerMeshDrawn( registry, pawn );
            if ( inWorld || inOwnDrawnPawn )
                ++s.Window.Inside;
        }
    } // namespace

    void Sample( entt::registry& registry, const Physics::PhysicsWorld& world, float dt )
    {
        ProbeState& s = registry.ctx_or_set<ProbeState>();

        std::string        refusal;
        const entt::entity pawn = FindLocalPawn( registry, refusal );
        if ( pawn != s.Pawn )
        {
            const std::string logged = s.Refusal;
            s                        = ProbeState{};
            s.Pawn                   = pawn;
            s.Refusal                = logged;
        }
        if ( pawn == entt::null )
        {
            if ( s.Refusal != refusal )
                LOG_WARN( "[PawnProbe] no local pawn probed: {}", refusal );
            s.Refusal = refusal;
            return;
        }
        const auto& cc = registry.get<ECS::CharacterControllerComponent>( pawn );
        if ( cc.RuntimeCharacter == Physics::kInvalidCharacter || !( dt > 0.0f ) )
            return;
        const Gameplay::ControlRotationComponent& control =
             registry.get<Gameplay::ControlRotationComponent>( pawn );

        const glm::vec3 centre    = world.GetInterpolatedCharacterPosition( cc.RuntimeCharacter );
        const glm::mat4 pawnWorld = ECS::Entity( pawn, registry ).GetWorldTransform();
        const float     bodyYaw   = BodyYawOf( pawnWorld );
        const bool      moveHeld  = glm::length( cc.MoveInput ) > kMoveHeld;

        // Spawn: the first sample is where the pawn appeared; the first grounded frame is where it landed.
        if ( !s.SpawnY )
            s.SpawnY = centre.y;
        if ( !s.SpawnDrop && cc.OnGround )
            s.SpawnDrop = std::max( 0.0f, *s.SpawnY - centre.y );

        // Apex: the height above the last grounded centre while in the air.
        if ( cc.OnGround )
        {
            s.HasStood    = true;
            s.LastGroundY = centre.y;
            s.TakeOffY.reset();
        }
        else if ( s.HasStood )
        {
            if ( !s.TakeOffY )
                s.TakeOffY = s.LastGroundY;
            s.Window.ApexCm = std::max( s.Window.ApexCm.value_or( 0.0f ), centre.y - *s.TakeOffY );
        }

        const std::optional<Physics::CollisionChannelId> pawnChannel = PawnChannelOf( world );
        if ( cc.OnGround && pawnChannel )
            if ( const auto floor = world.CastRay( centre, glm::vec3( 0.0f, -1.0f, 0.0f ),
                                                   cc.Data.Height * 0.5f + cc.Data.MaxStepHeight, *pawnChannel ) )
            {
                const float angle       = glm::degrees( std::acos( std::clamp( floor->Normal.y, -1.0f, 1.0f ) ) );
                s.Window.GroundAngleDeg = std::max( s.Window.GroundAngleDeg.value_or( 0.0f ), angle );
            }

        if ( s.HasPrevious )
        {
            const float frameSpeed =
                 glm::length( glm::vec2( centre.x - s.PreviousCentre.x, centre.z - s.PreviousCentre.z ) ) / dt;
            s.SpeedCmS += ( frameSpeed - s.SpeedCmS ) * ( 1.0f - std::exp( -dt / kSpeedSmoothingS ) );

            if ( moveHeld )
            {
                if ( frameSpeed < kBlockedSpeedCmS )
                    ++s.Window.Blocked;
                if ( ( frameSpeed < kBlockedSpeedCmS || frameSpeed < kHeldBackFraction * cc.CurrentSpeed ) &&
                     pawnChannel )
                {
                    const glm::vec3 wish = Gameplay::ControlRightFlat( control ) * cc.MoveInput.x +
                                           Gameplay::ControlForwardFlat( control ) * cc.MoveInput.y;
                    // The capsule's side above the step height, as a stack of spheres: whatever the pawn cannot
                    // step over, from a knee-high rock to a wall, is met by one of them (a waist-high sweep alone
                    // passed over boulder_01, 84 cm tall, in scn-1209-084143). The nearest hit is the blocker.
                    const float sweepRadius = cc.Data.Radius * kBlockerRadiusFrac;
                    const float reach       = cc.Data.Radius * ( 1.0f - kBlockerRadiusFrac ) + kBlockerReachCm;
                    const float feetY       = centre.y - cc.Data.Height * 0.5f;
                    const float lowestY     = feetY + cc.Data.MaxStepHeight + sweepRadius;
                    const float highestY    = std::max( lowestY, centre.y + cc.Data.Height * 0.5f - sweepRadius );
                    std::optional<Physics::RayHit> nearest;
                    for ( float y = lowestY;; y = std::min( y + sweepRadius, highestY ) )
                    {
                        const auto hit = world.CastSphere( glm::vec3( centre.x, y, centre.z ), wish, sweepRadius,
                                                           reach, *pawnChannel );
                        if ( hit && ( !nearest || hit->Distance < nearest->Distance ) )
                            nearest = hit;
                        if ( y >= highestY )
                            break;
                    }
                    s.Window.BlockerName = nearest ? BodyName( registry, nearest->Body ) : std::string( "none" );
                }
            }
            else if ( s.IdleS > kIdleSettleS )
            {
                // The body keeps its yaw while no move input is held: any turn is the mouse spinning the pawn.
                const float step =
                     glm::degrees( std::abs( std::remainder( bodyYaw - s.PreviousBodyYaw, 6.2831853f ) ) );
                ++s.Window.LookSamples;
                s.Window.LookExcessDeg = std::max( s.Window.LookExcessDeg, step - kLookNoiseDeg );
            }
        }
        s.IdleS           = moveHeld ? 0.0f : s.IdleS + dt;
        s.HasPrevious     = true;
        s.PreviousCentre  = centre;
        s.PreviousBodyYaw = bodyYaw;

        SampleArm( s, registry, world, pawn, control );
    }

    std::string Report( entt::registry& registry, std::string_view tag )
    {
        ProbeState* s = registry.try_ctx<ProbeState>();
        std::string line;
        if ( s == nullptr )
            line = std::format( "[PawnProbe] {} refused: PawnProbe::Sample has not run in this world", tag );
        else if ( s->Pawn == entt::null )
            line = std::format( "[PawnProbe] {} refused: {}", tag, s->Refusal );
        else
        {
            const ProbeWindow& w = s->Window;
            line                 = std::format( "[PawnProbe] {}", tag );
            if ( s->SpawnDrop )
                line += std::format( " spawndrop={:.1f}", *s->SpawnDrop );
            if ( s->HasPrevious )
                line += std::format( " speed={:.1f}", s->SpeedCmS );
            if ( w.ApexCm )
                line += std::format( " apex={:.1f}", *w.ApexCm );
            if ( w.ArmSamples > 0 )
                line += std::format( " armpop={}", w.ArmPops );
            if ( w.LookSamples > 0 )
                line += std::format( " lookexcess={:.2f}", std::max( 0.0f, w.LookExcessDeg ) );
            if ( s->HasPrevious )
                line += std::format( " blocked={}", w.Blocked );
            if ( w.InsideSamples > 0 )
                line += std::format( " inside={}", w.Inside );
            if ( w.GroundAngleDeg )
                line += std::format( " groundangle={:.1f}", *w.GroundAngleDeg );
            if ( s->HasPrevious )
                line += std::format( " blockername={}", w.BlockerName.empty() ? "none" : w.BlockerName );
            s->Window = ProbeWindow{};
        }
        LOG_INFO( "{}", line );
        return line;
    }
} // namespace Desert::PawnProbe
