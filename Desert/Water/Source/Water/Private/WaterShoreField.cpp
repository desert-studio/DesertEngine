#include <Water/Public/WaterShoreField.hpp>

#include <Water/Public/WaterRiver.hpp>

#include <LandscapeCore/Public/LandscapeData.hpp>

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/gtc/packing.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <optional>

namespace Desert::Water
{
    namespace
    {
        constexpr double  kNoFeature = 1.0e12; // squared texels: no such grid
        constexpr int32_t kNoIndex   = -1;
        constexpr float   kBeachCm   = 15000.0f; // the near water the beach slope is the mean of

        // The exact Euclidean distance transform of a binary grid with the index of the nearest feature
        // (Felzenszwalb & Huttenlocher 2012: the lower envelope of parabolas, the columns and then the rows).
        class DistanceTransform
        {
        public:
            DistanceTransform( const uint32_t width, const uint32_t height )
                 : m_Width( static_cast<int32_t>( width ) ), m_Height( static_cast<int32_t>( height ) ),
                   m_SquaredTexels( static_cast<std::size_t>( width ) * height ),
                   m_Nearest( static_cast<std::size_t>( width ) * height, kNoIndex )
            {
            }

            template <typename Feature>
            void Run( const Feature& isFeature )
            {
                const auto           n = static_cast<std::size_t>( std::max( m_Width, m_Height ) );
                std::vector<double>  f( n );
                std::vector<double>  d( n );
                std::vector<double>  z( n + 1 );
                std::vector<int32_t> v( n );
                std::vector<int32_t> arg( n );
                std::vector<int32_t> columnRow( m_Nearest.size(), kNoIndex );
                for ( int32_t x = 0; x < m_Width; ++x )
                {
                    for ( int32_t y = 0; y < m_Height; ++y )
                        f[y] = isFeature( static_cast<std::size_t>( At( x, y ) ) ) ? 0.0 : kNoFeature;
                    Line( f, d, arg, v, z, m_Height );
                    for ( int32_t y = 0; y < m_Height; ++y )
                    {
                        m_SquaredTexels[At( x, y )] = d[y];
                        columnRow[At( x, y )]       = arg[y];
                    }
                }
                for ( int32_t y = 0; y < m_Height; ++y )
                {
                    for ( int32_t x = 0; x < m_Width; ++x )
                        f[x] = m_SquaredTexels[At( x, y )];
                    Line( f, d, arg, v, z, m_Width );
                    for ( int32_t x = 0; x < m_Width; ++x )
                    {
                        const bool found            = d[x] < 0.5 * kNoFeature;
                        m_SquaredTexels[At( x, y )] = d[x];
                        m_Nearest[At( x, y )]       = found ? At( arg[x], columnRow[At( arg[x], y )] ) : kNoIndex;
                    }
                }
            }

            // The nearest feature's texel, or kNoIndex on a grid with none.
            [[nodiscard]] int32_t Nearest( const std::size_t i ) const
            {
                return m_Nearest[i];
            }

            [[nodiscard]] float DistanceTexels( const std::size_t i ) const
            {
                return static_cast<float>( std::sqrt( m_SquaredTexels[i] ) );
            }

        private:
            [[nodiscard]] int32_t At( const int32_t x, const int32_t y ) const
            {
                return y * m_Width + x;
            }

            static void Line( const std::vector<double>& f, std::vector<double>& d, std::vector<int32_t>& arg,
                              std::vector<int32_t>& v, std::vector<double>& z, const int32_t n )
            {
                int32_t k = 0;
                v[0]      = 0;
                z[0]      = -std::numeric_limits<double>::infinity();
                z[1]      = std::numeric_limits<double>::infinity();
                for ( int32_t q = 1; q < n; ++q )
                {
                    const auto meet = [&]( const int32_t p ) {
                        return ( ( f[q] + double( q ) * q ) - ( f[p] + double( p ) * p ) ) /
                               ( 2.0 * ( double( q ) - p ) );
                    };
                    double s = meet( v[k] );
                    while ( k > 0 && s <= z[k] )
                        s = meet( v[--k] );
                    ++k;
                    v[k]     = q;
                    z[k]     = s;
                    z[k + 1] = std::numeric_limits<double>::infinity();
                }
                k = 0;
                for ( int32_t q = 0; q < n; ++q )
                {
                    while ( z[k + 1] < q )
                        ++k;
                    const double along = double( q ) - v[k];
                    d[q]               = along * along + f[v[k]];
                    arg[q]             = v[k];
                }
            }

