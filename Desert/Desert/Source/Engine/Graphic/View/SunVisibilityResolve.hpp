#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Engine/Graphic/Materials/SceneResources.hpp>
#include <Engine/Graphic/RDG/RDGResources.hpp>

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>

namespace Desert::Graphic::RDG
{
    class Builder;
}

namespace Desert::Graphic
{
    // THE SUN'S SCREEN VISIBILITY (GRASS-AA-PAR; A. Keller, W. Heidrich, "Interleaved Sampling", EGSR 2001;
    // J. Jimenez, "Next Generation Post Processing in Call of Duty: Advanced Warfare", SIGGRAPH 2014 - interleaved
    // gradient noise and the reconstruction that goes with it).
    //
    // The sun's two screen estimators take ONE sample set per pixel: the contact march starts at an offset dithered
    // by the pixel (Common/ContactShadow.glslh), the screen mask casts a handful of cone rays hashed by the pixel
    // (Programs/Shadows/VirtualShadowMapProject.shader). Interleaved sampling is half of a method: the other half is
    // the reconstruction over the pixels that hold the other sample sets. This node is that half. It owns the sun's
    // visibility between the estimators and the lighting, reads no history, no frame index and no jitter, and runs
    // the same in every anti-aliasing method, so a view without a temporal method lights from the same integral a
    // view with one converges to.
    //
    // THE TEXTURE (the node's result, "Shadows.SunVisibility", two UNORM8 channels at the render extent):
    //   r  the sun's screen mask, reconstructed. 1 where the sun is not a screen mask (Inputs.SunMask invalid): the
    //      lighting then keeps its cascades and never reads r.
    //   g  the sun's contact shadow factor (ContactShadowFactor of Common/ContactShadow.glslh for the sun, with the
    //      receiver's subsurface fade and the hit texel's casting bit), reconstructed. 1 on a pixel no march ran for.
    //
    // THE PASSES (three compute passes in the Shadows GPU stat, in this order, before the deferred lighting):
    //   "Shadows: Sun Contact Trace"      program kSunContactTraceShaderName
    //        reads   GBufferDepthTexture, GBufferShadingWordTexture, GBufferBTexture (the lighting's names and
    //                decode: Programs/Deferred/DeferredLighting.shader), ShadowUB (binding 7: ContactShadowView,
    //                SunContactShadow, packed from Inputs.Contact), SunContactTraceViewUB (binding 5, std140: the
    //                SunContactTraceView the contact march projects with), SunMaskTexture
    //        writes  SunVisibilityRaw (rg): r = SunMaskTexture's r as is (1 when m_PushConstants.SunDirection.w is
    //                0), g = the contact factor of the pixel, marched exactly as the lighting marched it: the same
    //                include, the same dither, the same step count; a pixel that does not receive the sun, or whose
    //                mask is 0 and whose model transmits nothing, writes g = 1 and marches nothing.
    //        push    m_PushConstants.SunDirection: xyz = the direction the sun's light travels (the lighting's
    //                LightDirection.xyz; L = -xyz), w = 1 when SunMaskTexture is the sun's screen mask, 0 when not.
    //   "Shadows: Sun Visibility Filter X", "Shadows: Sun Visibility Filter Y"   program kSunVisibilityFilterShaderName
    //        reads   SunVisibilityIn (rg), GBufferDepthTexture
    //        writes  SunVisibilityOut (rg)
    //        push    m_PushConstants.Axis: (1, 0) for X, (0, 1) for Y.
    //        Five taps on the axis (the pixel and two each way), equal weights, a tap counted only when its view
    //        depth is within 3 % of the centre's (the canopy's neighbours are, a wall behind the field is not);
    //        g skips a tap whose raw r is 0 (no march ran there). No tap accepted but the centre = the centre's value.
    //   Slot names above are the programs' binding names; the C++ side spells each once, in the node's parameter
    //   struct in SunVisibilityResolve.cpp.
    //
    // THE READER. Programs/Deferred/DeferredLighting.shader binds the result as kSunVisibilityTextureName and reads
    // it by texelFetch at the fragment: r where it fetched the sun's screen mask, g where it marched the sun's
    // contact shadow. It no longer binds the raw mask and no longer marches for the sun. Local lights, the forward
    // passes, water and MegaLights keep Common/ContactShadow.glslh as it is.

