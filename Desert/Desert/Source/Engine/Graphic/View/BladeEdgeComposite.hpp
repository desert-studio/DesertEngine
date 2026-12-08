#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Engine/Graphic/RDG/RDGResources.hpp>

#include <memory>

namespace Desert::Graphic::RDG
{
    class Builder;
}

// GRASS-ROOT - THE BLADE EDGE COMPOSITE (E. Persson, "Geometry Buffer Anti-Aliasing" and "Phone-wire AA",
// GPU Pro 3, 2012: a thin primitive's edge is antialiased from the distance its own geometry knows, not from
// samples and not from history).
//
// WHAT IT IS. A grass surface's coverage of a pixel is a value of the frame. The two grass resolves rebuild the
// grass that owns each pixel and write, into the transient "Grass.BladeEdge", where its nearest edge runs and how
// opaque it is: "Grass: Visibility Resolve" a blade's hull, "Grass: Mesh Visibility Resolve" a masked card's clip
// line (an unmasked card owns no edge). The format and all the arithmetic are the shader contract
// Editor/Resources/Shaders/Common/BladeEdgeCoverage.glslh; C++ only creates the target, clears it and adds the
// one reader.
//
// TWO WRITERS, ONE READER (GRASS-FLICKER-FINAL). The target is the LAST colour slot of both grass resolves
// (GrassBladeResolveLayout, output location 6) and of no other pass: the virtual geometry resolve and every
// G-buffer fill leave it out. The graph declares it once, ahead of the first grass resolve of the frame, and clears
// it in a node of its own ("Grass: Blade Edge Clear"); both resolves load it, so a faulted resolve leaves "no grass
// owns any pixel" instead of a target without contents (RDG/RDGFault.hpp). Its only reader is the compute node
// "Grass: Edge Composite" below.
//
// WHERE IT RUNS. After the lighting, on the render-extent scene colour, BEFORE the frame's resolve
// (SceneRenderer::AddFrameTemporal, ahead of the spatial / temporal fork): the spatial upscale, TAA, TSR and a
// frame with no method all start from the composited colour. The scene depth is read for the order of the
// surfaces at an edge (the contract's BladeEdgeInFront: a blade's area shows only over what is behind the blade);
// depth and velocity are not written: a pixel still belongs to the surface the raster gave it to. The node runs
// when either grass resolve ran; a frame that added neither (no blade and no mesh grass drawn through the
// visibility buffer) has no "Grass.BladeEdge" (FrameTransients::BladeEdge stays invalid) and adds no node.
//
// NO STATE BETWEEN FRAMES. No history, no frame index, no jitter: the same pose gives the same colour. The object
// owns the node's compute pipeline and binding layout and nothing else.
namespace Desert::Graphic
{
    // Common/BladeEdgeCoverage.glslh kBladeEdgeNone as the target's clear, the one place C++ restates that file
    // (a clear value cannot be read from a shader): the texel of a pixel no grass edge owns - zero offset at 128,
    // opacity 1, not owned. "Grass: Blade Edge Clear" writes it; each grass resolve then writes only the pixels
    // its sections own. Change it only together with the contract's constant.
    inline constexpr RDG::ClearValue kBladeEdgeNoneClear{
         .Color = { 128.0f / 255.0f, 128.0f / 255.0f, 1.0f, 0.0f } };

    // The transient "Grass.BladeEdge": ViewTargetFormats::kBladeEdge at @p renderExtent (the extent of the
    // G-buffer the grass resolves into), one sample. Declared by the frame ahead of its first grass resolve.
    [[nodiscard]] RDG::TextureRef CreateBladeEdgeTarget( RDG::Builder& graph, RDG::Extent3D renderExtent );

    // One compute node "Grass: Edge Composite" writing the transient "Grass.EdgeComposite"
    // (ViewTargetFormats::kSceneColor, the extent of @p sceneColor - the returned ref, the scene colour of
    // everything after it). One per SceneRenderer, like SpatialUpscale; the pipeline is made on the first record.
    class BladeEdgeComposite
    {
    public:
        BladeEdgeComposite();
        ~BladeEdgeComposite();
        BladeEdgeComposite( const BladeEdgeComposite& )            = delete;
        BladeEdgeComposite& operator=( const BladeEdgeComposite& ) = delete;

        // @p sceneDepth is the reversed-Z device depth the scene colour was lit over. Error (named) when
        // @p sceneColor, @p sceneDepth or @p bladeEdge is not a texture of this graph, when the scene colour is
        // not ViewTargetFormats::kSceneColor (the shader's image qualifier), or when the three extents differ.
        [[nodiscard]] Common::ResultStr<RDG::TextureRef> AddPass( RDG::Builder& graph, RDG::TextureRef sceneColor,
                                                                  RDG::TextureRef sceneDepth,
                                                                  RDG::TextureRef bladeEdge ) const;

    private:
        struct Program;
        std::unique_ptr<Program> m_Program;
    };
} // namespace Desert::Graphic
