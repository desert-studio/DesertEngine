#pragma once

#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/Graphic/RDG/RDGBindingDecl.hpp>
#include <Engine/Graphic/View/TemporalUpscaler.hpp>
#include <Engine/Graphic/View/TemporalSuperResolutionLayout.hpp>

#include <glm/glm.hpp>

#include <array>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Ported from UE 5.8 Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp (pass chain
// :2420-3470, history sample-count parameters :3218-3227, BaseScalability.ini [AntiAliasingQuality@N] r.TSR.*
// rows), adapted: our RDG and ITemporalUpscaler instead of FRDGBuilder / ITemporalUpscaler plugin, the r.TSR.*
// console variables read from Scalability rows (Parameter::Tsr*), GLSL compute in
// Programs/TemporalSuperResolution/ instead of the TSR*.usf set, no wave intrinsics / 16-bit types / texture
// atomics (MoltenVK: the parallax scatter is a storage-buffer atomicMax), the persistent resurrection frames as
// HistoryLifetime::Persistent textures filled by a copy pass instead of UE's rolling Texture2DArray slices
// (:1561-1665, :2270-2400), no thin-geometry detection, no lens distortion (REMAINDER-TSR.md lists each with its UE
// file).
namespace Desert::Graphic
{
    class ComputePipeline;

