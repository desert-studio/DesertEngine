#pragma once

#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>

#include <cstdint>

namespace Desert::Graphic
{
    // THE ONE SOURCE of the attachment formats every pipeline drawing into the view's targets is built against
    // (RDG-correct, UE-style: the graph owns the images, a pipeline knows only formats; a pipeline on a view
    // target never names the Framebuffer - census NoViewTargetPipelineNamesAFramebuffer). The scene target:
    // scene colour, the view's velocity and its responsive-AA mask (graph transients, ViewRasterTargets.hpp), scene
    // depth. The G-buffer: A,
    // B, C, Emissive, velocity, depth. Samples 1: a pipeline binds its variant for the open pass's count
    // (VulkanPipeline::GetVkPipelineFor).
    // MERGE NOTE (GBUF1): slot 2 is kGBufferShadingWord on task/GBUF1 - take GBUF1's name there.
    inline RenderTargetLayout SceneTargetLayout()
    {
        return RenderTargetLayout{
             { ViewTargetFormats::kSceneColor, ViewTargetFormats::kVelocity, ViewTargetFormats::kResponsiveAA,
               ViewTargetFormats::kThinGeometryCoverage },
             ViewTargetFormats::kSceneDepth,
             1 };
    }

    // The scene target's depth ALONE: the forward view's depth prepass (UE DepthPass, SceneRenderer::
    // AddFrameForwardDepthPrepass) draws into it before the base pass, which then tests CloserOrEqual and writes
    // none.
    // THE DISPLAY OVERLAY (UE: the editor primitives composited over the tonemapped image, depth-tested against
    // the scene): the final image (every AA mode's output has the tonemap's format) with the OUTPUT-extent scene
    // depth, read-only. DebugDrawRenderer's lines and points draw here.
    inline RenderTargetLayout DisplayOverlayLayout()
    {
        static_assert( ViewTargetFormats::kFXAA == ViewTargetFormats::kTonemap &&
                            ViewTargetFormats::kSMAABlend == ViewTargetFormats::kTonemap,
                       "the display overlay's pipelines are built against one final-image format" );
        return RenderTargetLayout{ { ViewTargetFormats::kTonemap }, ViewTargetFormats::kSceneDepth, 1 };
    }

    inline RenderTargetLayout SceneDepthLayout()
    {
        return RenderTargetLayout{ {}, ViewTargetFormats::kSceneDepth, 1 };
    }

    inline RenderTargetLayout GBufferLayout()
    {
        return RenderTargetLayout{ { ViewTargetFormats::kGBufferA, ViewTargetFormats::kGBufferB,
                                     ViewTargetFormats::kGBufferShadingWord, ViewTargetFormats::kGBufferEmissive,
                                     ViewTargetFormats::kVelocity, ViewTargetFormats::kThinGeometryCoverage },
                                   ViewTargetFormats::kGBufferDepth,
                                   1 };
    }

    // GRASS-FLICKER-FINAL: the targets of BOTH grass visibility resolves ("Grass: Visibility Resolve", the
    // blades', and "Grass: Mesh Visibility Resolve", the mesh grass cards'; SceneRenderer::
    // AddFrameGrassVisibilityResolve): the G-buffer's slots and, after the last of them, the grass edge
    // ("Grass.BladeEdge") - output location 6 of the (GrassBlade x VisibilityResolve) and (Instanced x
    // VisibilityResolve) cells (Shaders Mesh/Surface/GBufferOutputs.glslh oBladeEdge: a blade's hull, a masked
    // card's clip line). Built FROM GBufferLayout, as the frame appends the target to the G-buffer's own: a slot
    // added to the G-buffer moves both. The virtual geometry resolve and every G-buffer fill stay on
    // GBufferLayout - their cells declare no such output.
    inline RenderTargetLayout GrassBladeResolveLayout()
    {
        RenderTargetLayout layout = GBufferLayout();
        layout.ColorFormats.emplace_back( ViewTargetFormats::kBladeEdge );
        return layout;
    }

    // The G-buffer's depth ALONE: the deferred view's early-Z pass ("Deferred: Masked Depth Prepass", "Deferred:
    // Terrain Depth Prepass"; UE DepthPass) draws into it before the G-buffer fill, which then tests it and writes
    // none.
    inline RenderTargetLayout GBufferDepthLayout()
    {
        return RenderTargetLayout{ {}, ViewTargetFormats::kGBufferDepth, 1 };
    }

    // "Deferred: Decals" (System::DecalRenderer): DBufferA, B, C and NO depth - the pass samples the prepass depth
    // to find each receiver, it never tests against it.
    inline RenderTargetLayout DBufferLayout()
    {
        return RenderTargetLayout{
             { ViewTargetFormats::kDBufferA, ViewTargetFormats::kDBufferB, ViewTargetFormats::kDBufferC }, {}, 1 };
    }

    // The translucent front layer's G-buffer ("Translucency: Front Layer G-buffer", Mesh/Surface/Pass_FrontLayer.glslh;
    // UE FrontLayerTranslucency GBufferA + SceneDepth): the G-buffer normal slot's format (normal + roughness, read by
    // the reflection trace exactly as the opaque one), the view's velocity format (the reflection denoiser's
    // reprojection), the G-buffer depth format. All graph transients of the frame.
    inline RenderTargetLayout FrontLayerTargetLayout()
    {
        return RenderTargetLayout{ { ViewTargetFormats::kGBufferB, ViewTargetFormats::kVelocity },
                                   ViewTargetFormats::kGBufferDepth,
                                   1 };
    }
    // The graph-provided colour slots: velocity after each framebuffer's own colours.
    // The scene target's responsive-AA mask after it (no G-buffer slot: only translucency writes it).
    inline constexpr uint32_t kSceneTargetVelocitySlot     = 1;
    inline constexpr uint32_t kSceneTargetResponsiveAASlot = 2;
    inline constexpr uint32_t kGBufferVelocitySlot         = 4;
    // The thin-geometry coverage after them on both (written by the passes that write the view's depth).
    inline constexpr uint32_t kSceneTargetThinGeometryCoverageSlot = 3;
    inline constexpr uint32_t kGBufferThinGeometryCoverageSlot     = 5;
} // namespace Desert::Graphic
