#include <Water/Public/WaterEntrySplash.hpp>

namespace Desert::Water
{
    std::optional<WaterEntrySplash> EntrySplashOf( const glm::vec2 positionXZ, const float radiusCm,
                                                   const float speedCmS, const float submergedWas,
                                                   const float submergedNow, const float surfaceY ) noexcept
    {
        // The frame the body ENTERS: out of the liquid before, in it now, and going down fast enough to throw
        // liquid up. A bob, a wake (already in) and an exit (going out) throw nothing.
        const bool enters = submergedWas <= 0.0f && submergedNow > 0.0f;
        if ( !enters || speedCmS <= kCrownEntrySpeedCmS )
            return std::nullopt;
        return WaterEntrySplash{ .Position = glm::vec3( positionXZ.x, surfaceY, positionXZ.y ),
                                 .RadiusCm = radiusCm,
                                 .SpeedCmS = speedCmS };
    }
} // namespace Desert::Water
