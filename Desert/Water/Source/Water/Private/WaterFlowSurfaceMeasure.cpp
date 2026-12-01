#include <Water/Public/WaterFlowSurfaceMeasure.hpp>

#include <Water/Public/FFTOceanSpectrum.hpp>
#include <Water/Public/WaterRiver.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace Desert::Water
{
    namespace
    {
        constexpr float kNoSurface = std::numeric_limits<float>::quiet_NaN(); // a dry or a skipped texel

        // @p xz lies inside the window of the level row @p inner, @p size texels per side.
        bool CentreInside( const glm::vec4& inner, const float size, const glm::vec2 xz )
        {
            const glm::vec2 lo( inner.x, inner.y );
            const glm::vec2 hi = lo + inner.w * size;
            return xz.x >= lo.x && xz.y >= lo.y && xz.x < hi.x && xz.y < hi.y;
        }
    } // namespace

    FlowSurfaceMeasure MeasureFlowSurface( const WaterFlowReadback& readback, const WaterShoreField& shore,
                                           const float presetAmplitudeCm ) noexcept
    {
        FlowSurfaceMeasure  result;
        const std::uint32_t size = readback.Size;
        if ( size < 3u || readback.Texels.size() != std::size_t( size ) * size * kFlowLevels )
            return result; // no texel has two neighbours on an axis: nothing to measure

        const std::array<glm::vec4, kFlowLevels> rows{ readback.Window.Level0, readback.Window.Level1 };
        const float                              sizeF = static_cast<float>( size );
        // The surface of every wet texel of one level (bed + depth, world cm); NaN for a dry one, and on level 1
        // for one inside the level-0 window (measured where it is the finest, never a neighbour either).
        std::vector<float> surface( std::size_t( size ) * size );

        for ( std::uint32_t level = 0u; level < kFlowLevels; ++level )
        {
            const glm::vec4& row = rows[level];
            if ( row.w <= 0.0f )
                continue; // a level the frame did not solve
            const glm::vec4* const finer  = level > 0u && rows[0].w > 0.0f ? &rows[0] : nullptr;
            const glm::vec4* const texels = readback.Texels.data() + std::size_t( level ) * size * size;
            const auto             centre = [&]( const std::uint32_t column, const std::uint32_t r )
            {
                return glm::vec2( row.x, row.y ) +
                       ( glm::vec2( static_cast<float>( column ), static_cast<float>( r ) ) + 0.5f ) * row.w;
            };

            for ( std::uint32_t r = 0u; r < size; ++r )
                for ( std::uint32_t c = 0u; c < size; ++c )
                {
                    const std::size_t i     = std::size_t( r ) * size + c;
                    const float       depth = texels[i].x;
                    const glm::vec2   xz    = centre( c, r );
                    // Wet = the drawn surface's own line (FlowColumnIsWater): a film the surface does not draw
                    // raises no visible spike.
                    if ( !FlowColumnIsWater( depth ) || ( finer != nullptr && CentreInside( *finer, sizeF, xz ) ) )
                    {
                        surface[i] = kNoSurface;
                        continue;
                    }
                    surface[i] = SampleWaterShoreField( shore, xz ).GroundCm + depth;
                }

            // The outlier of texel i against its neighbours a and b on one axis: how far it stands above both, or
            // below both (a monotone step - a lip, a drop, a bank - is never one); NaN neighbours do not count.
            const auto outlierOn = [&]( const std::size_t i, const std::size_t a, const std::size_t b )
            {
                const float h = surface[i], ha = surface[a], hb = surface[b];
                if ( std::isnan( ha ) || std::isnan( hb ) )
                    return 0.0f;
                const float up   = std::min( h - ha, h - hb );
                const float down = std::min( ha - h, hb - h );
                return std::max( { up, down, 0.0f } );
            };

            for ( std::uint32_t r = 0u; r < size; ++r )
                for ( std::uint32_t c = 0u; c < size; ++c )
                {
                    const std::size_t i = std::size_t( r ) * size + c;
                    if ( std::isnan( surface[i] ) )
                        continue;
                    ++result.WetTexels;
                    float outlier = 0.0f;
                    if ( c > 0u && c + 1u < size )
                        outlier = std::max( outlier, outlierOn( i, i - 1u, i + 1u ) );
                    if ( r > 0u && r + 1u < size )
                        outlier = std::max( outlier, outlierOn( i, i - size, i + size ) );
                    if ( outlier <= 0.0f )
                        continue;

                    // The amplitude: the preset's waves, the velocity head v^2 / 2g (the highest standing wave a
                    // flow of that speed raises over an obstacle) or the wet depth, whichever is the largest.
                    const glm::vec2 velocity( texels[i].y, texels[i].z );
                    const float     head      = glm::dot( velocity, velocity ) / ( 2.0f * kWaveGravityCm );
                    const float     amplitude = std::max( { presetAmplitudeCm, head, kFlowWetCm } );
                    const float     allowed   = 2.0f * amplitude;
                    const float     ratio     = outlier / allowed;
                    if ( ratio <= result.Ratio )
                        continue;
                    result.Ratio     = ratio;
                    result.OutlierCm = outlier;
                    result.AllowedCm = allowed;
                    result.WorldXZ   = centre( c, r );
                    result.Level     = level;
                }
        }
        return result;
    }
} // namespace Desert::Water
