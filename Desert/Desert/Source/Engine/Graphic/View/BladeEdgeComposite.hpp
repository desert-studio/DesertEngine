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
// WHAT IT IS. A grass blade's coverage of a pixel is a value of the frame. The pass "Grass: Visibility Resolve"
// rebuilds the blade that owns each pixel and writes, into the transient "Grass.BladeEdge", where the blade's
// nearest edge runs and how opaque the blade is. The format and all the arithmetic are the shader contract
// Editor/Resources/Shaders/Common/BladeEdgeCoverage.glslh; C++ only creates the target, clears it and adds the
// one reader.
//
// ONE WRITER, ONE READER. The target is the LAST colour slot of "Grass: Visibility Resolve" (the blades' pass,
// output location 6) and of no other pass: the mesh grass resolve, the virtual geometry resolve and every
// G-buffer fill leave it out. The graph clears it in a node of its own right before ("Grass: Blade Edge Clear"),
// so a faulted resolve leaves "no blade owns any pixel" instead of a target without contents (RDG/RDGFault.hpp).
// Its only reader is the compute node "Grass: Edge Composite" below.
//
// WHERE IT RUNS. After the lighting, on the render-extent scene colour, BEFORE the frame's resolve
// (SceneRenderer::AddFrameTemporal, ahead of the spatial / temporal fork): the spatial upscale, TAA, TSR and a
// frame with no method all start from the composited colour. The scene depth is read for the order of the
// surfaces at an edge (the contract's BladeEdgeInFront: a blade's area shows only over what is behind the blade);
// depth and velocity are not written: a pixel still belongs to the surface the raster gave it to. A frame whose
// blade resolve did not run (no blade drawn) has no "Grass.BladeEdge" (FrameTransients::BladeEdge stays invalid)
// and adds no node.
//
// NO STATE BETWEEN FRAMES. No history, no frame index, no jitter: the same pose gives the same colour. The object
// owns the node's compute pipeline and binding layout and nothing else.
namespace Desert::Graphic
{
    // Common/BladeEdgeCoverage.glslh kBladeEdgeNone as the target's clear, the one place C++ restates that file
    // (a clear value cannot be read from a shader): the texel of a pixel no blade owns - zero offset at 128,
    // opacity 1, not owned. "Grass: Blade Edge Clear" writes it; the blades' resolve then writes only the pixels
    // its blades own. Change it only together with the contract's constant.
    inline constexpr RDG::ClearValue kBladeEdgeNoneClear{
         .Color = { 128.0f / 255.0f, 128.0f / 255.0f, 1.0f, 0.0f } };

    // The transient "Grass.BladeEdge": ViewTargetFormats::kBladeEdge at @p renderExtent (the extent of the
    // G-buffer the blades resolve into), one sample. Declared by the frame that adds the blades' resolve.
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
