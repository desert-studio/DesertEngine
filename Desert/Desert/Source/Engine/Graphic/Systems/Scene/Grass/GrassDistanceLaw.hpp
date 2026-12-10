#pragma once

// THE GRASS DISTANCE LAW AND THE REACH THE ROWS PAY FOR (LOOK-1208 D3, GRASS-AA-FINISH D6).
//
// A variety keeps every instance inside its dense radius S (StartCullDistance), the share (S / d)^2 of them at a
// distance d past it and none past its reach E (EndCullDistance); a kept blade is widened by 1 / sqrt(share), so
// the area the field covers does not change with the distance (Common/GrassFieldShare.glslh). The instances the
// law keeps on a disc of radius E are therefore
//
//     rows = density x pi x S^2 x (1 + 2 ln(E / S))
//
// - the dense disc, plus one dense disc's worth for every e-fold of distance past it. The reach is cheap (it
// costs a logarithm), the dense radius is dear (it costs a square).
//
// A view holds a fixed number of rows (GrassDetail::ViewRowBudget, GrassRowBudget.hpp). When the law asks for
// more, the DENSE RADIUS shortens and the reach stays where the asset and the Foliage quality put it: the field
// thins from nearer the eye and still stands out to its EndCullDistance. Only a budget too small even for a dense
// radius of kGrassMinDenseShare of the asked one shortens the reach as well. Measured on FIELD_Barn, Foliage High
// (S 2000 cm, E 24000 cm, the worst variety's share holds 0.298 of the rows it asks): the old law, which scaled S
// and E together, drew S 1092 cm and E 13104 cm (scale 0.546); this one draws S 980 cm and E 24000 cm.
//
// The reach pays a second budget (GRASS-AA-FINISH-A-FIX1): the tile slots, whose count grows with the reach
// squared (GrassTileSpan) and whose bytes the Foliage tier fixes (GrassDetail::ViewTileSlotBudget). The frame's
// reach is the tighter of the two; the dense radius is then shortened first for the rows at that reach.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace Desert::Graphic::System
{
    /// A variety's authored distances, cm (.degrasstype StartCullDistance / EndCullDistance).
    struct GrassDistanceLaw
    {
        float StartCm = 0.0f; ///< full density inside
        float EndCm   = 0.0f; ///< no instance past it
    };

    /// The scales a frame draws a variety's distances with: StartCm x DenseScale, EndCm x Scale.
    struct GrassReach
    {
        float DenseScale = 1.0f;  ///< of StartCm; <= Scale
        float Scale      = 1.0f;  ///< of EndCm; <= the asked cull distance scale
        bool  Clamped    = false; ///< the asked scale did not fit the rows: DenseScale < the asked scale
        bool  Shortened  = false; ///< the reach itself was shortened: Scale < the asked scale (implies Clamped)

        [[nodiscard]] bool operator==( const GrassReach& ) const = default;
    };

    /// The least share of the asked scale the dense radius is shortened to before the reach gives way.
    inline constexpr float kGrassMinDenseShare = 0.25f;

    /// The area (cm2) whose instances the law keeps: the dense disc of radius StartCm x @p denseScale and the
    /// thinned ring out to EndCm x @p scale. A law with no thinning (Start >= End, or Start 0) keeps the whole disc.
    [[nodiscard]] inline double GrassKeptAreaCm2( const GrassDistanceLaw& law, const float denseScale,
                                                  const float scale ) noexcept
    {
        constexpr double kPi   = 3.14159265358979323846;
        const double     start = std::max( 0.0, double( law.StartCm ) * double( denseScale ) );
        const double     end   = std::max( 0.0, double( law.EndCm ) * double( scale ) );
        if ( end <= start || start <= 0.0 )
            return kPi * end * end;
        return kPi * start * start * ( 1.0 + 2.0 * std::log( end / start ) );
    }

    /// The rows the law keeps at @p instancesPerCm2 (the variety's density under the Foliage quality).
    [[nodiscard]] inline std::uint64_t GrassRowsNeeded( const GrassDistanceLaw& law, const float denseScale,
                                                        const float scale, const double instancesPerCm2 ) noexcept
    {
        return static_cast<std::uint64_t>(
             std::ceil( GrassKeptAreaCm2( law, denseScale, scale ) * instancesPerCm2 ) );
    }

    /// The reach @p rowBudget rows pay for when the view asks for @p askedScale of both distances: the asked one
    /// when it fits; else the asked reach with the largest dense radius that fits, down to kGrassMinDenseShare of
    /// the asked one; else the largest reach that fits with the dense radius at that share of it. The kept rows
    /// grow with either scale, so each search is a bisection (24 steps: 6e-8 of the asked scale).
    [[nodiscard]] inline GrassReach GrassReachForRowBudget( const GrassDistanceLaw& law, const float askedScale,
                                                            const double        instancesPerCm2,
                                                            const std::uint64_t rowBudget ) noexcept
    {
        if ( GrassRowsNeeded( law, askedScale, askedScale, instancesPerCm2 ) <= rowBudget )
            return GrassReach{ askedScale, askedScale, false, false };

        const float leastDense = kGrassMinDenseShare * askedScale;
        if ( GrassRowsNeeded( law, leastDense, askedScale, instancesPerCm2 ) <= rowBudget )
        {
            float low = leastDense, high = askedScale;
            for ( int step = 0; step < 24; ++step )
            {
                const float mid = 0.5f * ( low + high );
                if ( GrassRowsNeeded( law, mid, askedScale, instancesPerCm2 ) <= rowBudget )
                    low = mid;
                else
                    high = mid;
            }
            return GrassReach{ low, askedScale, true, false };
        }

        float low = 0.0f, high = askedScale;
        for ( int step = 0; step < 24; ++step )
        {
            const float mid = 0.5f * ( low + high );
            if ( GrassRowsNeeded( law, kGrassMinDenseShare * mid, mid, instancesPerCm2 ) <= rowBudget )
                low = mid;
            else
                high = mid;
        }
        return GrassReach{ kGrassMinDenseShare * low, low, true, true };
    }

    /// THE TILE SLOTS A REACH COSTS (GRASS-AA-FINISH-A-FIX1): a variety's tile pool keeps one slot for every tile
    /// of a square of span x span tiles about the eye's - the tiles any of whose instances (straying up to
    /// @p strayCm from their cells) can lie within @p radiusCm, and the band of one tile past it a tile is kept in
    /// (GrassRenderer::UpdateTiles). The slots grow with the reach squared, where the rows grow with its
    /// logarithm.
    [[nodiscard]] inline std::uint32_t GrassTileSpan( const float radiusCm, const float strayCm,
                                                      const float sideCm ) noexcept
    {
        const auto reach = static_cast<std::int32_t>( std::ceil( ( radiusCm + strayCm ) / sideCm ) ) + 1;
        return static_cast<std::uint32_t>( 2 * reach + 1 );
    }

    /// A variety's tiles as a frame's reach sizes them: its authored EndCullDistance, the view's lens (the radius
    /// is EndCm x the reach's scale x Lens, as ScaledPlacement and PrepareVariety make it), its tile's side and
    /// how far an instance strays from its cell.
    struct GrassTileGrid
    {
        float EndCm   = 0.0f;
        float Lens    = 1.0f;
        float SideCm  = 1.0f;
        float StrayCm = 0.0f;
    };

    /// The slots @p grids' pools hold together at a reach of @p scale x their EndCm.
    [[nodiscard]] inline std::uint64_t GrassTileSlots( const std::vector<GrassTileGrid>& grids,
                                                       const float                       scale ) noexcept
    {
        std::uint64_t slots = 0u;
        for ( const GrassTileGrid& grid : grids )
        {
            const std::uint64_t span = GrassTileSpan( grid.EndCm * scale * grid.Lens, grid.StrayCm, grid.SideCm );
            slots += span * span;
        }
        return slots;
    }

    /// The largest scale, at most @p askedScale, at which @p grids' slots fit @p slotBudget (24 bisection steps:
    /// the slots grow with the scale). 0 when not even a reach of 0 fits: each pool still holds its eye's tiles.
    [[nodiscard]] inline float GrassReachForSlotBudget( const std::vector<GrassTileGrid>& grids,
                                                        const float                       askedScale,
                                                        const std::uint64_t               slotBudget ) noexcept
    {
        if ( GrassTileSlots( grids, askedScale ) <= slotBudget )
            return askedScale;
        float low = 0.0f, high = askedScale;
        for ( int step = 0; step < 24; ++step )
        {
            const float mid = 0.5f * ( low + high );
            if ( GrassTileSlots( grids, mid ) <= slotBudget )
                low = mid;
            else
                high = mid;
        }
        return low;
    }

    /// The reach every one of two varieties' rows pay for: the lesser dense radius and the lesser reach. A frame
    /// draws all its varieties with one reach, so the meadow's mix of varieties does not change with the distance.
    [[nodiscard]] inline GrassReach GrassTighterReach( const GrassReach& a, const GrassReach& b ) noexcept
    {
        return GrassReach{ std::min( a.DenseScale, b.DenseScale ), std::min( a.Scale, b.Scale ),
                           a.Clamped || b.Clamped, a.Shortened || b.Shortened };
    }
} // namespace Desert::Graphic::System