    // TSR — THE ENGINE'S TEMPORAL SUPER RESOLUTION (UE: TemporalSuperResolution.cpp / TSR*.usf), the
    // vendor-neutral temporal upscaler (TemporalMethod::TSR, Upscaler::TSR): Mac (MoltenVK), non-RTX, non-AMD.
    // Resolves Upscale and Native splits (AntiAliasingMethod::TSR at any percent <= 100). Pure compute, the same
    // pass chain as UE.
    //
    // THE ONE TEMPORAL HISTORY CHAIN OF THE ENGINE (GRASS-TAA-ZERO): AntiAliasingMethod::TAA resolves through this
    // class too (TemporalMethod::TAA at Native and Supersample, TemporalMethod::TAAU at Upscale). A method is a
    // quality policy over the same passes, never a second resolve: TSR reads the r.TSR.* rows (ReadTsrQuality), TAA
    // a fixed preset (ReadTaaQuality) - the history at kTaaHistoryScreenPercentage of the output, never below the
    // render grid, and every rejection row at its lowest. A history on the render grid drifts under fractional
    // reprojection (TAA excess lag 9 +1.62 on the 0.44 px turn, -2.82 at whole-pixel travel); the same turn through
    // this chain with the preset reads -0.71 (scn-1207-175435). At a Supersample split the chain resolves on the
    // RENDER grid (TsrResolveExtent) and SupersampleResolve brings its output to the display.
    //
    // The chain:
    //
    //   TSR.MeasureFlickeringLuma Render (AddOpaquePasses, before the translucency) with the flickering
    //                                    heuristic or thin geometry's intensity lines: the opaque scene's luma
    //                                    (UE TSRMeasureFlickeringLuma.usf)
    //   TSR.ClearPrevTextures   Render   the parallax scatter buffer -> 0 (UE TSRClearPrevTextures.usf)
    //   TSR.DilateVelocity      Render   3x3 closest depth -> dilated velocity + closest depth; scatters each
    //                                    pixel's closest depth to where it was last frame (UE
    //                                    TSRDilateVelocity.usf, TSRClosestOccluder.ush ScatterClosestOccluder);
    //                                    with r.TSR.ReprojectionField the reprojection jacobian and the
    //                                    depth-anti-aliased reprojection boundary (UE
    //                                    TSRDepthVelocityAnalysis.ush)
    //   TSR.DecimateHistory     Render   reprojects the guide and moire histories, parallax disocclusion against
    //                                    the scatter (UE TSRDecimateHistory.usf,
    //                                    ProcessPrevAtomicTexturesSamples); with r.TSR.Resurrection the persistent
    //                                    frame's guide too
    //   TSR.DetectThinGeometry  Render   with the project's r.TSR.ThinGeometryDetection
    //   (Project::RendererSettings):
    //                                    sub-pixel geometry from the base passes' coverage, the depth's thin edges
    //                                    and the coverage history (UE TSRDetectThinGeometry.usf) -> the
    //                                    thin-geometry relaxation weight and this frame's coverage history
    //   TSR.RejectShading       Render   shading rejection of the reprojected guide against the input in UE's
    //                                    guide colour space (UE TSRRejectShading.usf, TSRShadingAnalysis.ush
    //                                    MeasureRejection), flicker-tolerant when the quality row says so; history
    //                                    resurrection where the persistent frame matches better; with thin
    //                                    geometry its clamp box relaxed by TSR.ThinGeometry (UE
    //                                    DIM_THIN_GEOMETRY_DETECTION); writes the new guide and moire histories
    //                                    and the spatial anti-aliaser's luma and mask
    //   TSR.SpatialAntiAliasing Render   UE's edge search on the LDR luma -> the sub-pixel offset and the noise
    //                                    filtering of masked pixels (UE TSRSpatialAntiAliasing.usf / .ush)
    //   TSR.UpdateHistory       History  reprojects the high-frequency history (through the reprojection field,
    //                                    or from the persistent frame where resurrected), clamps it to the input
    //                                    box, accumulates with UE's validity / sample-count weights (UE
    //                                    TSRUpdateHistory.usf), closes the temporal cycle at rest through the
    //                                    three cycle histories (Common/TemporalAntiFlicker.glslh, as the TAA
    //                                    resolve does); writes the output too when History == Output
    //   TSR.ResolveHistory      Rows     when History > Output: the history's rows filtered to the output width
    //                                    into the transient TSR.ResolveRows (Output width x History height,
    //                                    RGBA16F, 8 bytes per texel: half a history texture, 59 MB at 2560x1440
    //                                    and 133 MB at 3840x2160 with history 200)
    //   TSR.ResolveHistoryVertical Output its columns filtered to the output height (UE TSRResolveHistory.usf in
    //                                    what it computes; the separable kernel and the transient's format are
    //                                    Common/TSRResolveKernel.glslh's, the one owner of the resolve's shape)
    //   TSR.RecordPersistentFrame        on every kTsrPersistentFrameInterval-th frame since the history reset
    //   (r.TSR.
    //                                    Resurrection): this frame's colour and guide -> the oldest persistent
    //                                    frame
    //
    // SIX HISTORIES (HistoryDescs): the colour history at the HISTORY extent (Output x
    // TsrHistoryScreenPercentage), the guide and moire histories at the RENDER extent, then the temporal cycle's
    // three at the HISTORY extent, RGBA16F, each ONE persistent image (HistoryLifetime::Persistent, never swapped;
    // TemporalSuperResolutionLayout.hpp, GRASS-FLICKER-RESIDUE): TSR.History.CycleEnvelope,
    // TSR.History.CycleAccum, TSR.History.CycleTravel, read and written by TSR.UpdateHistory alone. They cost 3 x
    // 8 bytes per history pixel: 88.5 MB at 2560x1440 with TsrHistoryScreenPercentage 100, 354 MB at 200. With
    // r.TSR.Resurrection also kTsrPersistentFrameCount persistent colour frames and as many persistent (linear)
    // guide frames (HistoryLifetime::Persistent); with the project's r.TSR.ThinGeometryDetection last the coverage
    // history at the RENDER extent (UE History.CoverageArray). All RGBA16F / R32F / R32_UINT: the only storage
    // formats Vulkan guarantees without shaderStorageImageExtendedFormats are used.
    //
    // QUALITY (UE sg.AntiAliasingQuality r.TSR.* rows): TsrHistoryScreenPercentage (100 on Low and Medium, 200 on
    // High, Epic and Cinematic: the render-grid history loses the top band at every fractional reprojection and
    // boils foliage on a turn, GRASS-FLICKER-FINAL D5; the Scalability table owns it) and TsrResurrection
    // change the history descs (recreated and reset); TsrHistoryUpdateQuality and TsrRejectionAntiAliasing select
    // shader variants (one pipeline each, made on first use); TsrShadingRejectionFlickering and
    // TsrReprojectionField are uniforms, as in UE.
    class TemporalSuperResolution final : public ITemporalUpscaler
    {
    public:
        // @p method: TemporalMethod::TSR, TemporalMethod::TAA or TemporalMethod::TAAU - the method this instance
        // answers as and whose quality policy it resolves with (TemporalQualityOf). Any other method is a
        // programming error (asserted).
        explicit TemporalSuperResolution( TemporalMethod method );
        ~TemporalSuperResolution() override;

        // The METHOD's name (logs, the overlay): "TSR", "TAA", "TAAU". The passes and histories keep the chain's
        // names ("TSR.UpdateHistory", "TSR.History"...) under every method: they name the chain.
        [[nodiscard]] std::string_view DebugName() const override;
        [[nodiscard]] TemporalMethod   Method() const override
        {
            return m_Method;
        }