            int32_t              m_Width  = 0;
            int32_t              m_Height = 0;
            std::vector<double>  m_SquaredTexels;
            std::vector<int32_t> m_Nearest;
        };

        float RelativeClamp( const float heightCm, const float referenceCm )
        {
            return std::clamp( heightCm, referenceCm - kShoreMaxRelativeCm, referenceCm + kShoreMaxRelativeCm );
        }

        void Grow( WaterShoreField::Rect& rect, const uint32_t x, const uint32_t z )
        {
            if ( rect.Empty() )
                rect = { x, z, x + 1u, z + 1u };
            else
                rect = { std::min( rect.X0, x ), std::min( rect.Z0, z ), std::max( rect.X1, x + 1u ),
                         std::max( rect.Z1, z + 1u ) };
        }

        // What the field holds, as one number, never 0.
        uint64_t ContentOf( const WaterShoreField& field )
        {
            uint64_t   hash = 0x9e3779b97f4a7c15ull;
            const auto add  = [&hash]( const uint64_t value )
            {
                hash = ( hash ^ value ) * 0xbf58476d1ce4e5b9ull;
                hash ^= hash >> 29u;
            };
            const auto pair = [&add]( const float a, const float b )
            { add( ( uint64_t{ std::bit_cast<uint32_t>( a ) } << 32u ) | std::bit_cast<uint32_t>( b ) ); };
            add( ( uint64_t{ field.Width } << 32u ) | field.Height );
            pair( field.MinCm.x, field.MinCm.y );
            pair( field.TexelCm, field.ReferenceLevelCm );
            pair( field.OpenSeaFloorCm, field.BeachSlope );
            for ( const WaterShoreField::Texel& texel : field.Texels )
            {
                pair( texel.GroundCm, texel.ShoreDistanceCm );
                pair( texel.ShoreDirX, texel.ShoreDirZ );
            }
            return hash != 0u ? hash : 1u;
        }

        // The GPU's texels, the bake's number and what differs from the field it replaces.
        void Finish( WaterShoreField& field, const WaterShoreField* base )
        {
            field.Revision = ContentOf( field );
            field.Packed.reserve( field.Texels.size() );
            for ( const WaterShoreField::Texel& texel : field.Texels )
                field.Packed.push_back( PackShoreTexel( texel, field.ReferenceLevelCm ) );
            if ( base == nullptr || base->Width != field.Width || base->Height != field.Height ||
                 base->MinCm != field.MinCm || base->TexelCm != field.TexelCm ||
                 base->ReferenceLevelCm != field.ReferenceLevelCm )
                return;
            field.BaseRevision = base->Revision;
            for ( uint32_t z = 0; z < field.Height; ++z )
                for ( uint32_t x = 0; x < field.Width; ++x )
                {
                    const std::size_t i = static_cast<std::size_t>( z ) * field.Width + x;
                    if ( field.Packed[i] != base->Packed[i] )
                        Grow( field.Changed, x, z );
                    if ( field.Texels[i].GroundCm != base->Texels[i].GroundCm )
                        Grow( field.ChangedGround, x, z );
                }
        }

        struct Bounds
        {
            glm::vec2 Min{ std::numeric_limits<float>::max() };
            glm::vec2 Max{ std::numeric_limits<float>::lowest() };

            void Add( const glm::vec2 lo, const glm::vec2 hi )
            {
                Min = glm::min( Min, lo );
                Max = glm::max( Max, hi );
            }
        };

        Bounds TileBounds( const World::Landscape::LandscapeRayTile& tile )
        {
            Bounds b;
            b.Min = glm::vec2( tile.Frame.OriginX, tile.Frame.OriginZ );
            b.Max = b.Min + glm::vec2( static_cast<float>( tile.Heights->SamplesX() - 1u ),
                                       static_cast<float>( tile.Heights->SamplesZ() - 1u ) ) *
                                 tile.Frame.SpacingCm;
            return b;
        }

        // The still level over a point: of the oceans whose footprint holds it the highest, else the reference. A
        // river has no still level; under its ribbon BakeShore reads the river's own surface.
        float LevelAt( const std::span<const WaterBodyLevel> bodies, const float reference, const glm::vec2 at )
        {
            std::optional<float> level;
            for ( const WaterBodyLevel& body : bodies )
                if ( body.HasShore && at.x >= body.FootprintMinMax.x && at.y >= body.FootprintMinMax.y &&
                     at.x <= body.FootprintMinMax.z && at.y <= body.FootprintMinMax.w )
                    level = level ? std::max( *level, body.StillLevelCm ) : body.StillLevelCm;
            return level.value_or( reference );
        }

