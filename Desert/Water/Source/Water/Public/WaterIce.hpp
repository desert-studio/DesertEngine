#pragma once
// CONTRACT (WATER-NEXTGEN): the ice of one water body. Authoring data (serialized inside WaterBodyData, package A),
// the sample both the query (A) and the renderer (B) derive from it, and the ONE mask function CPU and shader agree
// on (the shader twin: Editor/Resources/Shaders/Water/WaterInteractionContract.glslh WaterIceSample).
#include <CoreReflection/ReflectionMacros.hpp>

#include <glm/glm.hpp>

#include <cstdint>

namespace Desert::Water
{
    // Reflected (the pattern of AI::Perception::SightConfig): WaterBodyData::Ice is a nested reflected block; an
    // unreflected struct would be a null type link the serializer skips. `uint32_t` is spelled bare for the header tool.
    struct WaterIceData
    {
        REFLECT()

        PROPERTY( DisplayName( "Coverage" ), Category( "Ice" ), Range( 0.0f, 1.0f ),
                  Tooltip( "0 = open water (no ice anywhere), 1 = a closed sheet; between - ice grows from the shore "
                           "and breaks into floes. Animated by gameplay / sequencer." ) )
        float Coverage = 0.0f;

        PROPERTY( DisplayName( "Thickness" ), Category( "Ice" ), Length, Range( 1.0f, 1000.0f ),
                  Tooltip( "Of the sheet and of every floe." ) )
        float ThicknessCm = 20.0f;

        PROPERTY( DisplayName( "Floe Size" ), Category( "Ice" ), Length, Range( 1.0f, 100000.0f ),
                  Tooltip( "The side of one floe cell." ) )
        float FloeSizeCm = 400.0f;

        PROPERTY( DisplayName( "Shore Bias" ), Category( "Ice" ), Length, Range( 1.0f, 1.0e6f ),
                  Tooltip( "Ice grows from the shore: full bias at the shoreline, none this far out." ) )
        float ShoreBiasCm = 3000.0f;

        PROPERTY( DisplayName( "Seed" ), Category( "Ice" ), Range( 0, 16777215 ),
                  Tooltip( "Which cells freeze first. At most 2^24 - 1: it travels to the shader in a float." ) )
        uint32_t Seed = 1;
    };

    struct WaterIceSample
    {
        float     Mask        = 0.0f; // 0 water, 1 ice
        float     ThicknessCm = 0.0f; // 0 where Mask is 0
        glm::vec2 FloeCentreXZ{ 0.0f }; // the cell centre: a floe heaves and tilts as one plate sampled there
    };

    // THE cell draw, 0 <= u < 1, exact in float (24 bits). The shader twin is WaterIceCellUnit in
    // Editor/Resources/Shaders/Water/WaterInteractionContract.glslh: the same lines, the same wrap, bit for bit.
    // Both sides CALL these two; nobody writes a second hash.
    [[nodiscard]] constexpr float WaterIceCellUnit( const std::int32_t cellX, const std::int32_t cellZ,
                                                    const std::uint32_t seed ) noexcept
    {
        const std::uint32_t v =
            ( static_cast<std::uint32_t>( cellX ) * 73856093u ) ^ ( static_cast<std::uint32_t>( cellZ ) * 19349663u );
        const std::uint32_t state = v * 747796405u + 2891336453u;
        const std::uint32_t word  = ( ( state >> ( ( state >> 28u ) + 4u ) ) ^ state ) * 277803737u;
        const std::uint32_t hash  = ( ( word >> 22u ) ^ word ) ^ ( seed * 2654435769u );
        return static_cast<float>( hash >> 8u ) / 16777216.0f;
    }

    // The rule, in this order (the shader's WaterIceSample is the same lines):
    //   size = max( FloeSizeCm, 1 ); cell = floor( worldXZ / size ) (no jitter); FloeCentreXZ = ( cell + 0.5 ) * size.
    //   Coverage <= 0: Mask 0 everywhere (no shore ice at 0). Coverage >= 1: Mask 1 everywhere, no cracks.
    //   bias = ( 1 - Coverage ) * clamp( 1 - shoreDistanceCm / max( ShoreBiasCm, 1 ), 0, 1 );
    //   a cell is ice when WaterIceCellUnit( cell.x, cell.y, Seed ) < Coverage + bias.
    //   In an ice cell Mask is 1, except within 2 % of the cell size of a side whose neighbour cell is also ice (the
    //   neighbour judged with the SAME shoreDistanceCm): there Mask is 0 - a 4 % crack between two floes.
    //   ThicknessCm = ice.ThicknessCm * Mask.
    // Pure; implemented by package A in Private/WaterIce.cpp.
    [[nodiscard]] WaterIceSample WaterIceAt( const WaterIceData& ice, const glm::vec2& worldXZ,
                                             float shoreDistanceCm ) noexcept;
} // namespace Desert::Water
