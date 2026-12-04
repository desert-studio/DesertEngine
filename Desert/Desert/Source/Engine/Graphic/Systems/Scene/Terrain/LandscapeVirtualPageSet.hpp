#pragma once

// THE PAGES A VIEW READS (GRASS-FLICKER-TSR50-R): the landscape virtual texture's resident set as a pure function of
// the view. No feedback, no history: the same layout, view and ground give the same set on any frame, after any
// path, so a replayed camera move reads the pages the first move read.
//
// THE LEVEL, one formula on both sides: a point at distance d (cm, in 3D) from the eye reads no finer than
//     LandscapeVirtualViewLevel = log2( d * PixelAngle / texel0 ) + MipBias + LevelBias
// (texel0 = Extent / ( Mip0Pages * PageTexels ), cm per mip0 texel). Common/LandscapeVirtualTexture.glslh takes the
// max of this and the pixel's footprint level, so a pixel never asks for a page finer than the one selected here
// for the nearest point of that page's box: every page a pixel reads is in Visible by construction.
//
// Implemented in LandscapeVirtualPageSet.cpp; the one caller is LandscapeVirtualTexture::AddPasses.

#include <cstdint>
#include <span>
#include <vector>

#include <glm/glm.hpp>

namespace Desert::Graphic::System
{
    // The guard band: the frustum's four side planes pushed out to |x|, |y| <= kLandscapeVirtualGuardScale * w in
    // clip space. Pages in it and not on screen are prefetched under the per-frame update budget.
    inline constexpr float kLandscapeVirtualGuardScale = 1.25f;

    // The step LevelBias rises by while the Visible set does not fit the pool.
    inline constexpr float kLandscapeVirtualLevelBiasStep = 0.25f;

    // The virtual square and the pool it is cached in (LandscapeVirtualTexture::ResetLayout).
    struct LandscapeVirtualPageLayout
    {
        glm::vec2 Origin{ 0.0f };    // x, z (cm) of the square's corner
        float     Extent     = 0.0f; // cm, the square's side
        uint32_t  Mips       = 0u;   // levels; level Mips - 1 is one page
        uint32_t  Mip0Pages  = 0u;   // pages along the side at level 0 (a power of two)
        uint32_t  PageTexels = 0u;   // texels along a page's side, without its border
        uint32_t  Capacity   = 0u;   // pool slots the Visible set may fill
    };

    // The view the ground is drawn for.
    struct LandscapeVirtualPageView
    {
        glm::mat4 ViewProjection{ 1.0f }; // world (cm) to clip, unjittered
        glm::vec3 Eye{ 0.0f };            // cm
        float     PixelAngle = 0.0f;      // radians a render pixel spans: 2 / ( |Projection[1][1]| * render height )
        float     MipBias    = 0.0f;      // the view's MaterialMipBias
    };

    // The world heights the ground can take over a rectangle (one queued landscape tile).
    struct LandscapeVirtualPageGround
    {
        glm::vec4 Rect{ 0.0f };     // x0, z0, x1, z1 (cm)
        float     HeightMin = 0.0f; // cm
        float     HeightMax = 0.0f; // cm
    };

    // One page: level and its cell in that level's grid ( side = max( Mip0Pages >> Mip, 1 ) ).
    struct LandscapeVirtualPageId
    {
        uint32_t Mip = 0u;
        uint32_t X   = 0u;
        uint32_t Y   = 0u;

        bool operator==( const LandscapeVirtualPageId& ) const = default;
    };

    // The selection. Both lists are ancestor-closed (a page's parents up to the top come before it), coarse level
    // first, then Y, then X: the order is part of the function.
    struct LandscapeVirtualPageSet
    {
        std::vector<LandscapeVirtualPageId> Visible;          // inside the frustum: resident before the frame draws
        std::vector<LandscapeVirtualPageId> Guard;            // inside the guard band only: prefetched
        float                               LevelBias = 0.0f; // >= 0, a multiple of kLandscapeVirtualLevelBiasStep
    };

    // THE LEVEL (see the file comment). @p distance in cm, clamped below at one texel0 so the log is finite.
    [[nodiscard]] inline float LandscapeVirtualViewLevel( const float texel0, const float distance,
                                                          const float pixelAngle, const float bias ) noexcept
    {
        const float footprint = glm::max( distance, texel0 ) * pixelAngle / texel0;
        return glm::log2( glm::max( footprint, 1.0e-6f ) ) + bias;
    }

    // THE SET. A page of level m is selected when its box (its rectangle on the ground x the heights of every
    // @p ground rectangle it overlaps; a page over no ground is never selected) meets the volume and
    //     m >= floor( clamp( LandscapeVirtualViewLevel( texel0, nearest distance from Eye to the box, PixelAngle,
    //                                                    MipBias + LevelBias ), 0, Mips - 1 ) ).
    // The descent starts at the top page, which is always in Visible. Visible uses the frustum (the four side planes
    // and w > 0; no far plane), Guard the same planes at kLandscapeVirtualGuardScale, less Visible. LevelBias is the
    // smallest multiple of kLandscapeVirtualLevelBiasStep at which Visible.size() <= layout.Capacity; Guard is built
    // at that bias. @p out is cleared first and reuses its storage. A layout with Mips == 0, Capacity == 0 or
    // Extent <= 0 selects nothing.
    void SelectLandscapeVirtualPages( const LandscapeVirtualPageLayout&           layout,
                                      const LandscapeVirtualPageView&             view,
                                      std::span<const LandscapeVirtualPageGround> ground,
                                      LandscapeVirtualPageSet&                    out ) noexcept;
} // namespace Desert::Graphic::System
