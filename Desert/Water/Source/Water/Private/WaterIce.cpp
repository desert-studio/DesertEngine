#include <Water/Public/WaterIce.hpp>
#include <Water/Public/WaterShoreField.hpp>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

// The ice mask rule, line for line as stated over Water::WaterIceAt (WaterIce.hpp); the shader's WaterIceSample
// (Editor/Resources/Shaders/Water/WaterInteractionField.glslh) is the same lines. The cell draw is
// WaterIceCellUnit, the site is WaterIceCellSite, and nothing else.

namespace Desert::Water
{
    namespace
    {
        struct CellIce
        {
            bool Fast = false; // shore-fast: part of the one sheet from the shoreline out
            bool Ice  = false;
        };

        // One cell judged as a whole, at its site (sdX of the rule), never at the sample point.
        [[nodiscard]] CellIce JudgeCell( const WaterIceData& ice, const WaterShoreField& shore,
                                         const glm::ivec2 cell, const glm::vec2 site, const float size,
                                         const float bias ) noexcept
        {
            const float sd = SampleWaterShoreField( shore, site * size ).ShoreDistanceCm;
            CellIce     judged;
            judged.Fast = sd < ice.Coverage * bias * kWaterIceFastShare;
            judged.Ice  = judged.Fast ||
                         WaterIceCellUnit( cell.x, cell.y, ice.Seed ) <
                              ice.Coverage + ( 1.0f - ice.Coverage ) * std::clamp( 1.0f - sd / bias, 0.0f, 1.0f );
            return judged;
        }
    } // namespace

    WaterIceSample WaterIceAt( const WaterIceData& ice, const glm::vec2& worldXZ,
                               const WaterShoreField& shore ) noexcept
    {
        const float     size  = std::max( ice.FloeSizeCm, 1.0f );
        const glm::vec2 p     = worldXZ / size; // in cells
        const glm::vec2 base  = glm::floor( p );
        const auto      baseX = static_cast<std::int32_t>( base.x );
        const auto      baseZ = static_cast<std::int32_t>( base.y );

        // A = the cell whose site is nearest to p, B = the second nearest; z outer, x inner; a tie keeps the
        // earlier cell (strict <). Squared distances order the cells exactly as distances do and are what `edge`
        // needs.
        glm::ivec2 cellA{ baseX, baseZ };
        glm::ivec2 cellB{ baseX, baseZ };
        glm::vec2  siteA{ 0.0f };
        glm::vec2  siteB{ 0.0f };
        float      dA2 = std::numeric_limits<float>::infinity();
        float      dB2 = std::numeric_limits<float>::infinity();
        for ( std::int32_t dz = -1; dz <= 1; ++dz )
        {
            for ( std::int32_t dx = -1; dx <= 1; ++dx )
            {
                const glm::ivec2 cell{ baseX + dx, baseZ + dz };
                const glm::vec2  site = WaterIceCellSite( cell.x, cell.y, ice.Seed );
                const glm::vec2  d    = site - p;
                const float      d2   = glm::dot( d, d );
                if ( d2 < dA2 )
                {
                    cellB = cellA;
                    siteB = siteA;
                    dB2   = dA2;
                    cellA = cell;
                    siteA = site;
                    dA2   = d2;
                }
                else if ( d2 < dB2 )
                {
                    cellB = cell;
                    siteB = site;
                    dB2   = d2;
                }
            }
        }

        WaterIceSample sample;
        sample.FloeCentreXZ = siteA * size;
        if ( ice.Coverage <= 0.0f )
            return sample; // open water: no shore ice at 0
        if ( ice.Coverage >= 1.0f )
        {
            sample.Mask        = 1.0f; // a closed sheet, no leads
            sample.ThicknessCm = ice.ThicknessCm;
            return sample;
        }

        const float   bias   = std::max( ice.ShoreBiasCm, 1.0f );
        const CellIce judgeA = JudgeCell( ice, shore, cellA, siteA, size, bias );
        if ( !judgeA.Ice )
            return sample;

        // Distance from p to the bisector of A|B, in cells; a lead of open water when B is a floe too (judged at
        // its own site), wide at low Coverage, a hairline as it closes; two shore-fast floes are one sheet.
        const CellIce judgeB = JudgeCell( ice, shore, cellB, siteB, size, bias );
        const float   edge   = ( dB2 - dA2 ) / ( 2.0f * std::max( glm::length( siteB - siteA ), 1e-3f ) );
        const float   half   = glm::mix( kWaterIceLeadOpen, kWaterIceLeadClosed, ice.Coverage );
        const bool    lead   = judgeB.Ice && !( judgeA.Fast && judgeB.Fast ) && edge < half;
        sample.Mask        = lead ? 0.0f : 1.0f;
        sample.ThicknessCm = ice.ThicknessCm * sample.Mask;
        return sample;
    }
} // namespace Desert::Water
