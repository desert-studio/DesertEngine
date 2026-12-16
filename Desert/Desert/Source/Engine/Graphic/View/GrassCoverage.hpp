#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGResources.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace Desert::Graphic::RDG
{
    class Builder;
}

// GRASS-COVERAGE - THE GRASS'S COVERAGE OF A PIXEL, COUNTED INSIDE THE FRAME (C. Burns, W. Hunt, "The Visibility
// Buffer", JCGT 2013: a multisampled visibility buffer; C. Crassin, M. McGuire, K. Fatahalian, A. Lefohn,
// "Aggregate G-Buffer Anti-Aliasing", I3D 2015: the samples of a pixel are shaded as a few pre-filtered
// aggregates and lit once).
//
// WHAT IT IS. A grass blade is narrower than a pixel. One visibility sample per pixel gives the pixel to ONE blade,
// and a camera move of a fraction of a pixel gives it to another: the pixel's colour jumps. Here the grass is
// rasterised into multisampled targets (Samples visibility samples a pixel, the device's standard sample
// positions), the samples of a pixel are counted, the two blades that own the most samples are shaded at the
// centre of their own samples and mixed by their counts, and the result is mixed into the G-buffer by the share
// of samples the grass owns. The lighting still runs once per pixel.
//
// ONE OWNER. This object owns every pipeline of the nodes below and the meaning of every target of
// GrassCoverageTargets; the texel arithmetic is the shader contract Shaders Common/GrassCoverage.glslh. The grass
// raster and the two grass resolves are the mesh renderer's (their draws and materials), on the layouts stated
// here. No state between frames: the same pose gives the same picture.
//
// ORDER IN A FRAME (SceneRenderer::AddFrameGrassVisibility / AddFrameGrassVisibilityResolve):
//   1 AddSeed                      the view's depth, as prepassed, into every sample of Depth; Payload cleared
//   2 the grass raster             GrassCoverageRasterLayout: Payload + Depth, hardware depth test per sample
//   3 AddDepth( Full )             the view's depth takes the grass where EVERY sample is grass: the ground
//                                  under it is not shaded; a pixel the grass covers in part keeps its ground
//   ( the occlusion phase's second raster repeats 2 and 3 )
//   4 AddClassify                  per pixel: the dominant and the second blade and their sample masks ->
//                                  the grass visibility words (the dominant, on every pixel with a grass sample)
//                                  and Record
//   5 the two grass resolves       GrassSurfaceLayout: the grass's own surface targets, never the G-buffer
//   6 AddMerge                     G-buffer = G-buffer x (1 - share) + grass x share; a pixel whose samples are
//                                  grass by half or more takes the grass's shading word, velocity and thin mark
//   7 AddDepth( Majority )         the view's depth takes the dominant blade's depth on those pixels
namespace Desert::Graphic
{
    // Sample counts the raster can run at; 1 is not one of them (a count of 1 is the defect this object removes).
    inline constexpr uint32_t kGrassCoverageMinSamples = 2;
    inline constexpr uint32_t kGrassCoverageMaxSamples = 8;

    // Per sample: (visibility row << 7 | triangle) + 1 of the blade that owns the sample, 0 = no grass
    // (Common/GrassCoverage.glslh GrassCoveragePayloadOf). The clear value is 0.
    inline constexpr Core::Formats::ImageFormat kGrassCoveragePayload = Core::Formats::ImageFormat::R32_UINT;
    // Per sample: reversed-Z device depth, the view's own depth format.
    inline constexpr Core::Formats::ImageFormat kGrassCoverageDepth = ViewTargetFormats::kGBufferDepth;
    // Per pixel: the second blade and both sample masks (Common/GrassCoverage.glslh GrassCoverageRecord).
    inline constexpr Core::Formats::ImageFormat kGrassCoverageRecord = Core::Formats::ImageFormat::RG32_UINT;

    // The asked count (GrassQuality::CoverageSamples) brought to a count this device rasterises both
    // kGrassCoveragePayload and kGrassCoverageDepth at: the largest of 8, 4, 2 not above @p asked that
    // @p deviceColorDepthSampleMask (the VkSampleCountFlags common to both formats) holds. Error (named) when the
    // device offers none of them, has no standard sample locations, or @p asked is below
    // kGrassCoverageMinSamples. A clamp is the caller's to say once.
    [[nodiscard]] Common::ResultStr<uint32_t> ClampGrassCoverageSamples( uint32_t asked,
                                                                        uint32_t deviceColorDepthSampleMask,
                                                                        bool     standardSampleLocations );

    // The grass raster's targets: { kGrassCoveragePayload }, kGrassCoverageDepth, @p samples.
    [[nodiscard]] RenderTargetLayout GrassCoverageRasterLayout( uint32_t samples );

    // The two grass resolves' targets, one sample, in the G-buffer's slot order and formats (GBufferLayout: A, B,
    // shading word, emissive, velocity, thin-geometry coverage) and the grass's material depth as the depth target:
    // the resolve's shader writes the same six outputs it wrote into the G-buffer, into the grass's own surface.
    [[nodiscard]] RenderTargetLayout GrassSurfaceLayout();

