#pragma once

// PAWN CONTROL (NAMAQ-PAWN). The view a player aims - control rotation - is separate from where the pawn's body
// faces. UE keeps it on the PlayerController (AController::ControlRotation); a controller entity is optional here,
// so the one owner is the pawn root: ControlRotationComponent, transient (never serialized), emplaced by the
// character step for every entity with a CharacterControllerComponent, seeded from the entity yaw at spawn.
//
// Writers: input (Lua addYaw / addCameraPitch through CharacterLibrary). Readers: the movement basis
// (PhysicsECSSystem::StepCharacters), the spring arm (SpringArmData::UsePawnControlRotation), PawnProbe.
// Conventions: radians; yaw 0 faces -Z, positive yaw turns towards -X (the engine's entity yaw, measured
// FIELD_Barn spawn walk 1802 -> 716 along -Z at yaw 0); pitch positive looks up.

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

namespace Desert::Physics
{
    class PhysicsWorld;
}

namespace Desert::Gameplay
{
    struct ControlRotationComponent
    {
        float Yaw      = 0.0f;
        float Pitch    = 0.0f;
        float PitchMin = -1.4835299f; ///< -85 degrees (UE PlayerCameraManager ViewPitchMin -89.9; ours keeps the arm off the pole)
        float PitchMax = 1.4835299f;  ///< +85 degrees
    };

    inline void AddControlYaw( ControlRotationComponent& c, float radians )
    {
        c.Yaw = std::remainder( c.Yaw + radians, 6.2831853f );
    }

    inline void AddControlPitch( ControlRotationComponent& c, float radians )
    {
        c.Pitch = std::clamp( c.Pitch + radians, c.PitchMin, c.PitchMax );
    }

    /// The ground-plane forward of the control yaw: the movement basis (never the camera view matrix, which
    /// degenerates at the pitch limits).
    [[nodiscard]] inline glm::vec3 ControlForwardFlat( const ControlRotationComponent& c )
    {
        return { -std::sin( c.Yaw ), 0.0f, -std::cos( c.Yaw ) };
    }

    /// The ground-plane right of the control yaw (forward x up).
    [[nodiscard]] inline glm::vec3 ControlRightFlat( const ControlRotationComponent& c )
    {
        return { std::cos( c.Yaw ), 0.0f, -std::sin( c.Yaw ) };
    }

    /// Wheel zoom: adds @p deltaCm to the target length of the first SpringArm child of @p pawn, clamped to the
    /// arm's [MinArmLength, MaxArmLength]; the arm eases to it. Implemented in ECS/System/SpringArm.cpp.
    void AddArmZoom( entt::registry& registry, entt::entity pawn, float deltaCm );
} // namespace Desert::Gameplay

namespace Desert::PawnProbe
{
    /// Once per frame after SpringArm::UpdateAll (PhysicsECSSystem): accumulates, for the local pawn, since the
    /// last Report - camera inside geometry (a Camera-channel sphere overlap of the near-plane corner radius at
    /// the camera, or the camera inside the pawn's own capsule while its mesh is drawn), the largest per-frame
    /// control yaw/pitch step beyond the step input asked for, arm length pops, peak height above the last
    /// take-off, horizontal speed, blocked frames (move input held, speed < 50 cm/s), and the landing drop below
    /// the spawn point. Implemented in ECS/System/PawnProbe.cpp.
    void Sample( entt::registry& registry, const Physics::PhysicsWorld& world, float dt );

    /// Prints «[PawnProbe] <tag> spawndrop=.. speed=.. apex=.. armpop=.. lookexcess=.. blocked=.. inside=..» to
    /// the log (the line frames_metric.py pawn:<key> reads for frame <tag>), returns it, and resets the window.
    /// Lua: PawnProbe.report(tag).
    std::string Report( entt::registry& registry, std::string_view tag );
} // namespace Desert::PawnProbe
