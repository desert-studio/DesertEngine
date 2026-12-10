#pragma once

// The grass field's per-view distances (GRASS-VIS-16): the Foliage quality and the lens that turn a grass
// variety's authored Start / EndCullDistance and its screen-width floor into this view's - one statement read by
// the grass generator (GrassRenderer) through ViewFrame::GrassLens, and by the blades' raster through the view
// block (CameraUB::GrassLens.y, the thin-geometry floor). The thinning is the generator's alone: the ground under
// grass carries no copy of it and does not change with the distance, the lens or the quality (GRASS-DOME).

#include <glm/glm.hpp>

namespace Desert::Graphic
{
    struct ViewFrame;
}

namespace Desert::Graphic::System
{
    // THE VIEW'S FOLIAGE QUALITY (GRASS-DENSITY; UE sg.FoliageQuality: grass.DensityScale multiplies every
    // variety's GrassDensity, grass.CullDistanceScale its Start and End cull distances), from the Foliage
    // scalability group (Scalability.json; SceneRenderer::BeginScene -> GrassRenderer::SetQuality and the scene
    // view's ViewFrame::GrassLens). Fractions: 1 = the asset as authored. A machine's quality, never a
    // scene's or an asset's: the asset states the density and the distances, the level only scales them.
    struct GrassQuality
    {
        float              DensityScale      = 1.0f; // Foliage.GrassDensityScalePercent / 100, 0.1..1
        float              CullDistanceScale = 1.0f; // Foliage.GrassCullDistanceScalePercent / 100, 0.1..4
        // Foliage.GrassLodScreenPixels, render pixels (0 = none): the screen size of a grass instance's far LOD -
        // a blade whose bounding radius projects below it draws its coarsest strip, and the field keeps fewer,
        // wider blades there (GrassFieldShare.glslh GrassBladeLodAt); a mesh variety keeps fewer instances, the
        // dropped ones shrinking out (GrassMeshFarLod). Render pixels, so a lower render resolution reaches it
        // nearer: the LOD follows what the pixels can show.
        float              LodScreenPixels   = 16.0f;
        // Foliage.GrassMeshLodDistanceScalePercent / 100, 0.25..4 (FPS-GRASS-MESH-RASTER; UE
        // foliage.LODDistanceScale): a mesh variety's instance selects its LOD level as if it stood this many times
        // farther (GrassRenderer::PlanVariety, GrassParamsGpu::Lod.y; GrassCull GrassMeshLevel). 1 = the field
        // chain as cooked.
        float              MeshLodDistanceScale = 1.0f;
        // Foliage.GrassBladeSegmentPixels, render pixels (FPS-GRASS-RASTER-COST; 0 = the LodDistance rings alone):
        // the projected height one strip segment of a blade's curve stands for - a blade draws the coarsest strip
        // level whose segments stay at most this tall, and one below half a pixel tall is culled
        // (GrassRenderer::PlanVariety, GrassParamsGpu::Lod.x / y; GrassFieldShare.glslh GrassBladeCurveLevel).
        float BladeSegmentPixels = 8.0f;
        // Foliage.GrassBladeCardHull (FPS-GRASS-HULL): a blade's raster strip spans only its card's cooked hull
        // (Assets::GrassCardHull; UE SubUV cutout), not the whole card rect - the transparent fragments the mask
        // would discard are never rasterised. false = the full card (the look is the same either way).
        bool               BladeCardHull     = true;
        // Foliage.GrassCoverageSamples (GRASS-COVERAGE): visibility samples a pixel of the grass coverage raster
        // (View/GrassCoverage.hpp; 2, 4 or 8, clamped to the device by ClampGrassCoverageSamples). The share of
        // a pixel a blade covers is counted from them inside the frame, so a view with no temporal method
        // (None, FXAA, SMAA) shows the same coverage a held TAA frame converges to.
        uint32_t           CoverageSamples   = 4;
        // Textures.MipBias / 100: what the varieties' texture demand leaves out (TextureStreamingDemand::BiasedPixels).
        float              TextureMipBias    = 0.0f;
        [[nodiscard]] bool operator==( const GrassQuality& ) const = default;
    };