        // The landscape's height on every texel a tile covers, the skirt of the nearest one elsewhere. Returns
        // which texels a tile covers (1): the channel's bank never replaces those.
        std::vector<uint8_t> BakeGround( WaterShoreField&                                          field,
                                         const std::span<const World::Landscape::LandscapeRayTile> ground )
        {
            std::vector<uint8_t> covered( field.Texels.size(), 0u );
            for ( const World::Landscape::LandscapeRayTile& tile : ground )
            {
                if ( tile.Heights == nullptr )
                    continue;
                const Bounds tileBounds = TileBounds( tile );
                const auto   texelOf    = [&]( const float at, const float low, const uint32_t count )
                {
                    return static_cast<int32_t>(
                         std::clamp( std::floor( ( at - low ) / field.TexelCm ), -1.0f, float( count ) ) );
                };
                const int32_t x0 = std::max( 0, texelOf( tileBounds.Min.x, field.MinCm.x, field.Width ) );
                const int32_t z0 = std::max( 0, texelOf( tileBounds.Min.y, field.MinCm.y, field.Height ) );
                const int32_t x1 = std::min( static_cast<int32_t>( field.Width ) - 1,
                                             texelOf( tileBounds.Max.x, field.MinCm.x, field.Width ) );
                const int32_t z1 = std::min( static_cast<int32_t>( field.Height ) - 1,
                                             texelOf( tileBounds.Max.y, field.MinCm.y, field.Height ) );
                for ( int32_t z = z0; z <= z1; ++z )
                    for ( int32_t x = x0; x <= x1; ++x )
                    {
                        const std::size_t i = static_cast<std::size_t>( z ) * field.Width + x;
                        if ( covered[i] != 0u )
                            continue; // neighbouring tiles share their seam samples
                        const glm::vec2 at = field.MinCm + ( glm::vec2( x, z ) + 0.5f ) * field.TexelCm;
                        if ( const std::optional<float> height = World::Landscape::SampleLandscapeHeight(
                                  *tile.Heights, tile.Frame, at.x, at.y ) )
                        {
                            field.Texels[i].GroundCm = *height;
                            covered[i]               = 1u;
                        }
                    }
            }
            // A height the texture cannot hold is the farthest one it can (a 650 m cliff is no water's floor).
            const auto clampGround = [&field]
            {
                for ( WaterShoreField::Texel& texel : field.Texels )
                    texel.GroundCm = RelativeClamp( texel.GroundCm, field.ReferenceLevelCm );
            };
            if ( std::find( covered.begin(), covered.end(), uint8_t( 0u ) ) == covered.end() )
            {
                clampGround();
                return covered;
            }
            if ( std::find( covered.begin(), covered.end(), uint8_t( 1u ) ) == covered.end() )
            {
                // No landscape on the grid (a river's channel alone): the open sea's floor everywhere.
                for ( WaterShoreField::Texel& texel : field.Texels )
                    texel.GroundCm = field.OpenSeaFloorCm;
                clampGround();
                return covered;
            }
            // A gap between tiles is the skirt of the nearest landscape, as outside the whole field.
            DistanceTransform nearest( field.Width, field.Height );
            nearest.Run( [&]( const std::size_t i ) { return covered[i] != 0u; } );
            for ( std::size_t i = 0; i < field.Texels.size(); ++i )
            {
                if ( covered[i] != 0u )
                    continue;
                const int32_t from       = nearest.Nearest( i );
                field.Texels[i].GroundCm = field.OpenSeaFloorCm;
                if ( from == kNoIndex )
                    continue;
                const float edge = field.Texels[from].GroundCm;
                field.Texels[i].GroundCm =
                     std::max( edge - kShoreSkirtSlope * nearest.DistanceTexels( i ) * field.TexelCm,
                               std::min( edge, field.OpenSeaFloorCm ) );
            }
            clampGround();
            return covered;
        }

        // No river over the texel (a sentinel, not a NaN: fast-math builds may fold an isnan away).
        constexpr float kNoRiver = std::numeric_limits<float>::lowest();

