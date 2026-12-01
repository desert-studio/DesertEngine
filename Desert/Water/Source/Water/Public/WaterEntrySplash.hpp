#pragma once

#include <glm/glm.hpp>

#include <optional>

namespace Desert::Water
{
    /// The entry speed, cm/s, above which a body throws a crown. The ONE owner of this value: the foam's
    /// FoamCrown.x (WaterFoamSimulation) and the splash rule below both read it from here.
    inline constexpr float kCrownEntrySpeedCmS = 150.0f;

    /// The crown one body throws on entering a liquid: what the entry's VFX system is spawned with.
    struct WaterEntrySplash
    {
        glm::vec3 Position{ 0.0f };  ///< on the still surface under the body's centre, world cm
        float     RadiusCm = 0.0f;   ///< of the body's waterline footprint: the crown's ring
        float     SpeedCmS = 0.0f;   ///< downward entry speed, >= kCrownEntrySpeedCmS

        [[nodiscard]] bool operator==( const WaterEntrySplash& ) const = default;
    };

    /// The crown of one impact of this frame, or none. A crown is thrown on the frame the body ENTERS: its
    /// submerged share was 0 and is above 0 now, and it moves down faster than kCrownEntrySpeedCmS. A body
    /// already in the water (a bob, a wake) and a body leaving it throw none.
    /// The arguments are WaterImpact's fields of the same names and the still surface's height at the body.
    /// Pure: no state, no world; implemented in Private/WaterEntrySplash.cpp.
    [[nodiscard]] std::optional<WaterEntrySplash> EntrySplashOf( glm::vec2 positionXZ, float radiusCm,
                                                                 float speedCmS, float submergedWas,
                                                                 float submergedNow, float surfaceY ) noexcept;
} // namespace Desert::Water
