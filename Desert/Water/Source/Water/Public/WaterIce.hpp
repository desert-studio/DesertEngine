#pragma once
// CONTRACT (WATER-NEXTGEN, rule rewritten by WATER-ICE-RETHINK): the ice of one water body. Authoring data (serialized inside WaterBodyData, package A),
// the sample both the query (A) and the renderer (B) derive from it, and the ONE mask function CPU and shader agree
// on (the shader twin: Editor/Resources/Shaders/Water/WaterInteractionContract.glslh WaterIceSample).
#include <CoreReflection/ReflectionMacros.hpp>

#include <glm/glm.hpp>

#include <cstdint>

namespace Desert::Water
{
    struct WaterShoreField; // Water/Public/WaterShoreField.hpp: the field the rule reads the shore distance from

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
        glm::vec2 FloeCentreXZ{ 0.0f }; // the floe's site: a floe heaves and tilts as one plate sampled there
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

    // The jittered site of a cell, in cell units (Worley 1996): the cell's middle moved by at most 0.35 of a cell on
    // each axis, drawn with the seeds Seed + 1 and Seed + 2 (the freeze draw keeps Seed). The shader twin is
    // WaterIceCellSite in WaterInteractionContract.glslh: the same lines.
    inline constexpr float kWaterIceSiteJitter = 0.7f;
    [[nodiscard]] constexpr glm::vec2 WaterIceCellSite( const std::int32_t cellX, const std::int32_t cellZ,
                                                        const std::uint32_t seed ) noexcept
    {
        return glm::vec2{ static_cast<float>( cellX ) + 0.5f +
                              kWaterIceSiteJitter * ( WaterIceCellUnit( cellX, cellZ, seed + 1u ) - 0.5f ),
                          static_cast<float>( cellZ ) + 0.5f +
                              kWaterIceSiteJitter * ( WaterIceCellUnit( cellX, cellZ, seed + 2u ) - 0.5f ) };
    }

    // The numbers of the rule below (the shader names the same four in WaterInteractionContract.glslh).
    inline constexpr float kWaterIceFastShare    = 0.1f;  // shore-fast ice reaches Coverage * ShoreBiasCm * this
    inline constexpr float kWaterIceLeadClosed   = 0.02f; // half width of a lead, in cells, as Coverage nears 1
    inline constexpr float kWaterIceLeadOpen     = 0.12f; // the same as Coverage nears 0

    // The rule, in this order (the shader's WaterIceSample is the same lines). Floes are the Voronoi cells of the
    // jittered sites, so no two are alike and no seam is straight across two floes:
    //   size = max( FloeSizeCm, 1 ); p = worldXZ / size; base = floor( p ).
    //   Over the 3 x 3 cells around base, in the order z = -1..1 outer, x = -1..1 inner: A = the cell whose
    //   WaterIceCellSite is nearest to p (distance dA), B = the second nearest (dB); a tie keeps the earlier cell.
    //   FloeCentreXZ = site( A ) * size.
    //   Coverage <= 0: Mask 0 everywhere (no shore ice at 0). Coverage >= 1: Mask 1 everywhere, no leads. Both
    //   return before any shore read.
    //   A cell is judged as a whole, at its site, never at the sample point (Worley 1996: a property of a cell is
    //   a function of the cell), so land-fast ice and the freeze end along floe outlines, not on a shore iso-line:
    //     bias = max( ShoreBiasCm, 1 ); sdX = SampleWaterShoreField( shore, site( X ) * size ).ShoreDistanceCm;
    //     fast( X ) = sdX < Coverage * bias * kWaterIceFastShare;
    //     ice( X )  = fast( X ) || WaterIceCellUnit( X.x, X.y, Seed ) < Coverage + ( 1 - Coverage ) *
    //                 clamp( 1 - sdX / bias, 0, 1 ).
    //   A not ice: Mask 0.
    //   edge = ( dB * dB - dA * dA ) / ( 2 * max( length( site( B ) - site( A ) ), 1e-3 ) )  (cells to the
    //   bisector); half = mix( kWaterIceLeadOpen, kWaterIceLeadClosed, Coverage ); lead = ice( B ) && !( fast( A )
    //   && fast( B ) ) && edge < half: Mask 0 - a lead of open water between two floes (two shore-fast floes are
    //   one sheet); otherwise Mask 1 (a floe next to open water ends at the bisector). ThicknessCm =
    //   ice.ThicknessCm * Mask.
    // Pure; implemented in Private/WaterIce.cpp. @p shore: the world's field (a world without one is the open sea,
    // the one-texel field BakeWaterShoreField makes of a world without ground).
    [[nodiscard]] WaterIceSample WaterIceAt( const WaterIceData& ice, const glm::vec2& worldXZ,
                                             const WaterShoreField& shore ) noexcept;
} // namespace Desert::Water
