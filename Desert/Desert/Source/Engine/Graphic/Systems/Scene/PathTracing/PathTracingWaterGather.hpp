#pragma once

// The path tracer's water records (NG-PT-REF package A): one PathTracingWaterRecord per water surface instance of
// the TLAS, the medium PathTracer.shader carries behind it (Common/PathTracingWater.glslh). The caller hands each
// body's material coefficients as the water material states them (1/m) and the TLAS instance index its surface was
// given; the conversion to 1/cm happens here, once (kPerMetreToPerCm).

#include <Engine/Graphic/Systems/Scene/PathTracing/PathTracingMedia.hpp>

#include <glm/glm.hpp>

#include <bit>
#include <cstdint>
#include <span>

namespace Desert::Graphic::PathTracing
{
    struct PathTracingWaterBody
    {
        glm::vec3 AbsorptionPerMetre{ 0.0f };
        glm::vec3 ScatteringPerMetre{ 0.0f };
        float     PhaseG       = 0.0f;
        float     Ior          = 1.333f;
        uint32_t  TlasInstance = 0u;
    };

    // Fills inputs.Water.Bodies and inputs.Uniforms.Counts.z, and folds every record into inputs.Hash (a changed
    // body restarts the accumulation through FrameInputs::SceneHash).
    inline void GatherPathTracingWater( const std::span<const PathTracingWaterBody> bodies,
                                        PathTracingMediaInputs&                     inputs )
    {
        inputs.Water.Bodies.clear();
        inputs.Water.Bodies.reserve( bodies.size() );
        uint64_t   hash = inputs.Hash;
        const auto mix  = [&hash]( const uint64_t value )
        { hash ^= value + 0x9E3779B97F4A7C15ull + ( hash << 6 ) + ( hash >> 2 ); };
        for ( const PathTracingWaterBody& body : bodies )
        {
            PathTracingWaterRecord record;
            record.SigmaA_PhaseG = glm::vec4( body.AbsorptionPerMetre * kPerMetreToPerCm, body.PhaseG );
            record.SigmaS_Ior    = glm::vec4( body.ScatteringPerMetre * kPerMetreToPerCm, body.Ior );
            record.Instance      = glm::uvec4( body.TlasInstance, 0u, 0u, 0u );
            inputs.Water.Bodies.push_back( record );
            for ( int c = 0; c < 4; ++c )
            {
                mix( std::bit_cast<uint32_t>( record.SigmaA_PhaseG[c] ) );
                mix( std::bit_cast<uint32_t>( record.SigmaS_Ior[c] ) );
            }
            mix( record.Instance.x );
        }
        inputs.Uniforms.Counts.z = static_cast<uint32_t>( inputs.Water.Bodies.size() );
        inputs.Hash              = hash;
    }
} // namespace Desert::Graphic::PathTracing
