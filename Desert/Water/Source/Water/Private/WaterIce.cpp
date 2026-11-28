#include <Water/Public/WaterIce.hpp>

#include <glm/common.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>

// The ice mask rule, line for line as stated over Water::WaterIceAt (WaterIce.hpp); the shader's WaterIceSample
// (Editor/Resources/Shaders/Water/WaterInteractionContract.glslh) is the same lines. The cell draw is
// WaterIceCellUnit and nothing else.

namespace Desert::Water
{
    namespace
    {
        [[nodiscard]] bool IsIceCell( const WaterIceData& ice, const std::int32_t cellX, const std::int32_t cellZ,
                                      const float bias ) noexcept
        {
            return WaterIceCellUnit( cellX, cellZ, ice.Seed ) < ice.Coverage + bias;
        }
    } // namespace

    WaterIceSample WaterIceAt( const WaterIceData& ice, const glm::vec2& worldXZ, const float shoreDistanceCm ) noexcept
    {
        const float     size     = std::max( ice.FloeSizeCm, 1.0f );
        const glm::vec2 cellF    = glm::floor( worldXZ / size );
        const auto      cellX    = static_cast<std::int32_t>( cellF.x );
        const auto      cellZ    = static_cast<std::int32_t>( cellF.y );

        WaterIceSample sample;
        sample.FloeCentreXZ = ( cellF + 0.5f ) * size;
        if ( ice.Coverage <= 0.0f )
            return sample; // open water: no shore ice at 0
        if ( ice.Coverage >= 1.0f )
        {
            sample.Mask        = 1.0f; // a closed sheet, no cracks
            sample.ThicknessCm = ice.ThicknessCm;
            return sample;
        }

        const float bias =
             ( 1.0f - ice.Coverage ) * std::clamp( 1.0f - shoreDistanceCm / std::max( ice.ShoreBiasCm, 1.0f ), 0.0f, 1.0f );
        if ( !IsIceCell( ice, cellX, cellZ, bias ) )
            return sample;

        // Within 2 % of the cell of a side whose neighbour is also ice (judged at the SAME shore distance): a crack.
        const glm::vec2 local = worldXZ / size - cellF; // 0..1 inside the cell
        constexpr float kCrack = 0.02f;
        const bool      crack = ( local.x < kCrack && IsIceCell( ice, cellX - 1, cellZ, bias ) ) ||
                           ( local.x > 1.0f - kCrack && IsIceCell( ice, cellX + 1, cellZ, bias ) ) ||
                           ( local.y < kCrack && IsIceCell( ice, cellX, cellZ - 1, bias ) ) ||
                           ( local.y > 1.0f - kCrack && IsIceCell( ice, cellX, cellZ + 1, bias ) );
        sample.Mask        = crack ? 0.0f : 1.0f;
        sample.ThicknessCm = ice.ThicknessCm * sample.Mask;
        return sample;
    }
} // namespace Desert::Water