    // THE GRASS FIELD'S DISTANCES THROUGH ONE VIEW (GRASS-VIS-16): what turns a variety's authored distances into
    // the ones its blades are thinned by in this view. Read by the generator's parameters (GrassRenderer::
    // PrepareVariety: the screen-width floor's D, the far LOD distance), so the blades and their cascades thin
    // from the same min(S, D) (GpuInstanceBladeShadowLod::StartCull) under the same Foliage quality and lens.
    struct GrassFieldLens
    {
        // grass.CullDistanceScale x the lens's DrawDistanceScale: an authored Start / EndCullDistance -> this
        // view's (GrassRenderer: ScaledPlacement, then x DrawDistanceScale).
        float DistanceScale = 1.0f;
        // Render pixels per unit of x per unit of depth, |Projection[0][0]| x Render.Width / 2; 0 = the view draws
        // no screen-width floor (an orthographic lens, no render extent).
        float PixelsPerUnit = 0.0f;
        // GRASS-SHADOW-1, THE FAR LOD'S MEASURE: PixelsPerUnit / the Foliage quality's LodScreenPixels - the
        // distance (cm) at which a grass instance's bounding radius of 1 cm stands at the far LOD's screen size.
        // A variety's far LOD distance is its radius x this (GrassRenderer::PrepareVariety, p.Lod.z).
        // 0 = no far LOD (no quality value, an orthographic lens, no render extent).
        float FarLodScale = 0.0f;
        // GRASS-AA-ALL D5, THE FOOTPRINT PREFILTER OF A VIEW WITH NO HISTORY: how far the grass coverage merge
        // turns the blades' normal to the field's up (Common/GrassFootprint.glslh GrassFootprintNormal; 0 = the
        // blade's own normal, 1 = the field's up). kGrassNoHistoryNormalTurn for a view whose ViewFrame::Method is
        // TemporalMethod::None, 0 for every view with history.
        float NormalTurn = 0.0f;
    };

    // THE VIEW WITHOUT HISTORY (GRASS-AA-ALL D5): None, FXAA, SMAA and MSAA show each frame's one sample of a
    // blade thinner than a pixel, a method with history integrates the samples over frames. Such a view keeps
    // fewer, wider blades far away (its far LOD's screen size x kGrassNoHistoryLodScale, the far-LOD share law
    // GrassFarLodShare unchanged) and shades them with the footprint's mean normal (NormalTurn). Dosed on
    // FIELD_Barn, None, 100 %, the tilt poses of GRASS-AA-ALL.scn (flickermovedmatched against the same poses held
    // 32 frames under TAA; doses in Common/GrassFootprint.glslh): turn 0.75 x LOD 16 -> 256 px gives 1.53, sharp
    // 58 (turn 0: 3.42, sharp 102; turn 1.0 reads as a mat, sharp 41 below the TAA reference's 48).
    // Acceptance 12-10 (GRASS-AA-ALL.scn + GRASS-NONE-LOD-DOSE.scn, posepop against the TAA reference, < 5):
    // the turn whitens the meadow (turn 0.75: posepop 6182 even at LOD x1) and the LOD x16 thins the near blades
    // (turn 0: posepop 9942 at x16, 1116 at x4, 308 at x2); only turn 0 x1 keeps the look (posepop < 5, flicker
    // 3.32). Both stay at the identity until a prefilter keeps the meadow's mean radiance.
    inline constexpr float kGrassNoHistoryLodScale   = 1.0f; // x GrassQuality::LodScreenPixels, a ratio
    inline constexpr float kGrassNoHistoryNormalTurn = 0.0f; // GrassFieldLens::NormalTurn, a fraction

    // Computed ONCE per scene view (SceneRenderer::OnUpdate -> ViewFrame::GrassLens); every reader takes the
    // frame's.
    [[nodiscard]] GrassFieldLens MakeGrassFieldLens( const GrassQuality& quality, const ViewFrame& frame );

    // The lens as ViewFrame::GrassLens / CameraUB::GrassLens carry it: x = DistanceScale, y = PixelsPerUnit (the
    // one component a shader reads, GrassBladeHull.glslh), z = FarLodScale, w = NormalTurn (the grass coverage
    // merge's, handed to it by its pass: GrassCoverage::AddMerge). The one packing, so the writer (SceneRenderer)
    // and a C++ reader (GrassRenderer, the coverage merge's caller) cannot swap them.
    [[nodiscard]] inline glm::vec4 PackGrassFieldLens( const GrassFieldLens& lens )
    {
        return glm::vec4( lens.DistanceScale, lens.PixelsPerUnit, lens.FarLodScale, lens.NormalTurn );
    }
    [[nodiscard]] inline GrassFieldLens UnpackGrassFieldLens( const glm::vec4& packed )
    {
        return GrassFieldLens{ .DistanceScale = packed.x,
                               .PixelsPerUnit = packed.y,
                               .FarLodScale   = packed.z,
                               .NormalTurn    = packed.w };
    }

    // The screen-width floor's distance D (GRASS-WIDTH, cm; 0 = none): where a mean blade @p meanWidth cm wide
    // stands @p minScreenWidth render pixels wide through @p lens. Past it the generator keeps (D / d)^2 of the
    // blades and lifts each kept card to the floor width (GrassGenerate.shader, GrassFieldShare.glslh).
    [[nodiscard]] inline float GrassFloorDistance( const float meanWidth, const float minScreenWidth,
                                                   const GrassFieldLens& lens )
    {
        return minScreenWidth > 0.0f && meanWidth > 0.0f && lens.PixelsPerUnit > 0.0f
                    ? meanWidth * lens.PixelsPerUnit / minScreenWidth
                    : 0.0f;
    }
} // namespace Desert::Graphic::System
