#pragma once
#include <PhysicsCore/PhysicsWorld.hpp>

#include <Common/Core/Entt.hpp>
#include <Common/Core/ResultStr.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <Engine/ECS/SpringArmComponent.hpp>
#include <Engine/Gameplay/PawnControl.hpp>

// UE USpringArmComponent::UpdateDesiredArmLocation (GP2a): where the arm's camera goes this frame. Device-free:
// the solve needs a PhysicsWorld only for the probe sweep (Desert/Tests/Engine/CharacterMovement drives it).
namespace Desert::ECS
{
    struct CameraComponent;
}

namespace Desert::ECS::SpringArm
{
    struct ArmSolve
    {
        glm::vec3 CameraPosition = { 0.0f, 0.0f, 0.0f }; // world space
        float     ArmLength      = 0.0f;                 // origin to camera, after the pull-in and its release
        bool      Blocked        = false;                // the probe met something this frame
    };

    /// The sweep keeps this much beyond the near-plane corner distance, so a camera resting against a wall never
    /// reads as inside it to PawnProbe's overlap of exactly the corner radius (a resting sweep TOUCHES the wall).
    inline constexpr float kNearCornerSkinCm = 1.0f;

    /**
     * @brief The camera's world position for an arm hanging from @p origin with world @p rotation: the zoom
     * length (eased towards ZoomGoal at Zoom Interp Speed) along the arm's +Z plus Socket Offset in arm space,
     * from the (lagged, when Enable Camera Lag) origin. With Do Collision Test a sphere of max(Probe Size,
     * @p nearCornerCm + kNearCornerSkinCm) is swept on the Probe Channel from the UNLAGGED origin: the camera is
     * pulled in to the first hit at once and eases back out at Release Interp Speed. @p nearCornerCm is the
     * camera child's NearPlaneCornerDistance, 0 where it has none (Probe Size alone).
     * Updates @p arm's transient state. @p world may be null (no sweep).
     */
    ArmSolve Solve( SpringArmComponent& arm, const glm::vec3& origin, const glm::quat& rotation, float dt,
                    const Physics::PhysicsWorld* world, float nearCornerCm = 0.0f );

    /// What the length eases to: the wheel's ZoomTarget, or TargetArmLength until the first zoom.
    [[nodiscard]] float ZoomGoal( const SpringArmComponent& arm );

    /// The distance from the camera to a corner of its near plane (vertical FOV, Near, the aspect of the viewport
    /// it was last projected for): the smallest sphere around the camera that holds the whole near plane. An error
    /// naming why for a camera nothing has been drawn through yet (Core::Scene hands the view target's component
    /// the camera Play draws through) or whose viewport has no size: it has no near plane on screen to clip.
    [[nodiscard]] Common::ResultStr<float> NearPlaneCornerDistance( const CameraComponent& camera );

    /// The world rotation of control rotation @p control: yaw about +Y, then pitch about the yawed +X; its -Z is
    /// the aim (Gameplay/PawnControl.hpp conventions), its +Z the arm's back.
    [[nodiscard]] glm::quat ControlRotationQuat( const Gameplay::ControlRotationComponent& control );

    /// The rotation of world transform @p world, its scale divided out.
    [[nodiscard]] glm::quat WorldRotationOf( const glm::mat4& world );

    /// The first SpringArmComponent entity at or under @p root (depth first), entt::null when none.
    [[nodiscard]] entt::entity FindArm( const entt::registry& registry, entt::entity root );

    /// The first child of @p arm with a CameraComponent and a TransformComponent (the arm's camera), or null.
    [[nodiscard]] entt::entity FindArmCamera( const entt::registry& registry, entt::entity arm );

    /// The pawn @p arm hangs from: the nearest ancestor of @p arm with a CharacterControllerComponent, or null.
    [[nodiscard]] entt::entity FindArmOwner( const entt::registry& registry, entt::entity arm );

    /// Whether @p point lies inside the upright capsule @p world holds for @p owner's character (its radius and
    /// cylinder half-height now, crouched or standing), centred where @p owner is drawn. False for an owner
    /// without a CharacterControllerComponent or without a character in @p world: there is no capsule to be in.
    [[nodiscard]] bool InsideOwnerCapsule( const entt::registry& registry, entt::entity owner,
                                           const Physics::PhysicsWorld& world, const glm::vec3& point );

    /// Whether any StaticMesh or SkinnedMesh entity at or under @p owner is drawn (ECS::IsHidden false).
    [[nodiscard]] bool OwnerMeshDrawn( const entt::registry& registry, entt::entity owner );

    /// Every SpringArmComponent of @p registry: with Use Pawn Control Rotation and a ControlRotationComponent on
    /// an ancestor, the arm entity's world rotation becomes the control rotation (UE: the arm's absolute
    /// rotation); solved from its world transform, and each child with a CameraComponent placed at the solved
    /// position (its local translation in the arm's space). @p viewCamera is the camera entity Play draws through
    /// (Core::Scene::GetViewTarget; entt::null for none): while it is an arm's camera inside that arm's pawn's
    /// capsule (InsideOwnerCapsule) every mesh entity under the pawn carries ECS::HiddenFromOwnCameraComponent
    /// (UE Lyra OnCameraPenetratingTarget hides the character); every other carrier loses it the same update.
    void UpdateAll( entt::registry& registry, const Physics::PhysicsWorld* world, float dt,
                    entt::entity viewCamera );
} // namespace Desert::ECS::SpringArm
