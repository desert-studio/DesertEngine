#pragma once

// The path tracer's water records (NG-PT-REF package A): one PathTracingWaterRecord per water body whose surface is
// in the TLAS, the medium PathTracer.shader carries behind it (Common/PathTracingWater.glslh). Record i is named by
// the scene row kPathTracingWaterRowFirst + i: the custom index the water module gives that body's surface instance
// (Water/WaterRayTracing.hpp), so the caller hands the bodies in the same order as their primitives. Each body is
// any value with the water material's coefficients as the material states them (1/m) - the engine names no water
// type (the Water module sits above it; Water::WaterBodyMedium satisfies the concept); the conversion to 1/cm
// happens here, once (kPerMetreToPerCm).

#include <Engine/Graphic/Systems/Scene/PathTracing/PathTracingMedia.hpp>

#include <Common/Core/ResultStr.hpp>

#include <glm/glm.hpp>

#include <bit>
#include <concepts>
#include <cstdint>
#include <ranges>
#include <string>

namespace Desert::Graphic::PathTracing
{
    template <typename T>
    concept PathTracingWaterBodyMedium = requires( const T& body ) {
        { body.AbsorptionPerMetre } -> std::convertible_to<glm::vec3>;
        { body.ScatteringPerMetre } -> std::convertible_to<glm::vec3>;
        { body.PhaseG } -> std::convertible_to<float>;
        { body.Ior } -> std::convertible_to<float>;
    };

    // Fills inputs.Water.Bodies and inputs.Uniforms.Counts.z, and folds every record into inputs.Hash (a changed
    // body restarts the accumulation through FrameInputs::SceneHash). More bodies than the row range names
    // (kPathTracingMaxWaterBodies) is an error, and the inputs keep no water then.
    template <std::ranges::sized_range Bodies>
        requires PathTracingWaterBodyMedium<std::ranges::range_value_t<Bodies>>
    [[nodiscard]] Common::BoolResultStr GatherPathTracingWater( const Bodies& bodies, PathTracingMediaInputs& inputs )
    {
        inputs.Water.Bodies.clear();
        inputs.Uniforms.Counts.z = 0u;
        if ( std::ranges::size( bodies ) > kPathTracingMaxWaterBodies )
            return Common::MakeError( "GatherPathTracingWater: " + std::to_string( std::ranges::size( bodies ) ) +
                                      " water bodies, the path tracer's rows name at most " +
                                      std::to_string( kPathTracingMaxWaterBodies ) );
        inputs.Water.Bodies.reserve( std::ranges::size( bodies ) );
        uint64_t   hash = inputs.Hash;
        const auto mix  = [&hash]( const uint64_t value )
        { hash ^= value + 0x9E3779B97F4A7C15ull + ( hash << 6 ) + ( hash >> 2 ); };
        for ( const auto& body : bodies )
        {
            const uint32_t         row = kPathTracingWaterRowFirst + static_cast<uint32_t>( inputs.Water.Bodies.size() );
            PathTracingWaterRecord record;
            record.SigmaA_PhaseG = glm::vec4( glm::vec3( body.AbsorptionPerMetre ) * kPerMetreToPerCm, body.PhaseG );
            record.SigmaS_Ior    = glm::vec4( glm::vec3( body.ScatteringPerMetre ) * kPerMetreToPerCm, body.Ior );
            record.Instance      = glm::uvec4( row, 0u, 0u, 0u );
            inputs.Water.Bodies.push_back( record );
            for ( int c = 0; c < 4; ++c )
            {
                mix( std::bit_cast<uint32_t>( record.SigmaA_PhaseG[c] ) );
                mix( std::bit_cast<uint32_t>( record.SigmaS_Ior[c] ) );
            }
            mix( row );
        }
        inputs.Uniforms.Counts.z = static_cast<uint32_t>( inputs.Water.Bodies.size() );
        inputs.Hash              = hash;
        return Common::MakeSuccess( true );
    }
} // namespace Desert::Graphic::PathTracing
