#pragma once

// THE GRASS DISTANCE LAW'S ROW BOUND (LOOK-1208 contract; edited by no package).
//
// The law itself lives in Editor/Resources/Shaders/Common/GrassFieldShare.glslh (GrassFieldShare): inside
// StartCm every instance is kept; past it the kept share is (StartCm / d)^2, so the instances per pixel stay
// constant, down to EndCm. This header is the CPU side of the same law: how many rows a view needs under it,
// and the largest reach a row budget pays for. The frame passes size the view's rows with it and hand the
// reach to the shader through GrassFieldLens::CullDistanceScale - the pool never refuses a view, it shortens
// the reach and says so.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Desert::Graphic::System
{
    /// One variety's distances, in centimetres, before the quality scale.
    struct GrassDistanceLaw
    {
        float StartCm = 0.0f; ///< .degrasstype StartCullDistance: full density inside
        float EndCm   = 0.0f; ///< .degrasstype EndCullDistance: no instance past it
    };

    /// What a row budget pays for.
    struct GrassReach
    {
        float Scale   = 1.0f;  ///< the cull distance scale the frame draws with (<= the asked one)
        bool  Clamped = false; ///< true when the asked scale did not fit the budget
    };

    /// The ground area (cm2) whose instances the law keeps around one eye, at full density: the disc inside
    /// Start plus the integral of (Start / d)^2 over the ring Start..End. An upper bound of the shader's kept
    /// count (its tail fade only removes instances).
    [[nodiscard]] inline double GrassKeptAreaCm2( const GrassDistanceLaw& law, float scale ) noexcept
    {
        constexpr double kPi   = 3.14159265358979323846;
        const double     start = std::max( 0.0, double( law.StartCm ) * double( scale ) );
        const double     end   = std::max( 0.0, double( law.EndCm ) * double( scale ) );
        if ( end <= start || start <= 0.0 )
            return kPi * end * end;
        return kPi * start * start * ( 1.0 + 2.0 * std::log( end / start ) );
    }

    /// The rows one view needs: kept area times the variety's density (instances per cm2 of ground).
    [[nodiscard]] inline std::uint64_t GrassRowsNeeded( const GrassDistanceLaw& law, float scale,
                                                        double instancesPerCm2 ) noexcept
    {
        return static_cast<std::uint64_t>( std::ceil( GrassKeptAreaCm2( law, scale ) * instancesPerCm2 ) );
    }

    /// The largest scale <= @p askedScale whose rows fit @p rowBudget. The kept area grows monotonically with
    /// the scale, so a bisection of 24 steps names it to 1e-7 of the asked scale. A budget of zero rows
    /// returns scale 0 (Clamped): the caller reports it, the view draws its terrain cover alone.
    [[nodiscard]] inline GrassReach GrassReachForRowBudget( const GrassDistanceLaw& law, float askedScale,
                                                            double instancesPerCm2,
                                                            std::uint64_t rowBudget ) noexcept
    {
        if ( GrassRowsNeeded( law, askedScale, instancesPerCm2 ) <= rowBudget )
            return GrassReach{ askedScale, false };
        float low = 0.0f, high = askedScale;
        for ( int step = 0; step < 24; ++step )
        {
            const float mid = 0.5f * ( low + high );
            if ( GrassRowsNeeded( law, mid, instancesPerCm2 ) <= rowBudget )
                low = mid;
            else
                high = mid;
        }
        return GrassReach{ low, true };
    }
} // namespace Desert::Graphic::System