        [[nodiscard]] bool Supports( const ResolutionSplit& split ) const override;
        // The chain publishes TSR.Probe (TemporalUpscalerInputs::Probe) under every method it answers as.
        [[nodiscard]] bool HasProbe() const override
        {
            return true;
        }
        [[nodiscard]] std::vector<HistoryTextureDesc>
        HistoryDescs( const ResolutionSplit&                      split,
                      const Common::Scalability::ResolvedQuality& quality ) const override;
        [[nodiscard]] Common::ResultStr<TemporalUpscalerOutputs>
        AddPasses( RDG::Builder& graph, const ViewFrame& frame,
                   const TemporalUpscalerInputs& inputs ) const override;
        // TSR.MeasureFlickeringLuma (UE TSRMeasureFlickeringLuma.usf, AddTSRMeasureFlickeringLuma in the main
        // renderer): with the flickering heuristic or thin-geometry detection's intensity lines
        // (TsrMeasuresFlickeringLuma, UE ShouldAddTSRMainFlickeringLumaPass), the luma of the opaque scene in UE's
        // guide space, RenderExtent R32F; no pass otherwise.
        [[nodiscard]] Common::ResultStr<RDG::TextureRef>
        AddOpaquePasses( RDG::Builder& graph, const ViewFrame& frame,
                         const TemporalUpscalerOpaqueInputs& inputs ) const override;

        // The permutation of a program's defines ("NAME=VALUE;NAME=VALUE"), cooked: ShippedByCook - the one
        // statement PipelineFor acquires and ProgramVariants lists.
        [[nodiscard]] static Core::ShaderVariant DefinesVariant( const std::string& defines );
        // Every varying TSR program's permutation any quality can dispatch, cooked by the package (PackageCook
        // CookShaderVariants).
        [[nodiscard]] static std::vector<Core::CookedProgramVariant> ProgramVariants();

    private:
        // The pipeline of @p shaderName with @p defines ("" for the default program), made on first use (record
        // time). Null with @p error set when it does not compile or the pipeline is refused.
        [[nodiscard]] std::shared_ptr<ComputePipeline>
        PipelineFor( const char* shaderName, const std::string& defines, std::string& error ) const;

        TemporalMethod                                                  m_Method;
        mutable std::mutex                                              m_PipelineMutex;
        mutable std::map<std::string, std::shared_ptr<ComputePipeline>> m_Pipelines;
    };

    // UE r.TSR.Resurrection.PersistentFrameCount (2) and r.TSR.Resurrection.PersistentFrameInterval (31), both
    // project constants in UE (not scalability rows).
    inline constexpr uint32_t kTsrPersistentFrameCount    = 2;
    inline constexpr uint64_t kTsrPersistentFrameInterval = 31;

    // The TSR quality of a ResolvedQuality (UE r.TSR.* of the level's sg.AntiAliasingQuality).
    struct TsrQuality
    {
        int  HistoryScreenPercentage    = 100; // 100..200; above 100 the two resolve passes run
        int  HistoryUpdateQuality       = 2;   // 0..3
        bool ShadingRejectionFlickering = true;
        int  RejectionAntiAliasing      = 1; // 0 off, 1..2
        bool ReprojectionField          = true;
        bool Resurrection               = true;
        // Not a quality row: the PROJECT's r.TSR.ThinGeometryDetection (Project::RendererSettings, UE
        // DefaultEngine.ini), read with the rows so every TSR decision comes from one struct.
        bool ThinGeometryDetection = false;
    };
    [[nodiscard]] TsrQuality ReadTsrQuality( const Common::Scalability::ResolvedQuality& quality );

    // The history of AntiAliasingMethod::TAA, percent of the output per side: above the grid, so a fractional
    // reprojection resamples a history that holds the band the output shows (UE r.TSR.History.ScreenPercentage
    // 200 on Epic and Cinematic; Jimenez 2017, Filmic SMAA T2x: the fraction of the reprojected position sets
    // the sharpness).
    inline constexpr int kTaaHistoryScreenPercentage = 200;

    // The TAA preset of a ResolvedQuality: HistoryScreenPercentage = kTaaHistoryScreenPercentage,
    // HistoryUpdateQuality = Parameter::TemporalAAQuality (0..2, the row's meaning since TAA1: the history
    // kernel's quality), ReprojectionField from Parameter::TsrReprojectionField (the row TSR reads),
    // ShadingRejectionFlickering, Resurrection and ThinGeometryDetection false, RejectionAntiAliasing 0.
    [[nodiscard]] TsrQuality ReadTaaQuality( const Common::Scalability::ResolvedQuality& quality );

    // The quality @p method resolves with: ReadTsrQuality for TemporalMethod::TSR, ReadTaaQuality for
    // TemporalMethod::TAA and TemporalMethod::TAAU. The ONE place a chain decision reads its quality from.
    [[nodiscard]] TsrQuality TemporalQualityOf( TemporalMethod                              method,
                                                const Common::Scalability::ResolvedQuality& quality );

    // The grid the chain's kernel writes and its output texture has: split.Output at Upscale and Native,
    // split.Render at Supersample (render exceeds output; SupersampleResolve follows).
    [[nodiscard]] RDG::Extent3D TsrResolveExtent( const ResolutionSplit& split );

