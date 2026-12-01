#pragma once

#include <Engine/Graphic/Systems/Scene/Deferred/SSAOLayout.hpp>

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>

#include <array>
#include <cstdint>

namespace Desert::Graphic::System
{
    // The GTAO compute pass's parameter block (SSAO.shader's SSAOUB), built on the CPU once per frame and uploaded
    // as a graph buffer (SSAORenderer::UploadUniforms). Header-only and free of the renderer; the
    // block itself (SSAOUBData) is declared in SSAOLayout.hpp.
    struct SSAOUniforms
    {
        // What one GTAO dispatch is asked: its view, its target and the search (UE FGTAOShaderParameters).
        struct Inputs
        {
            glm::mat4  InvJitteredViewProjection{ 1.0f }; // ViewFrame::InvJitteredViewProjection
            glm::mat4  View{ 1.0f };                      // ViewFrame::View
            glm::mat4  Projection{ 1.0f };                // ViewFrame::Projection (unjittered)
            glm::uvec2 TargetSize{ 1u, 1u };
            // SceneResources::ViewNoiseFrame: the slice rotation and step offset cycle on it. The view's temporal
            // method resolves that per-frame rotation (UE converges it with GTAOTemporalFilter before the composite;
            // here the temporal AA after it does); a view without history passes 0, a fixed rotation and offset.
            uint64_t   NoiseFrame     = 0;
            float      WorldRadius    = 0.0f; // cm (UE r.GTAO.FalloffEnd)
            float      ThicknessBlend = 0.0f; // UE r.GTAO.ThicknessBlend, before UE's remap
            int        TapsPerDirection = 0;
            int        Angles           = 0; // UE r.GTAO.NumAngles
        };

        // Ported from UE 5.8 Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.cpp
        // GetGTAOShaderParameters (440-481): the six-step slice rotation, the step offset that advances once per
        // six frames, the thickness remap 1 - t^2 clamped to [0, 0.99].
        [[nodiscard]] static SSAOUBData Make( const Inputs& in )
        {
            constexpr std::array<float, 6> kRotationsDegrees = { 60.0f, 300.0f, 180.0f, 240.0f, 120.0f, 0.0f };
            constexpr std::array<float, 4> kOffsets          = { 0.1f, 0.6f, 0.35f, 0.85f };
            // Half the degrees in radians: a slice direction covers PI, not 2 PI (UE: Rots * PI / 360).
            const float rotation =
                 kRotationsDegrees[in.NoiseFrame % kRotationsDegrees.size()] * ( glm::pi<float>() / 360.0f );
            const float thickness = glm::clamp( 1.0f - ( in.ThicknessBlend * in.ThicknessBlend ), 0.0f, 0.99f );
            const glm::vec2 size  = glm::max( glm::vec2( in.TargetSize ), glm::vec2( 1.0f ) );
            // Pixels one centimetre spans at view depth 1: half the target height times the focal scale.
            const float pixelsPerUnit = 0.5f * size.y * glm::abs( in.Projection[1][1] );

            SSAOUBData data{};
            data.InvJitteredViewProjection = in.InvJitteredViewProjection;
            data.WorldToView               = in.View;
            data.Target                    = glm::vec4( size, 1.0f / size );
            data.Horizon =
                 glm::vec4( in.WorldRadius, thickness, static_cast<float>( in.TapsPerDirection ), pixelsPerUnit );
            data.Temporal =
                 glm::vec4( glm::cos( rotation ), glm::sin( rotation ),
                            kOffsets[( in.NoiseFrame / kRotationsDegrees.size() ) % kOffsets.size()] * 0.25f,
                            static_cast<float>( glm::max( in.Angles, 1 ) ) );
            return data;
        }
    };
} // namespace Desert::Graphic::System