        // Every river's channel cut into the ground (WaterBodyLevel): under a ribbon the ground is
        // min( landscape, surface - RiverDepth * RiverChannelProfile ), beside it, where no landscape tile covers
        // the texel, the bank. Returns each texel's river surface, kNoRiver off every ribbon: BakeShore's level.
        std::vector<float> BakeChannel( WaterShoreField& field, const std::span<const WaterBodyLevel> bodies,
                                        const std::vector<uint8_t>& covered )
        {
            const std::size_t  count = field.Texels.size();
            std::vector<float> surface( count, kNoRiver );
            std::vector<float> bed( count, std::numeric_limits<float>::max() );
            std::vector<float> bank( count, std::numeric_limits<float>::max() );
            const float        bankRun = kRiverBankRiseCm / kRiverBankSlope;
            const auto         texelOf = [&field]( const float at, const float low, const uint32_t n )
            {
                return static_cast<int32_t>(
                     std::clamp( std::floor( ( at - low ) / field.TexelCm ), 0.0f, static_cast<float>( n - 1u ) ) );
            };
            for ( const WaterBodyLevel& body : bodies )
            {
                if ( body.RiverPoints.size() < 2u || !( body.RiverWidth > 0.0f ) )
                    continue;
                const float halfWidth = 0.5f * body.RiverWidth;
                const float reach     = halfWidth + bankRun;
                // The spline as a polyline no coarser than a texel (Water::RiverSplinePoint: the drawn curve).
                std::vector<glm::vec3> line;
                line.push_back( body.RiverPoints.front() );
                for ( std::size_t p = 0; p + 1u < body.RiverPoints.size(); ++p )
                {
                    const glm::vec2 a( body.RiverPoints[p].x, body.RiverPoints[p].z );
                    const glm::vec2 b( body.RiverPoints[p + 1u].x, body.RiverPoints[p + 1u].z );
                    const auto      steps = static_cast<uint32_t>(
                         std::clamp( std::ceil( glm::distance( a, b ) / field.TexelCm ) + 1.0f, 1.0f,
                                     static_cast<float>( 2u * kShoreFieldMaxTexels ) ) );
                    for ( uint32_t k = 1; k <= steps; ++k )
                        line.push_back( RiverSplinePoint(
                             body.RiverPoints, static_cast<float>( p ) + static_cast<float>( k ) / steps ) );
                }
                // The nearest point of the line to every texel of the river's box within reach, and its surface.
                const int32_t bx0 = texelOf( body.FootprintMinMax.x, field.MinCm.x, field.Width );
                const int32_t bz0 = texelOf( body.FootprintMinMax.y, field.MinCm.y, field.Height );
                const int32_t bx1 = texelOf( body.FootprintMinMax.z, field.MinCm.x, field.Width );
                const int32_t bz1 = texelOf( body.FootprintMinMax.w, field.MinCm.y, field.Height );
                const auto    boxWidth = static_cast<std::size_t>( bx1 - bx0 + 1 );
                const auto    boxCount = boxWidth * static_cast<std::size_t>( bz1 - bz0 + 1 );
                std::vector<float> nearest( boxCount, reach * reach );
                std::vector<float> nearestY( boxCount, kNoRiver );
                // 1: the nearest point is the river's last one, past its mouth (no bank: the water leaves there).
                std::vector<uint8_t> pastMouth( boxCount, 0u );
                for ( std::size_t s = 0; s + 1u < line.size(); ++s )
                {
                    const glm::vec2 a( line[s].x, line[s].z );
                    const glm::vec2 b( line[s + 1u].x, line[s + 1u].z );
                    const glm::vec2 ab     = b - a;
                    const float     length = glm::dot( ab, ab );
                    const int32_t   x0 =
                         std::max( bx0, texelOf( std::min( a.x, b.x ) - reach, field.MinCm.x, field.Width ) );
                    const int32_t z0 =
                         std::max( bz0, texelOf( std::min( a.y, b.y ) - reach, field.MinCm.y, field.Height ) );
                    const int32_t x1 =
                         std::min( bx1, texelOf( std::max( a.x, b.x ) + reach, field.MinCm.x, field.Width ) );
                    const int32_t z1 =
                         std::min( bz1, texelOf( std::max( a.y, b.y ) + reach, field.MinCm.y, field.Height ) );
                    for ( int32_t z = z0; z <= z1; ++z )
                        for ( int32_t x = x0; x <= x1; ++x )
                        {
                            const glm::vec2 at = field.MinCm + ( glm::vec2( x, z ) + 0.5f ) * field.TexelCm;
                            const float     t =
                                 length > 0.0f ? std::clamp( glm::dot( at - a, ab ) / length, 0.0f, 1.0f ) : 0.0f;
                            const glm::vec2   off = at - ( a + t * ab );
                            const float       d2  = glm::dot( off, off );
                            const std::size_t j =
                                 static_cast<std::size_t>( z - bz0 ) * boxWidth + static_cast<std::size_t>( x - bx0 );
                            if ( d2 < nearest[j] )
                            {
                                nearest[j]   = d2;
                                nearestY[j]  = line[s].y + t * ( line[s + 1u].y - line[s].y );
                                pastMouth[j] = s + 2u == line.size() && t >= 1.0f ? 1u : 0u;
                            }
                        }
                }
                for ( int32_t z = bz0; z <= bz1; ++z )
                    for ( int32_t x = bx0; x <= bx1; ++x )
                    {
                        const std::size_t j =
                             static_cast<std::size_t>( z - bz0 ) * boxWidth + static_cast<std::size_t>( x - bx0 );
                        if ( nearestY[j] == kNoRiver )
                            continue; // out of reach of the ribbon and its bank
                        const std::size_t i        = static_cast<std::size_t>( z ) * field.Width + x;
                        const float       distance = std::sqrt( nearest[j] );
                        const float       at       = nearestY[j];
                        if ( distance <= halfWidth )
                        {
                            // Two ribbons over one texel: the deeper bed and the higher surface (as LevelAt's).
                            const float bottom = at - body.RiverDepth * RiverChannelProfile( distance / halfWidth );
                            bed[i]            = std::min( bed[i], bottom );
                            surface[i]        = std::max( surface[i], at ); // kNoRiver is the lowest float
                        }
                        else if ( pastMouth[j] == 0u )
                        {
                            const float rise = std::min( ( distance - halfWidth ) * kRiverBankSlope, kRiverBankRiseCm );
                            bank[i]          = std::min( bank[i], at + rise );
                        }
                    }
            }
            // Ground the channel only lowers and the bank never raises: a texel a landscape tile covers or a still
            // body's footprint holds (a river ending in a lake keeps the lake's floor around its mouth).
            const auto held = [&]( const std::size_t i )
            {
                if ( covered[i] != 0u )
                    return true;
                const glm::vec2 at =
                     field.MinCm + ( glm::vec2( static_cast<float>( i % field.Width ),
                                                static_cast<float>( i / field.Width ) ) + 0.5f ) * field.TexelCm;
                for ( const WaterBodyLevel& body : bodies )
                    if ( body.HasShore && at.x >= body.FootprintMinMax.x && at.y >= body.FootprintMinMax.y &&
                         at.x <= body.FootprintMinMax.z && at.y <= body.FootprintMinMax.w )
                        return true;
                return false;
            };
            for ( std::size_t i = 0; i < count; ++i )
            {
                float& ground = field.Texels[i].GroundCm;
                if ( surface[i] != kNoRiver )
                    ground = held( i ) ? std::min( ground, bed[i] ) : bed[i];
                else if ( bank[i] < std::numeric_limits<float>::max() && !held( i ) )
                    ground = bank[i];
                ground = RelativeClamp( ground, field.ReferenceLevelCm );
            }
            return surface;
        }