    /// The compute program that marches the sun's contact shadow per pixel and carries the raw mask beside it.
    inline constexpr std::string_view kSunContactTraceShaderName = "SunContactTrace";

    /// The compute program of one axis of the reconstruction.
    inline constexpr std::string_view kSunVisibilityFilterShaderName = "SunVisibilityFilter";

    /// The deferred lighting's binding of the node's result (replaces its ScreenShadowMaskTexture binding).
    inline constexpr std::string_view kSunVisibilityTextureName = "SunVisibilityTexture";

    /// The trace's view block (SunContactTrace.shader SunContactTraceViewUB, binding 5, std140: two mat4): the two
    /// matrices the deferred lighting's DeferredUB carries under the same names (MaterialDeferredLighting.hpp), so
    /// the march projects exactly as the lighting's did. A zero matrix is no projection: the node refuses it.
    struct SunContactTraceView
    {
        glm::mat4 InverseJitteredViewProjection{ 0.0f }; ///< ViewFrame::InvJitteredViewProjection
        glm::mat4 JitteredWorldToClip{ 0.0f };           ///< ViewFrame::JitteredViewProjection
    };
    static_assert( sizeof( SunContactTraceView ) == 2 * 64, "SunContactTraceViewUB is two std140 mat4" );

    /// What one frame gives the node. Every texture is at the render extent.
    struct SunVisibilityInputs
    {
        RDG::TextureRef Depth;           ///< the G-buffer's device depth (GBufferDepthTexture)
        RDG::TextureRef ShadingWord;     ///< the G-buffer's shading word (GBufferShadingWordTexture)
        RDG::TextureRef NormalRoughness; ///< the G-buffer's world normal and roughness (GBufferBTexture)
        /// The sun's raw screen mask; invalid when the sun is shadowed by cascades, and the node then writes r = 1.
        RDG::TextureRef SunMask;
        /// The direction the sun's light travels, world space, unit length (the lighting's LightDirection).
        std::array<float, 3> SunDirection{ 0.0f, -1.0f, 0.0f };
        /// The view's contact march, the deferred lighting's own (DeferredShadowInput::Contact): the node packs it
        /// into the trace's ShadowUB (SceneResources::PackContactShadow), the only members the march reads.
        SceneResources::ContactShadowSettings Contact{};
        SunContactTraceView                   View{}; ///< the view block the march projects with
        uint32_t                              Width  = 0; ///< the render extent
        uint32_t                              Height = 0;
    };

    /// The owner of the sun's screen visibility between its estimators and the lighting. Stateless across frames:
    /// the programs are created on first use and kept; nothing of a frame survives it.
    class SunVisibilityResolve
    {
    public:
        SunVisibilityResolve();
        ~SunVisibilityResolve();
        SunVisibilityResolve( const SunVisibilityResolve& )            = delete;
        SunVisibilityResolve& operator=( const SunVisibilityResolve& ) = delete;

        /// Adds the three passes and returns "Shadows.SunVisibility". The caller adds it once per view per frame,
        /// after the G-buffer and the sun's mask exist and before the deferred lighting, whenever the view marches
        /// contact shadows or the sun is a screen mask. An error is a program that did not load or a pass the graph
        /// refused; the caller returns it as the frame's error - there is no other route to the sun's visibility.
        [[nodiscard]] Common::ResultStr<RDG::TextureRef> AddPasses( RDG::Builder&              graph,
                                                                    const SunVisibilityInputs& inputs ) const;

    private:
        struct Program;
        std::unique_ptr<Program> m_Program;
    };
} // namespace Desert::Graphic
