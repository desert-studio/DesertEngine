#pragma once
// CONTRACT (WATER-NEXTGEN, rule rewritten by WATER-ICE-RETHINK): the ice of one water body. Authoring data (serialized inside WaterBodyData, package A),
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

    // Where the SURFACE keeps the ice (WATER-SUPREME D5): the closed sheet (Coverage >= 1) and the shore-fast band
    // (shoreDistanceCm < Coverage * max( ShoreBiasCm, 1 ) * kWaterIceFastShare). Every other ice cell of WaterIceAt
    // is a floe: a rigid body the water carries (Water/Public/WaterIceFloes.hpp) owns where it is, and the surface
    // draws no ice there. The shader twin is WaterIceHeldBySurface in WaterInteractionContract.glslh: the same lines.
    [[nodiscard]] constexpr bool WaterIceHeldBySurface( const WaterIceData& ice, const float shoreDistanceCm ) noexcept
    {
        if ( ice.Coverage <= 0.0f )
            return false;
        const float shoreBias = ice.ShoreBiasCm > 1.0f ? ice.ShoreBiasCm : 1.0f;
        return ice.Coverage >= 1.0f || shoreDistanceCm < ice.Coverage * shoreBias * kWaterIceFastShare;
    }

    // The rule, in this order (the shader's WaterIceSample is the same lines). Floes are the Voronoi cells of the
    // jittered sites, so no two are alike and no seam is straight across two floes:
    //   size = max( FloeSizeCm, 1 ); p = worldXZ / size; base = floor( p ).
    //   Over the 3 x 3 cells around base, in the order z = -1..1 outer, x = -1..1 inner: A = the cell whose
    //   WaterIceCellSite is nearest to p (distance dA), B = the second nearest (dB); a tie keeps the earlier cell.
    //   Coverage <= 0: Mask 0 everywhere (no shore ice at 0). Coverage >= 1: Mask 1 everywhere, no leads.
    //   Shore-fast ice: shoreDistanceCm < Coverage * max( ShoreBiasCm, 1 ) * kWaterIceFastShare -> Mask 1, no leads.
    //   bias = ( 1 - Coverage ) * clamp( 1 - shoreDistanceCm / max( ShoreBiasCm, 1 ), 0, 1 );
    //   a cell is ice when WaterIceCellUnit( cell.x, cell.y, Seed ) < Coverage + bias. A not ice: Mask 0.
    //   edge = ( dB * dB - dA * dA ) / ( 2 * max( length( site( B ) - site( A ) ), 1e-3 ) )  (cells to the bisector);
    //   half = mix( kWaterIceLeadOpen, kWaterIceLeadClosed, Coverage );
    //   B is ice too (judged with the SAME shoreDistanceCm) and edge < half: Mask 0 - a lead of open water between
    //   two floes; otherwise Mask 1 (a floe next to open water ends at the bisector itself).
    //   ThicknessCm = ice.ThicknessCm * Mask.
    // This is the freeze pattern: WHICH cells are ice. Where a floe is, its body owns (WaterIceFloes cuts every floe
    // cell at its site into one); the surface draws only what WaterIceHeldBySurface keeps.
    // Pure; implemented in Private/WaterIce.cpp.
    [[nodiscard]] WaterIceSample WaterIceAt( const WaterIceData& ice, const glm::vec2& worldXZ,
                                             float shoreDistanceCm ) noexcept;
} // namespace Desert::Water