    // The colour history's extent at @p split, per side: max( Output x HistoryScreenPercentage / 100,
    // TsrResolveExtent ), at least 1. Native and Upscale: Output x HistoryScreenPercentage / 100 as before.
    [[nodiscard]] RDG::Extent3D TsrHistoryExtent( const ResolutionSplit& split, const TsrQuality& quality );

    // UE TSRSpatialAntiAliasing.usf CONFIG_ITERATIONS of r.TSR.RejectionAntiAliasingQuality (DIM_QUALITY_PRESET
    // 1 -> 3, 2 -> 8) where the view upscales; 0 at quality 0 and wherever @p split renders at the output's extent
    // (Render == Output: the frame is already at the output's resolution, nothing for the rejected history to
    // reconstruct). At 0 the pass writes the zero offset.
    [[nodiscard]] int TsrSpatialAntiAliasingIterations( const TsrQuality& quality, const ResolutionSplit& split );

    // One recorded persistent frame (UE FTSRHistory::ViewMatrices / SceneColorPreExposures per slice).
    struct TsrPersistentFrame
    {
        bool      Recorded = false;
        uint64_t  Frame    = 0;             // the frame count since the history reset it was recorded on
        glm::mat4 ViewProjection{ 1.0f };   // that frame's unjittered ViewProjection
        float     PreExposure = 1.0f;       // that frame's ViewFrame::PreExposure (UE SceneColorPreExposures)
    };

    // What TSR keeps per view between frames (SceneViewState::UpscalerHistory): the frame count since the
    // history reset and the persistent frames' records (UE FTSRHistory: AccumulatedFrameCount,
    // LastFrameRollingIndex, ViewMatrices[]). The textures themselves are HistoryDescs' (TemporalHistory).
    class TsrHistory final : public ITemporalUpscalerHistory
    {
    public:
        [[nodiscard]] std::string_view DebugName() const override
        {
            return "TSR";
        }

        uint64_t                                                   AccumulatedFrames = 0; // this frame's count
        std::array<TsrPersistentFrame, kTsrPersistentFrameCount> Frames{};
        uint32_t                                                   NextSlot = 0; // the oldest (overwritten next)
    };

    // The persistent frame to resurrect from this frame (UE GetResurrectionFrameRollingIndex: the oldest recorded
    // one), or -1: none recorded, or the oldest is the previous frame (UE bCanResurrectHistory).
    [[nodiscard]] int TsrResurrectionSlot( const TsrHistory& previous, uint64_t thisFrame );

    // The parameters of this frame's chain (pure). @p resurrection: the persistent frame resurrected from this
    // frame, null for none.
    [[nodiscard]] TsrParams MakeTsrParams( const ViewFrame& frame, RDG::Extent3D history, const TsrQuality& quality,
                                           const TsrPersistentFrame* resurrection );

    // The binding layouts of the TSR shaders as the graph sees them — the C++ mirror of each shader's
    // declarations; the backend re-validates them against the compiled reflection at record time.
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrClearPrevTexturesLayout();
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrDilateVelocityLayout();
    // @p thinGeometry: the TSR_THIN_GEOMETRY=1 variant also reprojects the coverage history.
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrDecimateHistoryLayout( bool thinGeometry );
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>&
    TsrDetectThinGeometryLayout( bool intensityLines );
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrMeasureFlickeringLumaLayout();
    // UE DIM_VARYING_RANGE_DETECTION / DIM_INTENSITY_LINE_DETECTION of TSR.DetectThinGeometry, from UE's
    // r.TSR.ThinGeometryDetection.Coverage.ShadingRange (3, VaryingRange) and .MinKeepLineContrast (0.30) at their
    // defaults, as UE derives them (TemporalSuperResolution.cpp :2747-2760): the varying range needs the
    // flickering heuristic or the intensity lines; the intensity lines need the varying range.
    [[nodiscard]] bool TsrThinGeometryVaryingRange( const TsrQuality& quality );
    [[nodiscard]] bool TsrThinGeometryIntensityLines( const TsrQuality& quality );
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>&
    TsrRejectShadingLayout( bool thinGeometry );
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrSpatialAntiAliasingLayout();
    // @p writesOutput: the TSR_WRITE_OUTPUT=1 variant (History == Output) also binds OutputTexture; @p probe: the
    // TSR_PROBE=1 variant also binds ProbeOutTexture (Common/TSRRebuild.glslh TSR_PROBE_BINDING).
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>&
    TsrUpdateHistoryLayout( bool writesOutput, bool probe );
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrResolveHistoryLayout();
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrResolveHistoryVerticalLayout();
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrRecordPersistentFrameLayout();
    // TSR.ProbeView (Programs/Debug/TSRProbeView.shader): TSR.Probe in, the chain's output in the probe view out.
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrProbeViewLayout();
} // namespace Desert::Graphic
