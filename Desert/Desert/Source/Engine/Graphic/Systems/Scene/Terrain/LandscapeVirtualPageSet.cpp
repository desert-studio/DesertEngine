#include "LandscapeVirtualPageSet.hpp"

#include <algorithm>
#include <array>

namespace Desert::Graphic::System
{
    namespace
    {
        // What one descent reads; built once per call of SelectLandscapeVirtualPages.
        struct Descent
        {
            const LandscapeVirtualPageLayout&           Layout;
            const LandscapeVirtualPageView&             View;
            std::span<const LandscapeVirtualPageGround> Ground;
            float                                       Texel0    = 0.0f; // cm per mip0 texel
            float                                       LevelBias = 0.0f;
            bool                                        WithGuard = false; // descend the guard band too
        };

        // The ground rectangles a page may overlap: indices into Descent::Ground, or every rectangle when Indices
        // is null. A page's overlapping set is a subset of its parent's, so the descent narrows it level by level.
        struct Candidates
        {
            const uint32_t* Indices = nullptr;
            uint32_t        Count   = 0u;
        };

        // The overlapping rectangles a page hands to its children on the stack (bytes per recursion level: 4 x
        // this).
        inline constexpr uint32_t kCandidatesPerPage = 64u;

        // The side of a level's page grid.
        [[nodiscard]] uint32_t LevelSide( const LandscapeVirtualPageLayout& layout, const uint32_t mip ) noexcept
        {
            return std::max( layout.Mip0Pages >> mip, 1u );
        }

        // Where the box lies against the frustum at side-plane scale s, in clip space: every corner failing one of
        // x >= -s w, x <= s w, y >= -s w, y <= s w, w > 0 puts the box outside.
        [[nodiscard]] bool BoxOutside( const glm::vec4 ( &corners )[8], const float s ) noexcept
        {
            bool left = true, right = true, bottom = true, top = true, behind = true;
            for ( const glm::vec4& c : corners )
            {
                const float sw = s * c.w;
                left           = left && c.x < -sw;
                right          = right && c.x > sw;
                bottom         = bottom && c.y < -sw;
                top            = top && c.y > sw;
                behind         = behind && !( c.w > 0.0f );
            }
            return left || right || bottom || top || behind;
        }

        // The page's level and below: Visible always, Guard only when d.WithGuard. A page outside the volume, over
        // no ground or finer than its box's view level is skipped with its children (their boxes lie inside its
        // box, so they fail the same test).
        void Descend( const Descent& d, const Candidates candidates, const uint32_t mip, const uint32_t x,
                      const uint32_t y, const bool top, bool inVisible, LandscapeVirtualPageSet& out ) noexcept
        {
            const LandscapeVirtualPageLayout& layout = d.Layout;
            const uint32_t                    side   = LevelSide( layout, mip );
            const float                       page   = layout.Extent / static_cast<float>( side );
            const float                       x0     = layout.Origin.x + static_cast<float>( x ) * page;
            const float                       z0     = layout.Origin.y + static_cast<float>( y ) * page;
            const float                       x1     = x0 + page;
            const float                       z1     = z0 + page;

            // The box: the page's rectangle x the heights of every ground rectangle it overlaps. Only the parent's
            // candidates can overlap (the page lies inside its parent); the ones that do are this page's
            // children's candidates when they fit the stack list, else the children scan the parent's candidates
            // again.
            std::array<uint32_t, kCandidatesPerPage> overlapping;
            uint32_t                                 overlapCount = 0u;
            float                                    heightMin    = 0.0f;
            float                                    heightMax    = 0.0f;
            const uint32_t                           candidateCount =
                 candidates.Indices ? candidates.Count : static_cast<uint32_t>( d.Ground.size() );
            for ( uint32_t c = 0u; c < candidateCount; ++c )
            {
                const uint32_t                    index = candidates.Indices ? candidates.Indices[c] : c;
                const LandscapeVirtualPageGround& g     = d.Ground[index];
                if ( !( g.Rect.x < x1 && x0 < g.Rect.z && g.Rect.y < z1 && z0 < g.Rect.w ) )
                    continue;
                heightMin = overlapCount > 0u ? std::min( heightMin, g.HeightMin ) : g.HeightMin;
                heightMax = overlapCount > 0u ? std::max( heightMax, g.HeightMax ) : g.HeightMax;
                if ( overlapCount < kCandidatesPerPage )
                    overlapping[overlapCount] = index;
                ++overlapCount;
            }
            if ( overlapCount == 0u )
                return;
            const Candidates childCandidates =
                 overlapCount <= kCandidatesPerPage ? Candidates{ overlapping.data(), overlapCount } : candidates;

            const glm::vec3 boxMin( x0, heightMin, z0 );
            const glm::vec3 boxMax( x1, heightMax, z1 );

            // The volume. The top page is in Visible whatever the view; below it a page in the frustum is Visible,
            // one only in the guard band is Guard (and so is everything under it).
            if ( !top )
            {
                glm::vec4 corners[8];
                for ( uint32_t i = 0u; i < 8u; ++i )
                {
                    const glm::vec3 p( ( i & 1u ) ? boxMax.x : boxMin.x, ( i & 2u ) ? boxMax.y : boxMin.y,
                                       ( i & 4u ) ? boxMax.z : boxMin.z );
                    corners[i] = d.View.ViewProjection * glm::vec4( p, 1.0f );
                }
                if ( inVisible && BoxOutside( corners, 1.0f ) )
                    inVisible = false;
                if ( !inVisible && ( !d.WithGuard || BoxOutside( corners, kLandscapeVirtualGuardScale ) ) )
                    return;
            }

            // The level: the view level of the box's nearest point, clamped to the pyramid, floored.
            const glm::vec3 nearest  = glm::clamp( d.View.Eye, boxMin, boxMax );
            const float     distance = glm::length( d.View.Eye - nearest );
            const float     level    = glm::clamp(
                 LandscapeVirtualViewLevel( d.Texel0, distance, d.View.PixelAngle, d.View.MipBias + d.LevelBias ),
                 0.0f, static_cast<float>( layout.Mips - 1u ) );
            const auto floorLevel = static_cast<uint32_t>( level );
            if ( mip < floorLevel )
                return;

            ( inVisible ? out.Visible : out.Guard ).push_back( LandscapeVirtualPageId{ mip, x, y } );
            if ( mip == floorLevel || mip == 0u )
                return;

            // The children: four cells of the next finer grid, or the one cell when that grid is no finer.
            const uint32_t child     = mip - 1u;
            const uint32_t childSide = LevelSide( layout, child );
            if ( childSide == side )
            {
                Descend( d, childCandidates, child, x, y, false, inVisible, out );
                return;
            }
            for ( uint32_t cy = 0u; cy < 2u; ++cy )
                for ( uint32_t cx = 0u; cx < 2u; ++cx )
                    Descend( d, childCandidates, child, x * 2u + cx, y * 2u + cy, false, inVisible, out );
        }