    // Every target of one frame's grass coverage. Transients of the graph, made by GrassCoverage::CreateTargets.
    struct GrassCoverageTargets
    {
        uint32_t        Samples = 0;
        RDG::TextureRef Payload; // "Grass.CoveragePayload", Samples per pixel
        RDG::TextureRef Depth;   // "Grass.CoverageDepth", Samples per pixel
        RDG::TextureRef Record;  // "Grass.CoverageRecord", one sample, written as a storage image
        // The grass's surface, GrassSurfaceLayout's colour slots in order. Cleared to zero by the first resolve.
        RDG::TextureRef SurfaceA;
        RDG::TextureRef SurfaceB;
        RDG::TextureRef SurfaceShadingWord;
        RDG::TextureRef SurfaceEmissive;
        RDG::TextureRef SurfaceVelocity;
        RDG::TextureRef SurfaceThin;
        [[nodiscard]] bool IsValid() const noexcept { return Samples != 0 && Payload.IsValid(); }
    };

    // The G-buffer slots AddMerge mixes the grass into.
    struct GrassCoverageGBuffer
    {
        RDG::TextureRef A;
        RDG::TextureRef B;
        RDG::TextureRef ShadingWord;
        RDG::TextureRef Emissive;
        RDG::TextureRef Velocity;
        RDG::TextureRef Thin;
    };

    // Which pixels AddDepth gives to the grass.
    enum class GrassCoverageDepth : uint8_t
    {
        Full,     // every sample is grass: the farthest sample's depth (the ground under it is hidden for sure)
        Majority, // half of the samples or more are grass: the dominant blade's nearest sample depth
    };

    // One per SceneRenderer, like SpatialUpscale; pipelines are made on the first record of each node.
    class GrassCoverage
    {
    public:
        GrassCoverage();
        ~GrassCoverage();
        GrassCoverage( const GrassCoverage& )            = delete;
        GrassCoverage& operator=( const GrassCoverage& ) = delete;

        // Every program of the nodes at every sample count: the permutations PackageCook ships.
        [[nodiscard]] static std::vector<Core::CookedProgramVariant> ProgramVariants();

        // Declares every transient of GrassCoverageTargets at @p renderExtent (the G-buffer's extent). Error
        // (named) when @p samples is not 2, 4 or 8 or the extent is empty.
        [[nodiscard]] Common::ResultStr<GrassCoverageTargets> CreateTargets( RDG::Builder& graph,
                                                                            RDG::Extent3D renderExtent,
                                                                            uint32_t      samples ) const;

        // "Grass: Coverage Seed": a full-screen node on GrassCoverageRasterLayout; Payload cleared to 0, every
        // sample of Depth = @p viewDepth's texel. Error (named) on a ref of another graph or unequal extents.
        [[nodiscard]] Common::BoolResultStr AddSeed( RDG::Builder& graph, const GrassCoverageTargets& targets,
                                                     RDG::TextureRef viewDepth ) const;

        // "Grass: Coverage Depth Full" / "Grass: Coverage Depth Majority" (+ @p pass, "" or " Post-Occlusion"):
        // a full-screen depth-only node that writes @p viewDepth (nearer or equal passes) on the pixels @p which
        // names, from Payload and Depth.
        [[nodiscard]] Common::BoolResultStr AddDepth( RDG::Builder& graph, const GrassCoverageTargets& targets,
                                                      RDG::TextureRef viewDepth, GrassCoverageDepth which,
                                                      const char* pass ) const;

        // "Grass: Coverage Classify": a compute node. Per pixel with a grass sample it writes @p visibilityWords
        // (the grass VirtualGeometry::VisibilityBuffer's words of this frame, already cleared: the dominant
        // blade's packed depth and payload, Common/VisibilityBuffer.glslh DesertPackVisibility) and Record; a
        // pixel with no grass sample gets Record 0 and its word stays as cleared. @p width, @p height are the
        // words' extent and equal the targets' extent. @p viewDepth is the G-buffer's depth after the base pass: a
        // grass sample behind it is not the grass's (a mesh the raster's seed lacked - a thin fence post, a mesh
        // small on screen - was drawn in front of it), so it counts for no blade and no share.
        [[nodiscard]] Common::BoolResultStr AddClassify( RDG::Builder& graph, const GrassCoverageTargets& targets,
                                                         RDG::TextureRef viewDepth, RDG::BufferRef visibilityWords,
                                                         uint32_t width, uint32_t height ) const;

        // "Grass: Coverage Merge": a compute node, the G-buffer's six slots read and written in place as storage
        // images. Per pixel with a grass sample, share = grass samples / Samples: A, B, emissive mix by share (the
        // normal renormalised); shading word, velocity and thin mark are replaced when share >= 0.5. A pixel with
        // no grass sample is not touched. Error (named) on a ref of another graph, or an extent or a format that
        // is not the G-buffer's.
        [[nodiscard]] Common::BoolResultStr AddMerge( RDG::Builder& graph, const GrassCoverageTargets& targets,
                                                      const GrassCoverageGBuffer& gbuffer ) const;

    private:
        struct Programs;
        std::unique_ptr<Programs> m_Programs;
    };
} // namespace Desert::Graphic
