#pragma once

#include <Common/Core/Entt.hpp>

#include <Common/Core/AssetHandle.hpp>
#include <Common/Core/UUID.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifndef GLM_ENABLE_EXPERIMENTAL
#define GLM_ENABLE_EXPERIMENTAL
#endif
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/quaternion.hpp>

#include <CoreReflection/ReflectionMacros.hpp>
#include <PhysicsCore/CollisionProfiles.hpp>

namespace Desert::ECS
{
    // UE USpringArmComponent: on a child entity of the pawn. Its rotation is the pawn's control rotation
    // (Gameplay::ControlRotationComponent on the nearest ancestor that has one) when Use Pawn Control Rotation,
    // else its own transform's. Each frame PhysicsECSSystem places the arm's CAMERA child the arm length behind
    // the arm's origin (along the arm's +Z, the camera's back) plus SocketOffset in arm space; with Do Collision
    // Test a sphere - Probe Size, never smaller than the camera's near-plane corner distance - is swept on the
    // Probe Channel from the origin to that point: the camera is pulled in to the first hit at once and eases
    // back out at Release Interp Speed when the obstacle is gone. The wheel zoom (Gameplay::AddArmZoom) moves a
    // target inside [Min Arm Length, Max Arm Length] that the length eases to at Zoom Interp Speed. Camera Lag
    // smooths the ORIGIN the arm hangs from (UE bEnableCameraLag), never the collision. The solve is
    // ECS/System/SpringArm.cpp.
    struct SpringArmData
    {
        REFLECT()

        PROPERTY( DisplayName( "Target Arm Length" ), Category( "Camera" ), Range( 0.0f, 5000.0f ), Length,
                  Summary )
        float TargetArmLength = 300.0f;

        // Arm-space offset of the camera at the arm's end (UE SocketOffset): (0, 60, 0) lifts it over the head.
        PROPERTY( DisplayName( "Socket Offset" ), Category( "Camera" ), Length )
        glm::vec3 SocketOffset = { 0.0f, 0.0f, 0.0f };

        // UE bUsePawnControlRotation: the arm takes the pawn's control rotation (the player's aim) as its world
        // rotation, so the camera orbits the pawn with the mouse while the body turns to its movement. On by
        // default: every look input of the engine writes the control rotation (CharacterLibrary addYaw /
        // addCameraPitch); an arm that keeps its own authored rotation turns it off.
        PROPERTY( DisplayName( "Use Pawn Control Rotation" ), Category( "Camera" ) )
        bool UsePawnControlRotation = true;

        // The wheel zoom's range: Gameplay::AddArmZoom clamps the zoom target into [Min, Max].
        PROPERTY( DisplayName( "Min Arm Length" ), Category( "Zoom" ), Range( 0.0f, 5000.0f ), Length )
        float MinArmLength = 150.0f;

        PROPERTY( DisplayName( "Max Arm Length" ), Category( "Zoom" ), Range( 0.0f, 5000.0f ), Length )
        float MaxArmLength = 800.0f;

        // UE FInterpTo speed of the length towards the zoom target (0: at once).
        PROPERTY( DisplayName( "Zoom Interp Speed" ), Category( "Zoom" ), Range( 0.0f, 100.0f ) )
        float ZoomInterpSpeed = 10.0f;

        PROPERTY( DisplayName( "Do Collision Test" ), Category( "Camera Collision" ) )
        bool DoCollisionTest = true;

        // Radius of the swept probe sphere (UE ProbeSize): how far the camera keeps from the wall it meets.
        PROPERTY( DisplayName( "Probe Size" ), Category( "Camera Collision" ), Range( 0.0f, 200.0f ), Length )
        float ProbeSize = 12.0f;

        // The trace channel of the probe (UE ProbeChannel, ECC_Camera): only bodies whose collision profile
        // BLOCKS it pull the camera in (Config/CollisionProfiles.json; pawns and triggers ignore Camera). A name
        // the project's register lacks is refused in the log and the arm does not sweep.
        PROPERTY( DisplayName( "Probe Channel" ), Category( "Camera Collision" ) )
        std::string ProbeChannel = std::string( Physics::EngineTraceChannels::kCamera );

        // UE FInterpTo speed of the camera going back out once the obstacle is gone (0: at once); the pull-in is
        // always at once, so the camera is never inside the wall for a frame.
        PROPERTY( DisplayName( "Release Interp Speed" ), Category( "Camera Collision" ), Range( 0.0f, 100.0f ) )
        float ReleaseInterpSpeed = 8.0f;

        PROPERTY( DisplayName( "Enable Camera Lag" ), Category( "Lag" ) )
        bool EnableCameraLag = false;

        // UE CameraLagSpeed: the origin closes this fraction of its distance per second (VInterpTo).
        PROPERTY( DisplayName( "Camera Lag Speed" ), Category( "Lag" ), Range( 0.0f, 1000.0f ) )
        float CameraLagSpeed = 10.0f;
    };

    struct SpringArmComponent
    {
        COMPONENT( Key( "SpringArm" ), Block( Data ), Run( ActorsAndUI ) )
        SpringArmData Data;

        // Transient (Play only), the arm's state between frames; valid once HasSolved.
        glm::vec3 LaggedOrigin     = { 0.0f, 0.0f, 0.0f }; // the origin after Camera Lag
        bool      HasSolved        = false;
        float     ZoomLength       = 0.0f; // the unobstructed length, eased towards SpringArm::ZoomGoal
        float     DesiredArmLength = 0.0f; // origin to the unobstructed camera point (zoom length and socket)
        float     CurrentArmLength = 0.0f; // origin to the camera, after the pull-in and its release
        bool      PulledIn         = false; // CurrentArmLength is short of DesiredArmLength (blocked or easing out)
        // The wheel zoom's target, set by Gameplay::AddArmZoom inside [MinArmLength, MaxArmLength]; none until
        // the first zoom, when the length follows TargetArmLength as authored.
        std::optional<float> ZoomTarget;
        // The probe channel name last refused in the log, so a missing channel is reported once, not per frame.
        std::string RefusedProbeChannel;
    };
} // namespace Desert::ECS