        // One descent of every top-level page at the descent's bias.
        void Select( const Descent& d, LandscapeVirtualPageSet& out ) noexcept
        {
            out.Visible.clear();
            out.Guard.clear();
            const uint32_t topMip = d.Layout.Mips - 1u;
            const uint32_t side   = LevelSide( d.Layout, topMip );
            for ( uint32_t y = 0u; y < side; ++y )
                for ( uint32_t x = 0u; x < side; ++x )
                    Descend( d, Candidates{}, topMip, x, y, true, true, out );
        }

        // Coarse level first, then Y, then X.
        [[nodiscard]] bool PageOrder( const LandscapeVirtualPageId& a, const LandscapeVirtualPageId& b ) noexcept
        {
            if ( a.Mip != b.Mip )
                return a.Mip > b.Mip;
            if ( a.Y != b.Y )
                return a.Y < b.Y;
            return a.X < b.X;
        }
    } // namespace

    void SelectLandscapeVirtualPages( const LandscapeVirtualPageLayout&                 layout,
                                      const LandscapeVirtualPageView&                   view,
                                      const std::span<const LandscapeVirtualPageGround> ground,
                                      LandscapeVirtualPageSet&                          out ) noexcept
    {
        out.Visible.clear();
        out.Guard.clear();
        out.LevelBias = 0.0f;
        // Mip0Pages and PageTexels of 0 leave texel0 undefined: the same empty set as the three named cases.
        if ( layout.Mips == 0u || layout.Capacity == 0u || !( layout.Extent > 0.0f ) || layout.Mip0Pages == 0u ||
             layout.PageTexels == 0u )
            return;

        Descent d{ layout, view, ground };
        d.Texel0 =
             layout.Extent / ( static_cast<float>( layout.Mip0Pages ) * static_cast<float>( layout.PageTexels ) );

        // The smallest bias, in whole steps, at which Visible fits the pool. A set of top-level pages only cannot
        // shrink further: the loop stops there whatever its size.
        for ( uint32_t step = 0u;; ++step )
        {
            d.LevelBias = static_cast<float>( step ) * kLandscapeVirtualLevelBiasStep;
            Select( d, out );
            if ( out.Visible.size() <= layout.Capacity )
                break;
            const bool onlyTop =
                 std::all_of( out.Visible.begin(), out.Visible.end(),
                              [&]( const LandscapeVirtualPageId& p ) { return p.Mip == layout.Mips - 1u; } );
            if ( onlyTop )
                break;
        }

        // Guard at the final bias: the same descent through the widened frustum.
        d.WithGuard = true;
        Select( d, out );
        out.LevelBias = d.LevelBias;

        std::sort( out.Visible.begin(), out.Visible.end(), PageOrder );
        std::sort( out.Guard.begin(), out.Guard.end(), PageOrder );
    }
} // namespace Desert::Graphic::System