        // Water and land, and the signed distance between them, along each texel's level: a river's surface under
        // its ribbon (@p riverSurface, BakeChannel), else the highest still level whose footprint holds it.
        void BakeShore( WaterShoreField& field, const std::span<const WaterBodyLevel> bodies,
                        const std::vector<float>& riverSurface )
        {
            std::vector<uint8_t> water( field.Texels.size() );
            std::vector<float>   depth( field.Texels.size() );
            for ( uint32_t z = 0; z < field.Height; ++z )
                for ( uint32_t x = 0; x < field.Width; ++x )
                {
                    const std::size_t i  = static_cast<std::size_t>( z ) * field.Width + x;
                    const glm::vec2   at = field.MinCm + ( glm::vec2( x, z ) + 0.5f ) * field.TexelCm;
                    const float level = riverSurface[i] == kNoRiver ? LevelAt( bodies, field.ReferenceLevelCm, at )
                                                                     : riverSurface[i];
                    depth[i] = level - field.Texels[i].GroundCm;
                    water[i] = depth[i] > 0.0f ? 1u : 0u;
                }
            DistanceTransform toLand( field.Width, field.Height );
            DistanceTransform toWater( field.Width, field.Height );
            toLand.Run( [&]( const std::size_t i ) { return water[i] == 0u; } );
            toWater.Run( [&]( const std::size_t i ) { return water[i] != 0u; } );

            double slopes  = 0.0;
            double samples = 0.0;
            for ( std::size_t i = 0; i < field.Texels.size(); ++i )
            {
                const DistanceTransform& other = water[i] != 0u ? toLand : toWater;
                const float              sign  = water[i] != 0u ? 1.0f : -1.0f;
                const int32_t            from  = other.Nearest( i );
                WaterShoreField::Texel&  texel = field.Texels[i];
                texel.ShoreDistanceCm          = sign * kShoreFarCm;
                texel.ShoreDirX                = 0.0f;
                texel.ShoreDirZ                = 0.0f;
                if ( from == kNoIndex )
                    continue;
                const float shore = ( other.DistanceTexels( i ) - 0.5f ) * field.TexelCm;
                if ( shore >= kShoreFarCm )
                    continue;
                texel.ShoreDistanceCm = sign * shore;
                const auto      width = static_cast<int32_t>( field.Width );
                const auto      here  = static_cast<int32_t>( i );
                const glm::vec2 to( static_cast<float>( from % width - here % width ),
                                    static_cast<float>( from / width - here / width ) );
                const glm::vec2 landward = sign * to / glm::length( to );
                texel.ShoreDirX          = landward.x;
                texel.ShoreDirZ          = landward.y;
                if ( water[i] != 0u && shore < kBeachCm )
                {
                    slopes += depth[i] / std::max( shore, 0.5f * field.TexelCm );
                    samples += 1.0;
                }
            }
            field.BeachSlope =
                 samples > 0.0 ? std::clamp( static_cast<float>( slopes / samples ), 0.01f, 0.3f ) : 0.0f;
        }
    } // namespace

    Common::ResultStr<std::shared_ptr<const WaterShoreField>>
    BakeWaterShoreField( const std::span<const World::Landscape::LandscapeRayTile> ground,
                         const std::span<const WaterBodyLevel> bodies, const float spacingCm,
                         const WaterShoreField* const base )
    {
        using Field = std::shared_ptr<const WaterShoreField>;
        if ( bodies.empty() )
            return Common::MakeError<Field>( "water shore field: no body" );
        bool anyGround = false;
        for ( const World::Landscape::LandscapeRayTile& tile : ground )
            anyGround = anyGround || tile.Heights != nullptr;
        if ( anyGround && !( spacingCm > 0.0f ) )
            return Common::MakeError<Field>( "water shore field: the landscape spacing must be above 0" );

        auto   field = std::make_shared<WaterShoreField>();
        Bounds bodyBounds;
        float  lowest = std::numeric_limits<float>::max();
        float  widest = -1.0f;
        bool anyShore = false;
        for ( const WaterBodyLevel& body : bodies )
        {
            const glm::vec2 low( body.FootprintMinMax.x, body.FootprintMinMax.y );
            const glm::vec2 high( body.FootprintMinMax.z, body.FootprintMinMax.w );
            bodyBounds.Add( low, high );
            lowest           = std::min( lowest, body.StillLevelCm );
            const float area = ( high.x - low.x ) * ( high.y - low.y );
            // The widest standing water; of a world of rivers alone, the widest river.
            if ( ( body.HasShore && !anyShore ) || ( body.HasShore == anyShore && area > widest ) )
            {
                anyShore                = body.HasShore;
                widest                  = area;
                field->ReferenceLevelCm = body.StillLevelCm;
            }
        }
        field->OpenSeaFloorCm = RelativeClamp( lowest - kOpenSeaDepthCm, field->ReferenceLevelCm );

        Bounds landscape;
        for ( const World::Landscape::LandscapeRayTile& tile : ground )
            if ( tile.Heights != nullptr )
            {
                const Bounds b = TileBounds( tile );
                landscape.Add( b.Min, b.Max );
            }
        // The grid: the landscape under the bodies and every river's box (its channel and banks).
        Bounds grid;
        bool   anyRiver = false;
        for ( const WaterBodyLevel& body : bodies )
            if ( body.RiverPoints.size() >= 2u && body.RiverWidth > 0.0f )
            {
                grid.Add( glm::vec2( body.FootprintMinMax.x, body.FootprintMinMax.y ),
                          glm::vec2( body.FootprintMinMax.z, body.FootprintMinMax.w ) );
                anyRiver = true;
            }
        const glm::vec2 landLo      = glm::max( landscape.Min, bodyBounds.Min );
        const glm::vec2 landHi      = glm::min( landscape.Max, bodyBounds.Max );
        const bool      groundUnder = anyGround && landLo.x < landHi.x && landLo.y < landHi.y;
        if ( groundUnder )
            grid.Add( landLo, landHi );
        if ( !groundUnder && !anyRiver )
        {
            field->MinCm   = bodyBounds.Min;
            field->TexelCm = 100.0f;
            field->Width   = 1u;
            field->Height  = 1u;
            field->Texels.push_back( { field->OpenSeaFloorCm, kShoreFarCm, 0.0f, 0.0f } );
            Finish( *field, base );
            return Common::MakeSuccess( Field( std::move( field ) ) );
        }
        const glm::vec2 extent = grid.Max - grid.Min;
        field->MinCm           = grid.Min;
        field->TexelCm         = std::max( anyGround ? spacingCm : kRiverFlowCmPerTexel,
                                           std::max( extent.x, extent.y ) / static_cast<float>( kShoreFieldMaxTexels ) );
        const auto count = [&]( const float side ) {
            return std::clamp( static_cast<uint32_t>( std::ceil( side / field->TexelCm ) ), 1u,
                               kShoreFieldMaxTexels );
        };
        field->Width  = count( extent.x );
        field->Height = count( extent.y );
        field->Texels.resize( static_cast<std::size_t>( field->Width ) * field->Height );
        const std::vector<uint8_t> covered      = BakeGround( *field, ground );
        const std::vector<float>   riverSurface = BakeChannel( *field, bodies, covered );
        BakeShore( *field, bodies, riverSurface );
        Finish( *field, base );
        return Common::MakeSuccess( Field( std::move( field ) ) );
    }

    uint64_t PackShoreTexel( const WaterShoreField::Texel& texel, const float referenceLevelCm ) noexcept
    {
        return glm::packHalf4x16( glm::vec4( texel.GroundCm - referenceLevelCm, texel.ShoreDistanceCm,
                                             texel.ShoreDirX, texel.ShoreDirZ ) );
    }

    WaterShoreSample SampleWaterShoreField( const WaterShoreField& field, const glm::vec2 worldXZ ) noexcept
    {
        const glm::vec2 size( static_cast<float>( field.Width ), static_cast<float>( field.Height ) );
        const glm::vec2 inside =
             glm::clamp( ( worldXZ - field.MinCm ) / field.TexelCm - 0.5f, glm::vec2( 0.0f ), size - 1.0f );
        const glm::vec2 low = glm::floor( inside );
        const glm::vec2 f   = inside - low;
        const auto      x0  = static_cast<uint32_t>( low.x );
        const auto      z0  = static_cast<uint32_t>( low.y );
        const uint32_t  x1  = std::min( x0 + 1u, field.Width - 1u );
        const uint32_t  z1  = std::min( z0 + 1u, field.Height - 1u );
        const auto      at  = [&]( const uint32_t x, const uint32_t z )
        {
            const WaterShoreField::Texel& t = field.Texels[static_cast<std::size_t>( z ) * field.Width + x];
            return glm::vec4( t.GroundCm, t.ShoreDistanceCm, t.ShoreDirX, t.ShoreDirZ );
        };
        const glm::vec4 t = glm::mix( glm::mix( at( x0, z0 ), at( x1, z0 ), f.x ),
                                      glm::mix( at( x0, z1 ), at( x1, z1 ), f.x ), f.y );
        // Past the field the floor falls by the skirt and the shore recedes (WaterDepthField.glslh WaterShoreAt).
        const float      beyond = glm::length( worldXZ - ( field.MinCm + ( inside + 0.5f ) * field.TexelCm ) );
        WaterShoreSample sample;
        sample.GroundCm = std::max( t.x - kShoreSkirtSlope * beyond, std::min( t.x, field.OpenSeaFloorCm ) );
        sample.ShoreDistanceCm = std::clamp( t.y + beyond, -kShoreFarCm, kShoreFarCm );
        sample.ShoreDirection  = glm::vec2( t.z, t.w );
        return sample;
    }
} // namespace Desert::Water
