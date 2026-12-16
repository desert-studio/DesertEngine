// Ported from UE 5.8 Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp:1860-3470,
// adapted: see TemporalSuperResolution.hpp.
#include "TemporalSuperResolution.hpp"

#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/PostProcessing/AutoExposureRules.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Projects/RendererSettings.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <format>
#include <set>
#include <span>
#include <Common/Json/Detail/RflBridge.hpp>

namespace Desert::Graphic
{
    namespace
    {
        constexpr uint32_t kTsrGroupSize = 8; // every TSR shader: LocalSize(8, 8, 1)

        constexpr const char* kClearPrevTextures   = "TSRClearPrevTextures";
        constexpr const char* kDilateVelocity      = "TSRDilateVelocity";
        constexpr const char* kDecimateHistory     = "TSRDecimateHistory";
        constexpr const char* kRejectShading       = "TSRRejectShading";
        constexpr const char* kSpatialAntiAliasing = "TSRSpatialAntiAliasing";
        constexpr const char* kUpdateHistory       = "TSRUpdateHistory";
        constexpr const char* kResolveHistory      = "TSRResolveHistory";
        constexpr const char* kResolveHistoryVertical = "TSRResolveHistoryVertical";
        constexpr const char* kRecordPersistent    = "TSRRecordPersistentFrame";
        constexpr const char* kDetectThinGeometry  = "TSRDetectThinGeometry";
        constexpr const char* kMeasureFlickeringLuma = "TSRMeasureFlickeringLuma";
        // The "TSR Probe" view (TemporalUpscalerInputs::Probe; Common/TSRRebuild.glslh THE PROBE): the target the
        // TSR_PROBE=1 variant of UpdateHistory stores per history texel, and the program that draws it.
        constexpr const char* kProbeView   = "TSRProbeView";
        constexpr const char* kProbeTarget = "TSR.Probe";
        // UE r.TSR.ThinGeometryDetection.Coverage.ShadingRange 3 (VaryingRange) and .MinKeepLineContrast 0.30,
        // their defaults; UE's other ranges (Foliage, FoliageAndHair, AllExceptUnlit) are its console's choices.
        constexpr bool  kThinGeometryShadingRangeIsVarying = true;
        constexpr float kThinGeometryMinKeepLineContrast   = 0.30f;
        // TSR.DetectThinGeometry's tile (Programs/TemporalSuperResolution/TSRDetectThinGeometry.shader: 16x16 minus
        // UE's overscan of 3 on each side): the pixels one group writes per side.
        constexpr uint32_t kThinGeometryTileOutput = 10;
        // TSR.RejectShading's output tile per side (TSRRejectShading.shader kTile): 8 lanes write 8x8, or 6x6 with
        // thin geometry, whose lerp-clamped history box costs one more apron from the same 16x16 load.
        constexpr uint32_t kRejectShadingTile             = kTsrGroupSize;
        constexpr uint32_t kRejectShadingThinGeometryTile = 6;

        constexpr const char* kColorHistory         = "TSR.History.Color";
        constexpr const char* kColorHistoryPrevious = "TSR.History.Color.Previous";
        constexpr const char* kGuideHistory         = "TSR.History.Guide";
        constexpr const char* kGuideHistoryPrevious = "TSR.History.Guide.Previous";
        constexpr const char* kMoireHistory         = "TSR.History.Moire";
        constexpr const char* kMoireHistoryPrevious = "TSR.History.Moire.Previous";
        // THE TEMPORAL CYCLE (TemporalSuperResolutionLayout.hpp): envelope, accumulator and travel, right after
        // moire; single (Persistent) images, so one name each.
        constexpr const char* kCycleEnvelopeHistory = "TSR.History.CycleEnvelope";
        constexpr const char* kCycleAccumHistory    = "TSR.History.CycleAccum";
        constexpr const char* kCycleTravelHistory   = "TSR.History.CycleTravel";
        constexpr std::size_t kColorIndex           = 0;
        constexpr std::size_t kGuideIndex           = 1;
        constexpr std::size_t kMoireIndex           = 2;
        constexpr std::size_t kCycleEnvelopeIndex           = 3;
        constexpr std::size_t kCycleAccumIndex              = 4;
        constexpr std::size_t kCycleTravelIndex             = 5;
        constexpr std::size_t kHistoryCount                 = 6;
        // r.TSR.Resurrection: kTsrPersistentFrameCount persistent colour frames, then as many guide frames.
        constexpr std::size_t kPersistentColorIndex = kHistoryCount;
        constexpr std::size_t kPersistentGuideIndex = kHistoryCount + kTsrPersistentFrameCount;
        constexpr std::size_t kHistoryCountWithResurrection = kHistoryCount + 2 * kTsrPersistentFrameCount;
        // The project's r.TSR.ThinGeometryDetection: the coverage history, after every other.
        constexpr const char* kCoverageHistory         = "TSR.History.Coverage";
        constexpr const char* kCoverageHistoryPrevious = "TSR.History.Coverage.Previous";
        [[nodiscard]] std::size_t DeclaredHistoryCount( const TsrQuality& quality )
        {
            return ( quality.Resurrection ? kHistoryCountWithResurrection : kHistoryCount ) +
                   ( quality.ThinGeometryDetection ? 1 : 0 );
        }
        constexpr std::array<const char*, kTsrPersistentFrameCount> kPersistentColorNames{
             "TSR.History.Color.Persistent0", "TSR.History.Color.Persistent1" };
        constexpr std::array<const char*, kTsrPersistentFrameCount> kPersistentGuideNames{
             "TSR.History.Guide.Persistent0", "TSR.History.Guide.Persistent1" };
        // UE r.TSR.ReprojectionField.AntiAliasPixelSpeed (0.125), a project constant in UE.
        constexpr float kReprojectionFieldAntiAliasPixelSpeed = 0.125f;

        // RGBA16F / R32F only: the storage-image formats Vulkan guarantees without
        // shaderStorageImageExtendedFormats, so nothing here depends on a MoltenVK feature bit.
        constexpr auto kColorFormat = Core::Formats::ImageFormat::RGBA16F;
        constexpr auto kDepthFormat = Core::Formats::ImageFormat::R32F;
        constexpr auto kUintFormat  = Core::Formats::ImageFormat::R32_UINT;

        // UE TemporalSuperResolution.cpp CVar defaults: r.TSR.History.SampleCount 16 (clamped 8..32 at :1933),
        // r.TSR.ShadingRejection.SampleCount 2, r.TSR.Velocity.WeightClampingSampleCount 4,
        // r.TSR.Velocity.WeightClampingPixelSpeed 1, r.TSR.ShadingRejection.Flickering.Period 2.
        constexpr float kMaxHistorySampleCount             = 16.0f;
        constexpr float kHistoryRejectionSampleCount       = 2.0f;
        constexpr float kVelocityWeightClampingSampleCount = 4.0f;
        constexpr float kVelocityWeightClampingPixelSpeed  = 1.0f;
        constexpr float kFlickeringFramePeriod             = 2.0f;
        // r.TSR.ShadingRejection.Flickering.MaxParallaxVelocity 10: pixels per frame at 1920 wide.
        constexpr float kFlickeringMaxParallaxVelocity     = 10.0f;

        using Kind = RDG::ShaderResourceKind;

        std::shared_ptr<const RDG::ShaderBindingLayout> MakeLayout( const char*                  shader,
                                                                    std::vector<RDG::ShaderSlot> slots )
        {
            return RDG::MakeIndexedLayout( RDG::ShaderBindingLayout{
                 .ShaderName = shader, .Slots = std::move( slots ), .PushConstantBytes = 0 } );
        }
        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRClearPrevTexturesShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRPrevAtomicBuffer );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRDilateVelocityShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, SceneDepthTexture );
            DESERT_SHADER_PARAMETER( Texture, VelocityTexture );
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( StorageTexture, DilatedVelocityTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ClosestDepthTexture );
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRPrevAtomicBuffer );
            DESERT_SHADER_PARAMETER( StorageTexture, ReprojectionJacobianTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ReprojectionBoundaryTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, DepthErrorMovingTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRDecimateHistoryShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( StorageTexture, DilatedVelocityTexture );
            DESERT_SHADER_PARAMETER( Texture, DepthErrorMovingTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ReprojectionJacobianTexture );
            DESERT_SHADER_PARAMETER( Texture, ClosestDepthTexture );
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRPrevAtomicBuffer );
            DESERT_SHADER_PARAMETER( Texture, PreviousGuideTexture );
            DESERT_SHADER_PARAMETER( Texture, PreviousMoireTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ReprojectedGuideTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ReprojectedMoireTexture );
            DESERT_SHADER_PARAMETER( Texture, ResurrectionGuideTexture );
            DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( StorageTexture, ResurrectedGuideTexture );
            DESERT_SHADER_PARAMETER( Texture, PreviousCoverageTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ReprojectedCoverageTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRDetectThinGeometryShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, SceneDepthTexture );
            DESERT_SHADER_PARAMETER( Texture, ThinGeometryCoverageTexture );
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( Texture, ReprojectedCoverageTexture );
            DESERT_SHADER_PARAMETER( Texture, ReprojectionBoundaryTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ThinGeometryTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, CoverageOutTexture );
            DESERT_SHADER_PARAMETER( Texture, FlickeringLumaTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRRejectShadingShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, DepthErrorMovingTexture );
            DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
            DESERT_SHADER_PARAMETER( Texture, ReprojectedGuideTexture );
            DESERT_SHADER_PARAMETER( Texture, ReprojectedMoireTexture );
            DESERT_SHADER_PARAMETER( Texture, ResurrectedGuideTexture );
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( StorageTexture, HistoryRejectionTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, GuideOutTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, MoireOutTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, AntiAliasInputTexture );
            DESERT_SHADER_PARAMETER( Texture, ThinGeometryTexture );
            DESERT_SHADER_PARAMETER( Texture, FlickeringLumaTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRSpatialAntiAliasingShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, AntiAliasInputTexture );
            DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
            DESERT_SHADER_PARAMETER( StorageTexture, AntiAliasingTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRUpdateHistoryShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
            DESERT_SHADER_PARAMETER( Texture, ResponsiveAaTexture );
            DESERT_SHADER_PARAMETER( Texture, DilatedVelocityTexture );
            DESERT_SHADER_PARAMETER( Texture, HistoryRejectionTexture );
            DESERT_SHADER_PARAMETER( Texture, AntiAliasingTexture );
            DESERT_SHADER_PARAMETER( Texture, PreviousHistoryTexture );
            DESERT_SHADER_PARAMETER( Texture, ClosestDepthTexture );
            DESERT_SHADER_PARAMETER( Texture, ReprojectionJacobianTexture );
            DESERT_SHADER_PARAMETER( Texture, ReprojectionBoundaryTexture );
            DESERT_SHADER_PARAMETER( Texture, ResurrectionHistoryTexture );
            DESERT_SHADER_PARAMETER( Texture, DepthErrorMovingTexture );
            DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( StorageTexture, CycleEnvelopeTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, CycleAccumTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, CycleTravelTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, HistoryOutTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, OutputTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ProbeOutTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRProbeViewShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, ProbeTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, OutputTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRResolveHistoryShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, CurrentHistoryTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, ResolveRowsTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRResolveHistoryVerticalShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, ResolveRowsTexture );
            DESERT_SHADER_PARAMETER( StorageTexture, OutputTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRResurrectionRecordShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, PersistentSourceTexture );
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( StorageTexture, DestinationColorTexture );
        };

        // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
        struct TSRMeasureFlickeringLumaShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, TSRParamsBuffer );
            DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
            DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
            DESERT_SHADER_PARAMETER( StorageTexture, FlickeringLumaTexture );
        };

    } // namespace

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrClearPrevTexturesLayout()
    {
        static const auto layout =
             MakeLayout( kClearPrevTextures, { { "TSRParamsBuffer", Kind::StorageBuffer },
                                               { "TSRPrevAtomicBuffer", Kind::StorageBuffer } } );
        return layout;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrDilateVelocityLayout()
    {
        static const auto layout =
             MakeLayout( kDilateVelocity, { { "TSRParamsBuffer", Kind::StorageBuffer },
                                            { "SceneDepthTexture", Kind::Texture },
                                            { "VelocityTexture", Kind::Texture },
                                            { "PointClampSampler", Kind::Sampler },
                                            { "DilatedVelocityTexture", Kind::StorageTexture },
                                            { "ClosestDepthTexture", Kind::StorageTexture },
                                            { "TSRPrevAtomicBuffer", Kind::StorageBuffer },
                                            { "ReprojectionJacobianTexture", Kind::StorageTexture },
                                            { "ReprojectionBoundaryTexture", Kind::StorageTexture },
                                            { "DepthErrorMovingTexture", Kind::StorageTexture } } );
        return layout;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrDetectThinGeometryLayout( const bool intensityLines )
    {
        const auto slots = []( const bool withLuma )
        {
            std::vector<RDG::ShaderSlot> list{ { "TSRParamsBuffer", Kind::StorageBuffer },
                                               { "SceneDepthTexture", Kind::Texture },
                                               { "ThinGeometryCoverageTexture", Kind::Texture },
                                               { "ReprojectedCoverageTexture", Kind::Texture },
                                               { "ReprojectionBoundaryTexture", Kind::Texture },
                                               { "PointClampSampler", Kind::Sampler },
                                               { "ThinGeometryTexture", Kind::StorageTexture },
                                               { "CoverageOutTexture", Kind::StorageTexture } };
            if ( withLuma )
                list.push_back( { "FlickeringLumaTexture", Kind::Texture } );
            return list;
        };
        static const auto withLuma = MakeLayout( kDetectThinGeometry, slots( true ) );
        static const auto plain    = MakeLayout( kDetectThinGeometry, slots( false ) );
        return intensityLines ? withLuma : plain;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrMeasureFlickeringLumaLayout()
    {
        static const auto layout =
             MakeLayout( kMeasureFlickeringLuma, { { "TSRParamsBuffer", Kind::StorageBuffer },
                                                   { "SceneColorTexture", Kind::Texture },
                                                   { "PointClampSampler", Kind::Sampler },
                                                   { "FlickeringLumaTexture", Kind::StorageTexture } } );
        return layout;
    }

    bool TsrThinGeometryVaryingRange( const TsrQuality& quality )
    {
        return quality.ThinGeometryDetection && kThinGeometryShadingRangeIsVarying &&
               ( quality.ShadingRejectionFlickering || kThinGeometryMinKeepLineContrast != 0.0f );
    }

    bool TsrThinGeometryIntensityLines( const TsrQuality& quality )
    {
        return TsrThinGeometryVaryingRange( quality ) && kThinGeometryMinKeepLineContrast != 0.0f;
    }

    // UE ShouldAddTSRMainFlickeringLumaPass: the flickering heuristic (TSR.RejectShading's moire input; the period
    // is kFlickeringFramePeriod, never 0) or thin geometry's intensity lines read the opaque luma.
    bool TsrMeasuresFlickeringLuma( const TsrQuality& quality )
    {
        return quality.ShadingRejectionFlickering || TsrThinGeometryIntensityLines( quality );
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrDecimateHistoryLayout( const bool thinGeometry )
    {
        const auto slots = []( const bool withCoverage )
        {
            std::vector<RDG::ShaderSlot> list{ { "TSRParamsBuffer", Kind::StorageBuffer },
                                               { "DilatedVelocityTexture", Kind::StorageTexture },
                                               { "DepthErrorMovingTexture", Kind::Texture },
                                               { "ReprojectionJacobianTexture", Kind::StorageTexture },
                                               { "ClosestDepthTexture", Kind::Texture },
                                               { "TSRPrevAtomicBuffer", Kind::StorageBuffer },
                                               { "PreviousGuideTexture", Kind::Texture },
                                               { "PreviousMoireTexture", Kind::Texture },
                                               { "ReprojectedGuideTexture", Kind::StorageTexture },
                                               { "ReprojectedMoireTexture", Kind::StorageTexture },
                                               { "ResurrectionGuideTexture", Kind::Texture },
                                               { "LinearClampSampler", Kind::Sampler },
                                               { "PointClampSampler", Kind::Sampler },
                                               { "ResurrectedGuideTexture", Kind::StorageTexture } };
            if ( withCoverage )
            {
                list.push_back( { "PreviousCoverageTexture", Kind::Texture } );
                list.push_back( { "ReprojectedCoverageTexture", Kind::StorageTexture } );
            }
            return list;
        };
        static const auto withCoverage = MakeLayout( kDecimateHistory, slots( true ) );
        static const auto plain        = MakeLayout( kDecimateHistory, slots( false ) );
        return thinGeometry ? withCoverage : plain;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrRejectShadingLayout( const bool thinGeometry )
    {
        const auto slots = []( const bool withThinGeometry )
        {
            std::vector<RDG::ShaderSlot> list{ { "TSRParamsBuffer", Kind::StorageBuffer },
                                               { "DepthErrorMovingTexture", Kind::Texture },
                                               { "SceneColorTexture", Kind::Texture },
                                               { "ReprojectedGuideTexture", Kind::Texture },
                                               { "ReprojectedMoireTexture", Kind::Texture },
                                               { "ResurrectedGuideTexture", Kind::Texture },
                                               { "PointClampSampler", Kind::Sampler },
                                               { "HistoryRejectionTexture", Kind::StorageTexture },
                                               { "GuideOutTexture", Kind::StorageTexture },
                                               { "MoireOutTexture", Kind::StorageTexture },
                                               { "AntiAliasInputTexture", Kind::StorageTexture },
                                               { "FlickeringLumaTexture", Kind::Texture } };
            if ( withThinGeometry )
                list.push_back( { "ThinGeometryTexture", Kind::Texture } );
            return list;
        };
        static const auto withThinGeometry = MakeLayout( kRejectShading, slots( true ) );
        static const auto plain            = MakeLayout( kRejectShading, slots( false ) );
        return thinGeometry ? withThinGeometry : plain;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrSpatialAntiAliasingLayout()
    {
        static const auto layout =
             MakeLayout( kSpatialAntiAliasing, { { "TSRParamsBuffer", Kind::StorageBuffer },
                                                 { "AntiAliasInputTexture", Kind::Texture },
                                                 { "LinearClampSampler", Kind::Sampler },
                                                 { "AntiAliasingTexture", Kind::StorageTexture } } );
        return layout;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrUpdateHistoryLayout( const bool writesOutput,
                                                                                   const bool probe )
    {
        const auto slots = []( const bool withOutput, const bool withProbe )
        {
            std::vector<RDG::ShaderSlot> list{ { "TSRParamsBuffer", Kind::StorageBuffer },
                                               { "SceneColorTexture", Kind::Texture },
                                               { "ResponsiveAaTexture", Kind::Texture },
                                               { "DilatedVelocityTexture", Kind::Texture },
                                               { "HistoryRejectionTexture", Kind::Texture },
                                               { "AntiAliasingTexture", Kind::Texture },
                                               { "PreviousHistoryTexture", Kind::Texture },
                                               { "ClosestDepthTexture", Kind::Texture },
                                               { "ReprojectionJacobianTexture", Kind::Texture },
                                               { "ReprojectionBoundaryTexture", Kind::Texture },
                                               { "ResurrectionHistoryTexture", Kind::Texture },
                                               // The surface's own world motion (TSR.DilateVelocity), for the input
                                               // rebuild rule (Common/TSRCommon.glslh DecodeWorldMoving).
                                               { "DepthErrorMovingTexture", Kind::Texture },
                                               { "LinearClampSampler", Kind::Sampler },
                                               { "PointClampSampler", Kind::Sampler },
                                               // The temporal cycle's three read-write images
                                               // (TemporalSuperResolutionLayout.hpp: shader bindings 16, 17, 18
                                               // in both variants).
                                               { "CycleEnvelopeTexture", Kind::StorageTexture },
                                               { "CycleAccumTexture", Kind::StorageTexture },
                                               { "CycleTravelTexture", Kind::StorageTexture },
                                               { "HistoryOutTexture", Kind::StorageTexture } };
            if ( withOutput )
                list.push_back( { "OutputTexture", Kind::StorageTexture } );
            // The TSR_PROBE=1 variant's TSR.Probe (Common/TSRRebuild.glslh TSR_PROBE_BINDING, shader binding 19).
            if ( withProbe )
                list.push_back( { "ProbeOutTexture", Kind::StorageTexture } );
            return list;
        };
        static const auto withOutput       = MakeLayout( kUpdateHistory, slots( true, false ) );
        static const auto historyOnly      = MakeLayout( kUpdateHistory, slots( false, false ) );
        static const auto withOutputProbe  = MakeLayout( kUpdateHistory, slots( true, true ) );
        static const auto historyOnlyProbe = MakeLayout( kUpdateHistory, slots( false, true ) );
        if ( probe )
            return writesOutput ? withOutputProbe : historyOnlyProbe;
        return writesOutput ? withOutput : historyOnly;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrResolveHistoryLayout()
    {
        static const auto layout =
             MakeLayout( kResolveHistory, { { "TSRParamsBuffer", Kind::StorageBuffer },
                                            { "CurrentHistoryTexture", Kind::Texture },
                                            { "ResolveRowsTexture", Kind::StorageTexture } } );
        return layout;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrResolveHistoryVerticalLayout()
    {
        static const auto layout =
             MakeLayout( kResolveHistoryVertical, { { "TSRParamsBuffer", Kind::StorageBuffer },
                                                    { "ResolveRowsTexture", Kind::Texture },
                                                    { "OutputTexture", Kind::StorageTexture } } );
        return layout;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrRecordPersistentFrameLayout()
    {
        static const auto layout =
             MakeLayout( kRecordPersistent, { { "TSRParamsBuffer", Kind::StorageBuffer },
                                              { "PersistentSourceTexture", Kind::Texture },
                                              { "PointClampSampler", Kind::Sampler },
                                              { "DestinationColorTexture", Kind::StorageTexture } } );
        return layout;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TsrProbeViewLayout()
    {
        static const auto layout = MakeLayout( kProbeView, { { "TSRParamsBuffer", Kind::StorageBuffer },
                                                             { "ProbeTexture", Kind::Texture },
                                                             { "OutputTexture", Kind::StorageTexture } } );
        return layout;
    }

    int TsrSpatialAntiAliasingIterations( const TsrQuality& quality, const ResolutionSplit& split )
    {
        // GRASS-AA-ALL D1: at a render equal to the output the frame is already at the output's resolution, and
        // the rejected history's spatial anti-aliasing only smeared the first frames of a turn and of its stop
        // (grass sharp 40.2 / 39.2 against 50.4 / 49.5 without it, KO4 scn-1210-001418).
        if ( split.Render == split.Output )
            return 0;
        return quality.RejectionAntiAliasing >= 2 ? 8 : quality.RejectionAntiAliasing == 1 ? 3 : 0;
    }

    namespace
    {
        // The defines of each varying TSR program at one quality - the one statement AddPasses dispatches and
        // ProgramVariants cooks.
        struct TsrPassDefines
        {
            std::string Decimate;
            std::string Reject;
            std::string ThinGeometry;
            std::string Spatial;
            std::string Update;
        };

        TsrPassDefines TsrPassDefinesFor( const TsrQuality& quality, const ResolutionSplit& split,
                                          const bool historyIsOutput, const bool probe )
        {
            TsrPassDefines defines;
            defines.Decimate = std::format( "TSR_THIN_GEOMETRY={}", quality.ThinGeometryDetection ? 1 : 0 );
            // UE DIM_THIN_GEOMETRY_DETECTION: RejectShading reads TSR.ThinGeometry and relaxes its clamp box by it.
            defines.Reject = defines.Decimate;
            // UE DIM_VARYING_RANGE_DETECTION / DIM_INTENSITY_LINE_DETECTION (TsrThinGeometryVaryingRange).
            defines.ThinGeometry = std::format( "TSR_THIN_VARYING_RANGE={};TSR_THIN_INTENSITY_LINE={}",
                                                TsrThinGeometryVaryingRange( quality ) ? 1 : 0,
                                                TsrThinGeometryIntensityLines( quality ) ? 1 : 0 );
            defines.Spatial =
                 std::format( "TSR_SPATIAL_AA_ITERATIONS={}", TsrSpatialAntiAliasingIterations( quality, split ) );
            // TSR_PROBE (Common/TSRRebuild.glslh): 1 only while the "TSR Probe" view is on - the variant that also
            // stores TSR.Probe; 0 has no probe image, no store and no cost.
            defines.Update = std::format( "TSR_UPDATE_QUALITY={};TSR_WRITE_OUTPUT={};TSR_PROBE={}",
                                          quality.HistoryUpdateQuality, historyIsOutput ? 1 : 0, probe ? 1 : 0 );
            return defines;
        }

        // Every program (with its defines, "" = the default program) one frame's chain dispatches.
        std::vector<std::pair<const char*, std::string>> TsrProgramsUsed( const TsrQuality&     quality,
                                                                          const TsrPassDefines& defines,
                                                                          const bool            historyIsOutput,
                                                                          const bool            recordThisFrame,
                                                                          const bool            probe )
        {
            std::vector<std::pair<const char*, std::string>> used{ { kClearPrevTextures, "" },
                                                                   { kDilateVelocity, "" },
                                                                   { kDecimateHistory, defines.Decimate },
                                                                   { kRejectShading, defines.Reject },
                                                                   { kSpatialAntiAliasing, defines.Spatial },
                                                                   { kUpdateHistory, defines.Update } };
            if ( quality.ThinGeometryDetection )
                used.emplace_back( kDetectThinGeometry, defines.ThinGeometry );
            if ( !historyIsOutput )
            {
                used.emplace_back( kResolveHistory, "" );
                used.emplace_back( kResolveHistoryVertical, "" );
            }
            if ( recordThisFrame )
            {
                used.emplace_back( kRecordPersistent, "TSR_RECORD_GUIDE=0" );
                used.emplace_back( kRecordPersistent, "TSR_RECORD_GUIDE=1" );
            }
            if ( probe )
                used.emplace_back( kProbeView, "" );
            return used;
        }
    } // namespace

    int TsrResurrectionSlot( const TsrHistory& previous, const uint64_t thisFrame )
    {
        // The oldest recorded frame: NextSlot when it is recorded (both are), else the other one.
        int slot = -1;
        if ( previous.Frames[previous.NextSlot].Recorded )
            slot = static_cast<int>( previous.NextSlot );
        else
        {
            for ( uint32_t i = 0; i < kTsrPersistentFrameCount; ++i )
                if ( previous.Frames[i].Recorded )
                {
                    slot = static_cast<int>( i );
                    break;
                }
        }
        // UE bCanResurrectHistory: resurrecting the previous frame is the ordinary reprojection.
        if ( slot >= 0 && previous.Frames[static_cast<std::size_t>( slot )].Frame + 1 == thisFrame )
            return -1;
        return slot;
    }

    TsrQuality ReadTsrQuality( const Common::Scalability::ResolvedQuality& quality )
    {
        using P = Common::Scalability::Parameter;
        // Resolve clamps every row to its spec range, so the values below are inside the ranges the shaders and
        // the extent rule are written for.
        return TsrQuality{ .HistoryScreenPercentage    = quality.As<int>( P::TsrHistoryScreenPercentage ),
                           .HistoryUpdateQuality       = quality.As<int>( P::TsrHistoryUpdateQuality ),
                           .ShadingRejectionFlickering = quality.As<int>( P::TsrShadingRejectionFlickering ) != 0,
                           .RejectionAntiAliasing      = quality.As<int>( P::TsrRejectionAntiAliasing ),
                           .ReprojectionField          = quality.As<int>( P::TsrReprojectionField ) != 0,
                           .Resurrection               = quality.As<int>( P::TsrResurrection ) != 0,
                           .ThinGeometryDetection = Project::CurrentRendererSettings().TsrThinGeometryDetection };
    }

    TsrQuality ReadTaaQuality( const Common::Scalability::ResolvedQuality& quality )
    {
        using P = Common::Scalability::Parameter;
        // The TAA preset over the chain: a history above the output grid (kTaaHistoryScreenPercentage) and the
        // row TAA always had, AntiAliasing.TemporalQuality (0..2, clamped by Resolve), as the history kernel's
        // quality; every rejection heuristic at its lowest, so TSR.MeasureFlickeringLuma, TSR.DetectThinGeometry
        // and TSR.RecordPersistentFrame do not run. The reprojection field is not a rejection heuristic but the
        // reprojection itself (depth-anti-aliased, with the jacobian of the parallax stretch on a walk): the TAA
        // preset shares TSR's row, AntiAliasing.TSR.ReprojectionField, its one source. Its passes and textures
        // (TSR.DilateVelocity, TSR.ReprojectionJacobian / Boundary) exist for every preset; the row is a uniform.
        return TsrQuality{ .HistoryScreenPercentage    = kTaaHistoryScreenPercentage,
                           .HistoryUpdateQuality       = quality.As<int>( P::TemporalAAQuality ),
                           .ShadingRejectionFlickering = false,
                           .RejectionAntiAliasing      = 0,
                           .ReprojectionField          = quality.As<int>( P::TsrReprojectionField ) != 0,
                           .Resurrection               = false,
                           .ThinGeometryDetection      = false };
    }

    TsrQuality TemporalQualityOf( const TemporalMethod                        method,
                                  const Common::Scalability::ResolvedQuality& quality )
    {
        return method == TemporalMethod::TSR ? ReadTsrQuality( quality ) : ReadTaaQuality( quality );
    }

    RDG::Extent3D TsrResolveExtent( const ResolutionSplit& split )
    {
        const ViewExtent& extent =
             split.Mode == Common::Scalability::ScaleMode::Supersample ? split.Render : split.Output;
        return RDG::Extent3D{ extent.Width, extent.Height, 1 };
    }

    RDG::Extent3D TsrHistoryExtent( const ResolutionSplit& split, const TsrQuality& quality )
    {
        // Per side: the output scaled by the history percentage, never below the grid the kernel writes (at
        // Supersample the render grid exceeds a 100 % history: the history holds at least every render pixel).
        const RDG::Extent3D resolve = TsrResolveExtent( split );
        const auto          side    = [&]( uint32_t output, uint32_t resolveSide )
        {
            const uint64_t scaled =
                 ( static_cast<uint64_t>( output ) *
                        static_cast<uint64_t>( std::max( quality.HistoryScreenPercentage, 1 ) ) +
                   50u ) /
                 100u;
            return static_cast<uint32_t>( std::max<uint64_t>( { scaled, resolveSide, 1u } ) );
        };
        return RDG::Extent3D{ side( split.Output.Width, resolve.Width ),
                              side( split.Output.Height, resolve.Height ), 1 };
    }

    TsrParams MakeTsrParams( const ViewFrame& frame, const RDG::Extent3D history, const TsrQuality& quality,
                             const TsrPersistentFrame* resurrection )
    {
        TsrParams params;
        params.InvViewProjection  = frame.InvViewProjection;
        params.PrevViewProjection = frame.PrevViewProjection;
        params.PrevInvProjection  = glm::inverse( frame.PrevProjection );
        params.PrevInvViewProjection = frame.PrevInvViewProjection;
        // UE :2140-2148: this clip to the previous clip through the two views' rotations alone (no translation).
        params.RotationalClipToPrevClip = frame.PrevProjection * glm::mat4( glm::mat3( frame.PrevView ) ) *
                                          glm::mat4( glm::mat3( frame.InvView ) ) * frame.InvProjection;
        params.RenderSize         = glm::vec2( static_cast<float>( frame.Split.Render.Width ),
                                               static_cast<float>( frame.Split.Render.Height ) );
        params.HistorySize =
             glm::vec2( static_cast<float>( history.Width ), static_cast<float>( history.Height ) );
        // The grid the kernel writes (TsrResolveExtent): the output at Upscale and Native, the render grid at
        // Supersample (SupersampleResolve brings it to the output). Every "output" below is this grid.
        const RDG::Extent3D resolve = TsrResolveExtent( frame.Split );
        params.OutputSize = glm::vec2( static_cast<float>( resolve.Width ), static_cast<float>( resolve.Height ) );
        params.JitterUv     = frame.JitterNdc * glm::vec2( 0.5f, -0.5f ); // Velocity.hpp: uv = ndc * (0.5, -0.5)
        params.HistoryValid = frame.HistoryValid() ? 1.0f : 0.0f;

        // UE :3218-3226. OutputToHistoryResolutionFraction = History / Output (the resolve grid).
        const float outputToHistory =
             resolve.Width > 0 ? static_cast<float>( history.Width ) / static_cast<float>( resolve.Width ) : 1.0f;
        const float outputToHistorySquare = outputToHistory * outputToHistory;
        params.HistorySampleCount         = kMaxHistorySampleCount / outputToHistorySquare;
        params.HistoryHisteresis          = 1.0f / params.HistorySampleCount;
        params.WeightClampingRejection =
             1.0f - ( kHistoryRejectionSampleCount / outputToHistorySquare ) * params.HistoryHisteresis;
        params.WeightClampingPixelSpeedAmplitude =
             std::clamp( 1.0f - kVelocityWeightClampingSampleCount * params.HistoryHisteresis, 0.0f, 1.0f );
        params.InvWeightClampingPixelSpeed = 1.0f / ( kVelocityWeightClampingPixelSpeed * outputToHistory );
        params.InputToHistoryFactor =
             frame.Split.Render.Width > 0
                  ? static_cast<float>( history.Width ) / static_cast<float>( frame.Split.Render.Width )
                  : 1.0f;
        params.FlickeringFramePeriod     = kFlickeringFramePeriod;
        params.EnableFlickeringHeuristic = quality.ShadingRejectionFlickering ? 1.0f : 0.0f;
        // UE :2528-2529 (the frame-rate cap's factor is 1: no cap is modelled).
        params.InvFlickeringMaxParallaxVelocity =
             frame.Split.Render.Width > 0
                  ? 1920.0f / ( kFlickeringMaxParallaxVelocity * static_cast<float>( frame.Split.Render.Width ) )
                  : 0.0f;
        params.ReprojectionField         = quality.ReprojectionField ? 1.0f : 0.0f;
        params.InvProjection             = frame.InvProjection;
        params.Projection                = frame.Projection;
        // UE :2531, OutputToInputResolutionFraction = Render / Output (the resolve grid; 1 at Supersample).
        const float outputToInput =
             resolve.Width > 0
                  ? static_cast<float>( frame.Split.Render.Width ) / static_cast<float>( resolve.Width )
                  : 1.0f;
        const float antiAliasPixelSpeed =
             std::max( kReprojectionFieldAntiAliasPixelSpeed / std::max( outputToInput, 1e-6f ), 1.0f / 64.0f );
        params.ReprojectionFieldAntiAliasVelocityThreshold = antiAliasPixelSpeed * antiAliasPixelSpeed;
        if ( resurrection != nullptr )
        {
            params.ClipToResurrectionClip = resurrection->ViewProjection * frame.InvViewProjection;
            params.ResurrectionEnabled    = 1.0f;
            params.ResurrectionPreExposureCorrection = frame.PreExposure / resurrection->PreExposure;
        }
        // The weights' constant working space (TemporalSuperResolutionLayout.hpp): the pre-exposed colour times
        // 1 / middle grey, never the adapted luminance (UE HdrWeightY, Exposure = 1).
        params.WeightExposure               = 1.0f / kExposureMiddleGrey;
        params.HistoryPreExposureCorrection = frame.PreExposure / frame.PrevPreExposure;

        // A perspective projection has w = -z (P[3][3] == 0), an orthographic one w = 1 (P[3][3] == 1).
        const float pixelsHigh       = std::max( params.RenderSize.y, 1.0f );
        const float p11              = std::max( std::abs( frame.PrevProjection[1][1] ), 1e-6f );
        const bool  ortho            = frame.PrevProjection[3][3] == 1.0f;
        params.DepthPixelRadiusScale = ortho ? 0.0f : 1.0f / ( pixelsHigh * p11 );
        params.DepthPixelRadiusBias  = ortho ? 1.0f / ( pixelsHigh * p11 ) : 0.0f;
        params.ThinGeometryDetection = quality.ThinGeometryDetection ? 1.0f : 0.0f;

        // THE TEMPORAL CYCLE (ViewFrame::NoiseCycleLength, owned by SceneViewState): the jitter and every per-frame
        // noise repeat together every CycleLength frames, so the envelope spans one cycle and the accumulator
        // closes the exact mean of one.
        // The modulo keeps the phase in range when the index stands frozen (FrameDeterminism::FrozenNoiseIndex).
        // Never 0: TemporalCycleLength is at least kTemporalCycleMinFrames, and so is the field's initialiser.
        const uint32_t cycleLength = frame.NoiseCycleLength;
        params.CycleLength         = static_cast<float>( cycleLength );
        params.CyclePhase          = static_cast<float>( frame.NoiseIndex % cycleLength );
        // The three cycle histories belong to the same TemporalHistory set as the colour history, recreated and
        // reset with it, and TSR.UpdateHistory stores every pixel of all three every frame (single images, loaded
        // and stored at the pixel): they hold this view's previous frame exactly when the colour history does.
        params.CycleHistoryValid = params.HistoryValid;
        // One cycle at a history pixel gathers InputToHistoryFactor^2 render samples per frame when the history is
        // finer than the render, one when it is not.
        params.CycleCapacity =
             params.CycleLength * std::max( 1.0f, params.InputToHistoryFactor * params.InputToHistoryFactor );
        return params;
    }

    TemporalSuperResolution::TemporalSuperResolution( const TemporalMethod method ) : m_Method( method )
    {
        assert( ( method == TemporalMethod::TSR || method == TemporalMethod::TAA ||
                  method == TemporalMethod::TAAU ) &&
                "TemporalSuperResolution resolves TemporalMethod::TSR, TAA and TAAU only" );
    }

    TemporalSuperResolution::~TemporalSuperResolution() = default;

    std::string_view TemporalSuperResolution::DebugName() const
    {
        switch ( m_Method )
        {
            case TemporalMethod::TAA:
                return "TAA";
            case TemporalMethod::TAAU:
                return "TAAU";
            default:
                return "TSR";
        }
    }

    bool TemporalSuperResolution::Supports( const ResolutionSplit& split ) const
    {
        using Common::Scalability::ScaleMode;
        switch ( m_Method )
        {
            // TAA: the same-extent method - Native, and Supersample, where the chain resolves on the render grid
            // (TsrResolveExtent) and SupersampleResolve follows.
            case TemporalMethod::TAA:
                return split.Mode == ScaleMode::Native || split.Mode == ScaleMode::Supersample;
            // TAAU: TAA below 100 %, the chain resolves to the output.
            case TemporalMethod::TAAU:
                return split.Mode == ScaleMode::Upscale;
            // UE TSR resolves r.ScreenPercentage 100 too (the same chain at a 1:1 ratio); above it the frame is
            // supersampled and Scalability Resolve refuses TSR there (SupersampleRefusal).
            default:
                return split.Mode == ScaleMode::Upscale || split.Mode == ScaleMode::Native;
        }
    }

    std::vector<HistoryTextureDesc>
    TemporalSuperResolution::HistoryDescs( const ResolutionSplit&                      split,
                                           const Common::Scalability::ResolvedQuality& quality ) const
    {
        const TsrQuality   tsr = TemporalQualityOf( m_Method, quality );
        HistoryTextureDesc color;
        color.Desc.Size    = TsrHistoryExtent( split, tsr );
        color.Desc.Format  = kColorFormat;
        color.Name         = kColorHistory;
        color.PreviousName = kColorHistoryPrevious;

        HistoryTextureDesc guide;
        guide.Desc.Size    = RDG::Extent3D{ split.Render.Width, split.Render.Height, 1 };
        guide.Desc.Format  = kColorFormat;
        guide.Name         = kGuideHistory;
        guide.PreviousName = kGuideHistoryPrevious;

        HistoryTextureDesc moire = guide;
        moire.Name               = kMoireHistory;
        moire.PreviousName       = kMoireHistoryPrevious;

        // THE TEMPORAL CYCLE (TemporalSuperResolutionLayout.hpp): three single images beside the colour history,
        // at its extent, in the layout's order (envelope, accumulator, travel). Persistent, never swapped: every
        // pixel reads and writes only its own texel, so TSR.UpdateHistory loads last frame's value and stores this
        // frame's into the same image, and no .Previous side exists.
        HistoryTextureDesc cycleEnvelope = color;
        cycleEnvelope.Desc.Format        = kColorFormat;
        cycleEnvelope.Lifetime           = HistoryLifetime::Persistent;
        cycleEnvelope.Name               = kCycleEnvelopeHistory;
        cycleEnvelope.PreviousName       = "";

        HistoryTextureDesc cycleAccum = cycleEnvelope;
        cycleAccum.Name               = kCycleAccumHistory;

        HistoryTextureDesc cycleTravel = cycleEnvelope;
        cycleTravel.Name               = kCycleTravelHistory;

        std::vector<HistoryTextureDesc> descs{ color, guide, moire, cycleEnvelope, cycleAccum, cycleTravel };
        // r.TSR.Resurrection: the persistent frames (UE: the persistent slices of the history arrays).
        for ( std::size_t i = 0; tsr.Resurrection && i < kTsrPersistentFrameCount; ++i )
        {
            HistoryTextureDesc persistent = color;
            persistent.Lifetime           = HistoryLifetime::Persistent;
            persistent.Name               = kPersistentColorNames[i];
            persistent.PreviousName       = "";
            descs.push_back( persistent );
        }
        for ( std::size_t i = 0; tsr.Resurrection && i < kTsrPersistentFrameCount; ++i )
        {
            HistoryTextureDesc persistent = guide;
            persistent.Lifetime           = HistoryLifetime::Persistent;
            persistent.Name               = kPersistentGuideNames[i];
            persistent.PreviousName       = "";
            descs.push_back( persistent );
        }
        // The project's r.TSR.ThinGeometryDetection: the coverage history (UE History.CoverageArray, R8 there; R32F
        // here, a storage format Vulkan guarantees).
        if ( tsr.ThinGeometryDetection )
        {
            HistoryTextureDesc coverage = guide;
            coverage.Desc.Format        = kDepthFormat;
            coverage.Name               = kCoverageHistory;
            coverage.PreviousName       = kCoverageHistoryPrevious;
            descs.push_back( coverage );
        }
        return descs;
    }

    Common::ResultStr<TemporalUpscalerOutputs>
    TemporalSuperResolution::AddPasses( RDG::Builder& graph, const ViewFrame& frame,
                                        const TemporalUpscalerInputs& inputs ) const
    {
        const auto missing = [&]( std::string_view what ) -> Common::ResultStr<TemporalUpscalerOutputs>
        {
            return Common::MakeFormattedError<TemporalUpscalerOutputs>(
                 "{}", std::format( "TSR: the input {} is not a texture of this graph", what ) );
        };
        if ( !inputs.SceneColor.IsValid() )
            return missing( "SceneColor" );
        if ( !inputs.SceneDepth.IsValid() )
            return missing( "SceneDepth" );
        if ( !inputs.Velocity.IsValid() )
            return missing( "Velocity" );
        if ( !inputs.ResponsiveAA.IsValid() )
            return missing( "ResponsiveAA" );
        if ( !inputs.Black.IsValid() )
            return missing( "Black" );
        if ( inputs.Quality == nullptr )
            return Common::MakeFormattedError<TemporalUpscalerOutputs>(
                 "{}", "TSR: TemporalUpscalerInputs::Quality is null (its r.TSR.* rows are read from it)" );
        const TsrQuality  quality         = TemporalQualityOf( m_Method, *inputs.Quality );
        const bool        intensityLines  = TsrThinGeometryIntensityLines( quality );
        const bool        flickeringLuma  = TsrMeasuresFlickeringLuma( quality );
        if ( flickeringLuma && !inputs.OpaqueLuma.IsValid() )
            return missing( "OpaqueLuma (AddOpaquePasses' TSR.FlickeringLuma)" );
        const std::size_t declaredHistory = DeclaredHistoryCount( quality );
        if ( quality.ThinGeometryDetection && !inputs.ThinGeometryCoverage.IsValid() )
            return missing( "ThinGeometryCoverage" );
        if ( inputs.History.size() != declaredHistory )
            return Common::MakeFormattedError<TemporalUpscalerOutputs>(
                 "{}", std::format( "TSR: {} histories given, HistoryDescs declares {}", inputs.History.size(),
                                    declaredHistory ) );
        for ( const HistoryRefs& history : inputs.History )
            if ( !history.Previous.IsValid() || !history.Current.IsValid() )
                return missing( "history (one of TSR.History.Color / Guide / Moire / CycleEnvelope / CycleAccum / "
                                "CycleTravel / *.Persistent* / Coverage)" );
        const ResolutionSplit& split = frame.Split;
        if ( !Supports( split ) || split.Render.Width == 0 || split.Render.Height == 0 ||
             split.Output.Width == 0 || split.Output.Height == 0 )
            return Common::MakeFormattedError<TemporalUpscalerOutputs>(
                 "{}", std::format( "TSR: cannot resolve the split {}x{} -> {}x{} ({} %)", split.Render.Width,
                                    split.Render.Height, split.Output.Width, split.Output.Height,
                                    split.RenderScalePercent ) );

        const RDG::Extent3D render{ split.Render.Width, split.Render.Height, 1 };
        // The grid the kernel writes and TSR.Output has: the output, or the render grid at Supersample.
        const RDG::Extent3D resolve = TsrResolveExtent( split );
        const RDG::Extent3D history = TsrHistoryExtent( split, quality );
        const HistoryRefs   color   = inputs.History[kColorIndex];
        const HistoryRefs   guide   = inputs.History[kGuideIndex];
        const HistoryRefs   moire   = inputs.History[kMoireIndex];
        const HistoryRefs   cycleEnvelope = inputs.History[kCycleEnvelopeIndex];
        const HistoryRefs   cycleAccum    = inputs.History[kCycleAccumIndex];
        const HistoryRefs   cycleTravel   = inputs.History[kCycleTravelIndex];

        // The persistent-frame records (UE FTSRHistory). A reset history (camera cut, resize, method change)
        // starts over: the persistent textures' contents belong to the frames before it.
        auto        records  = std::make_shared<TsrHistory>();
        const auto* previous = dynamic_cast<const TsrHistory*>( inputs.PrevHistory.get() );
        if ( previous != nullptr && frame.HistoryValid() )
        {
            *records = *previous;
            ++records->AccumulatedFrames;
        }
        const int resurrectionSlot =
             quality.Resurrection && previous != nullptr && frame.HistoryValid()
                  ? TsrResurrectionSlot( *previous, records->AccumulatedFrames )
                  : -1;
        const TsrPersistentFrame* resurrection =
             resurrectionSlot >= 0 ? &previous->Frames[static_cast<std::size_t>( resurrectionSlot )] : nullptr;
        // UE: a persistent rolling index every PersistentFrameInterval frames, the first frame included.
        const bool recordThisFrame =
             quality.Resurrection && records->AccumulatedFrames % kTsrPersistentFrameInterval == 0;
        const uint32_t recordSlot = records->NextSlot;

        TsrParams params              = MakeTsrParams( frame, history, quality, resurrection );
        params.ThinGeometryFrameIndex = static_cast<float>( records->AccumulatedFrames % 64u );
        const RDG::BufferRef buffer = graph.CreateBuffer( RDG::BufferDesc{ sizeof( TsrParams ) }, "TSR.Params" );
        graph.QueueBufferUpload( buffer, std::as_bytes( std::span( &params, 1 ) ) );
        const RDG::BufferRef prevAtomic = graph.CreateBuffer(
             RDG::BufferDesc{ static_cast<uint64_t>( render.Width ) * render.Height * sizeof( uint32_t ) },
             "TSR.PrevAtomic" );

        const auto texture = [&]( RDG::Extent3D size, Core::Formats::ImageFormat format, const char* name )
        {
            RDG::TextureDesc desc;
            desc.Size   = size;
            desc.Format = format;
            return graph.CreateTexture( desc, name );
        };
        const RDG::TextureRef dilatedVelocity  = texture( render, kColorFormat, "TSR.DilatedVelocity" );
        const RDG::TextureRef closestDepth     = texture( render, kDepthFormat, "TSR.ClosestDepth" );
        const RDG::TextureRef reprojectedGuide = texture( render, kColorFormat, "TSR.ReprojectedGuide" );
        const RDG::TextureRef reprojectedMoire = texture( render, kColorFormat, "TSR.ReprojectedMoire" );
        const RDG::TextureRef historyRejection = texture( render, kColorFormat, "TSR.HistoryRejection" );
        const RDG::TextureRef antiAliasInput   = texture( render, kColorFormat, "TSR.AntiAliasInput" );
        const RDG::TextureRef antiAliasing     = texture( render, kUintFormat, "TSR.AntiAliasing" );
        const RDG::TextureRef reprojJacobian   = texture( render, kUintFormat, "TSR.ReprojectionJacobian" );
        const RDG::TextureRef reprojBoundary   = texture( render, kUintFormat, "TSR.ReprojectionBoundary" );
        const RDG::TextureRef depthErrorMoving = texture( render, kUintFormat, "TSR.DepthErrorMoving" );
        const RDG::TextureRef resurrectedGuide = texture( render, kColorFormat, "TSR.ResurrectedGuide" );
        // The project's r.TSR.ThinGeometryDetection: the coverage history pair, the reprojected coverage and the
        // thin-geometry weight (UE R8Output[ThinGeometryTextureIndex]); invalid refs without it (no pass names them).
        const HistoryRefs coverage =
             quality.ThinGeometryDetection ? inputs.History[declaredHistory - 1] : HistoryRefs{};
        const RDG::TextureRef reprojectedCoverage = quality.ThinGeometryDetection
                                                         ? texture( render, kDepthFormat, "TSR.ReprojectedCoverage" )
                                                         : RDG::TextureRef{};
        const RDG::TextureRef thinGeometry =
             quality.ThinGeometryDetection ? texture( render, kUintFormat, "TSR.ThinGeometry" ) : RDG::TextureRef{};
        // The resurrection frame's textures; with none this frame the shaders read nothing from them
        // (ResurrectionEnabled 0) and the slot holds System.Black (UE: BlackArrayDummy).
        const RDG::TextureRef resurrectionGuide =
             resurrection != nullptr
                  ? inputs.History[kPersistentGuideIndex + static_cast<std::size_t>( resurrectionSlot )].Previous
                  : inputs.Black;
        const RDG::TextureRef resurrectionColor =
             resurrection != nullptr
                  ? inputs.History[kPersistentColorIndex + static_cast<std::size_t>( resurrectionSlot )].Previous
                  : inputs.Black;
        const RDG::TextureRef sceneColorOutput = texture( resolve, kColorFormat, "TSR.Output" );
        // The "TSR Probe" view's target (Common/TSRRebuild.glslh TsrProbePack), only while the view is on.
        const RDG::TextureRef probe = inputs.Probe ? texture( history, kColorFormat, kProbeTarget ) : RDG::TextureRef{};
        const bool            historyIsOutput  = history.Width == resolve.Width && history.Height == resolve.Height;
        const auto            point            = RDG::SamplerDesc::PointClamp();
        const auto            linear           = RDG::SamplerDesc::LinearClamp();
        const auto            all              = RDG::SubresourceRange::All();
        constexpr auto        sampled          = RDG::Access::SampledCompute;

        // Every pipeline this frame's chain dispatches, made now: one that does not compile, or that the device
        // refuses (VulkanShader::Reflect: shared memory above maxComputeSharedMemorySize), refuses TSR for the frame
        // by name before a pass is added, instead of failing one pass at record time.
        const TsrPassDefines passDefines = TsrPassDefinesFor( quality, split, historyIsOutput, inputs.Probe );
        const std::string&   decimateDefines     = passDefines.Decimate;
        const std::string&   rejectDefines       = passDefines.Reject;
        const std::string&   thinGeometryDefines = passDefines.ThinGeometry;
        const std::string&   spatialDefines      = passDefines.Spatial;
        const std::string&   updateDefines       = passDefines.Update;
        {
            const auto used =
                 TsrProgramsUsed( quality, passDefines, historyIsOutput, recordThisFrame, inputs.Probe );
            for ( const auto& [shader, defines] : used )
            {
                std::string error;
                if ( !PipelineFor( shader, defines, error ) )
                    return Common::MakeFormattedError<TemporalUpscalerOutputs>( "{}",
                                                                                std::format( "TSR refused: {}", error ) );
            }
        }

        // The record-time half of every pass: the pipeline of (shader, defines), dispatched over @p extent.
        const auto dispatch =
             [this]( const char* shader, std::string defines, RDG::Extent3D extent, uint32_t tile = kTsrGroupSize )
        {
            return [this, shader, defines = std::move( defines ), extent,
                    tile]( RDG::PassContext& context ) -> Common::BoolResultStr
            {
                std::string                            error;
                const std::shared_ptr<ComputePipeline> pipeline = PipelineFor( shader, defines, error );
                if ( !pipeline )
                    return Common::MakeError( error );
                const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                return Renderer::GetInstance().DispatchCompute( bindings, *pipeline,
                                                                ( extent.Width + tile - 1 ) / tile,
                                                                ( extent.Height + tile - 1 ) / tile, 1 );
            };
        };

        graph.AddPass(
             "TSR.ClearPrevTextures", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.Bindings( TsrClearPrevTexturesLayout(), RDG::NoOtherRouteFill() )
                      .Storage( TSRClearPrevTexturesShaderParameters::TSRParamsBuffer, buffer,
                                RDG::Access::StorageRead )
                      .Storage( TSRClearPrevTexturesShaderParameters::TSRPrevAtomicBuffer, prevAtomic,
                                RDG::Access::StorageWrite );
             },
             dispatch( kClearPrevTextures, "", render ) );

        graph.AddPass(
             "TSR.DilateVelocity", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.Bindings( TsrDilateVelocityLayout(), RDG::NoOtherRouteFill() )
                      .Storage( TSRDilateVelocityShaderParameters::TSRParamsBuffer, buffer,
                                RDG::Access::StorageRead )
                      .Texture( TSRDilateVelocityShaderParameters::SceneDepthTexture, inputs.SceneDepth, sampled,
                                all )
                      .Texture( TSRDilateVelocityShaderParameters::VelocityTexture, inputs.Velocity, sampled, all )
                      .Sampler( TSRDilateVelocityShaderParameters::PointClampSampler, point )
                      .Storage( TSRDilateVelocityShaderParameters::DilatedVelocityTexture, dilatedVelocity,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRDilateVelocityShaderParameters::ClosestDepthTexture, closestDepth,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRDilateVelocityShaderParameters::TSRPrevAtomicBuffer, prevAtomic,
                                RDG::Access::StorageWrite )
                      .Storage( TSRDilateVelocityShaderParameters::ReprojectionJacobianTexture, reprojJacobian,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRDilateVelocityShaderParameters::ReprojectionBoundaryTexture, reprojBoundary,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRDilateVelocityShaderParameters::DepthErrorMovingTexture, depthErrorMoving,
                                RDG::Access::StorageWrite, 0 );
             },
             dispatch( kDilateVelocity, "", render ) );

        graph.AddPass(
             "TSR.DecimateHistory", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 RDG::BindingBlockBuilder bindings =
                      pass.Bindings( TsrDecimateHistoryLayout( quality.ThinGeometryDetection ),
                                     RDG::NoOtherRouteFill() );
                 bindings
                      .Storage( TSRDecimateHistoryShaderParameters::TSRParamsBuffer, buffer,
                                RDG::Access::StorageRead )
                      .Storage( TSRDecimateHistoryShaderParameters::DilatedVelocityTexture, dilatedVelocity,
                                RDG::Access::StorageWrite, 0 )
                      .Texture( TSRDecimateHistoryShaderParameters::DepthErrorMovingTexture, depthErrorMoving,
                                sampled, all )
                      .Storage( TSRDecimateHistoryShaderParameters::ReprojectionJacobianTexture, reprojJacobian,
                                RDG::Access::StorageWrite, 0 )
                      .Texture( TSRDecimateHistoryShaderParameters::ClosestDepthTexture, closestDepth, sampled,
                                all )
                      .Storage( TSRDecimateHistoryShaderParameters::TSRPrevAtomicBuffer, prevAtomic,
                                RDG::Access::StorageRead )
                      .Texture( TSRDecimateHistoryShaderParameters::PreviousGuideTexture, guide.Previous, sampled,
                                all )
                      .Texture( TSRDecimateHistoryShaderParameters::PreviousMoireTexture, moire.Previous, sampled,
                                all )
                      .Storage( TSRDecimateHistoryShaderParameters::ReprojectedGuideTexture, reprojectedGuide,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRDecimateHistoryShaderParameters::ReprojectedMoireTexture, reprojectedMoire,
                                RDG::Access::StorageWrite, 0 )
                      .Texture( TSRDecimateHistoryShaderParameters::ResurrectionGuideTexture, resurrectionGuide,
                                sampled, all )
                      .Sampler( TSRDecimateHistoryShaderParameters::LinearClampSampler, linear )
                      .Sampler( TSRDecimateHistoryShaderParameters::PointClampSampler, point )
                      .Storage( TSRDecimateHistoryShaderParameters::ResurrectedGuideTexture, resurrectedGuide,
                                RDG::Access::StorageWrite, 0 );
                 if ( quality.ThinGeometryDetection )
                     bindings
                          .Texture( TSRDecimateHistoryShaderParameters::PreviousCoverageTexture, coverage.Previous,
                                    sampled, all )
                          .Storage( TSRDecimateHistoryShaderParameters::ReprojectedCoverageTexture,
                                    reprojectedCoverage, RDG::Access::StorageWrite, 0 );
             },
             dispatch( kDecimateHistory, decimateDefines, render ) );

        // The project's r.TSR.ThinGeometryDetection (UE: after DecimateHistory, before RejectShading).
        if ( quality.ThinGeometryDetection )
            graph.AddPass(
                 "TSR.DetectThinGeometry", RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     RDG::BindingBlockBuilder bindings =
                          pass.Bindings( TsrDetectThinGeometryLayout( intensityLines ), RDG::NoOtherRouteFill() );
                     bindings
                          .Storage( TSRDetectThinGeometryShaderParameters::TSRParamsBuffer, buffer,
                                    RDG::Access::StorageRead )
                          .Texture( TSRDetectThinGeometryShaderParameters::SceneDepthTexture, inputs.SceneDepth,
                                    sampled, all )
                          .Texture( TSRDetectThinGeometryShaderParameters::ThinGeometryCoverageTexture,
                                    inputs.ThinGeometryCoverage, sampled, all )
                          .Sampler( TSRDetectThinGeometryShaderParameters::PointClampSampler, point )
                          .Texture( TSRDetectThinGeometryShaderParameters::ReprojectedCoverageTexture,
                                    reprojectedCoverage, sampled, all )
                          .Texture( TSRDetectThinGeometryShaderParameters::ReprojectionBoundaryTexture,
                                    reprojBoundary, sampled, all )
                          .Storage( TSRDetectThinGeometryShaderParameters::ThinGeometryTexture, thinGeometry,
                                    RDG::Access::StorageWrite, 0 )
                          .Storage( TSRDetectThinGeometryShaderParameters::CoverageOutTexture, coverage.Current,
                                    RDG::Access::StorageWrite, 0 );
                     if ( intensityLines )
                         bindings.Texture( TSRDetectThinGeometryShaderParameters::FlickeringLumaTexture,
                                           inputs.OpaqueLuma, sampled, all );
                 },
                 dispatch( kDetectThinGeometry, thinGeometryDefines, render, kThinGeometryTileOutput ) );

        graph.AddPass(
             "TSR.RejectShading", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 RDG::BindingBlockBuilder bindings =
                      pass.Bindings( TsrRejectShadingLayout( quality.ThinGeometryDetection ), RDG::NoOtherRouteFill() );
                 bindings
                      .Storage( TSRRejectShadingShaderParameters::TSRParamsBuffer, buffer,
                                RDG::Access::StorageRead )
                      .Texture( TSRRejectShadingShaderParameters::DepthErrorMovingTexture, depthErrorMoving,
                                sampled, all )
                      .Texture( TSRRejectShadingShaderParameters::SceneColorTexture, inputs.SceneColor, sampled,
                                all )
                      .Texture( TSRRejectShadingShaderParameters::ReprojectedGuideTexture, reprojectedGuide,
                                sampled, all )
                      .Texture( TSRRejectShadingShaderParameters::ReprojectedMoireTexture, reprojectedMoire,
                                sampled, all )
                      .Texture( TSRRejectShadingShaderParameters::ResurrectedGuideTexture, resurrectedGuide,
                                sampled, all )
                      .Sampler( TSRRejectShadingShaderParameters::PointClampSampler, point )
                      .Storage( TSRRejectShadingShaderParameters::HistoryRejectionTexture, historyRejection,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRRejectShadingShaderParameters::GuideOutTexture, guide.Current,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRRejectShadingShaderParameters::MoireOutTexture, moire.Current,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRRejectShadingShaderParameters::AntiAliasInputTexture, antiAliasInput,
                                RDG::Access::StorageWrite, 0 )
                      // Read only under EnableFlickeringHeuristic; otherwise the slot holds System.Black (UE:
                      // BlackDummy).
                      .Texture( TSRRejectShadingShaderParameters::FlickeringLumaTexture,
                                quality.ShadingRejectionFlickering ? inputs.OpaqueLuma : inputs.Black, sampled,
                                all );
                 if ( quality.ThinGeometryDetection )
                     bindings.Texture( TSRRejectShadingShaderParameters::ThinGeometryTexture, thinGeometry,
                                       sampled, all );
             },
             dispatch( kRejectShading, rejectDefines, render,
                       quality.ThinGeometryDetection ? kRejectShadingThinGeometryTile : kRejectShadingTile ) );

        // r.TSR.RejectionAntiAliasingQuality 0, or a render equal to the output (TsrSpatialAntiAliasingIterations):
        // no spatial AA; UpdateHistory reads a zero offset (the same shader writes it at 0 iterations, so
        // UpdateHistory's binding set never changes with the quality or the split).
        graph.AddPass(
             "TSR.SpatialAntiAliasing", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.Bindings( TsrSpatialAntiAliasingLayout(), RDG::NoOtherRouteFill() )
                      .Storage( TSRSpatialAntiAliasingShaderParameters::TSRParamsBuffer, buffer,
                                RDG::Access::StorageRead )
                      .Texture( TSRSpatialAntiAliasingShaderParameters::AntiAliasInputTexture, antiAliasInput,
                                sampled, all )
                      .Sampler( TSRSpatialAntiAliasingShaderParameters::LinearClampSampler, linear )
                      .Storage( TSRSpatialAntiAliasingShaderParameters::AntiAliasingTexture, antiAliasing,
                                RDG::Access::StorageWrite, 0 );
             },
             dispatch( kSpatialAntiAliasing, spatialDefines, render ) );

        graph.AddPass(
             "TSR.UpdateHistory", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 RDG::BindingBlockBuilder bindings =
                      pass.Bindings( TsrUpdateHistoryLayout( historyIsOutput, inputs.Probe ), RDG::NoOtherRouteFill() );
                 bindings
                      .Storage( TSRUpdateHistoryShaderParameters::TSRParamsBuffer, buffer,
                                RDG::Access::StorageRead )
                      .Texture( TSRUpdateHistoryShaderParameters::SceneColorTexture, inputs.SceneColor, sampled,
                                all )
                      .Texture( TSRUpdateHistoryShaderParameters::ResponsiveAaTexture, inputs.ResponsiveAA,
                                sampled, all )
                      .Texture( TSRUpdateHistoryShaderParameters::DilatedVelocityTexture, dilatedVelocity, sampled,
                                all )
                      .Texture( TSRUpdateHistoryShaderParameters::HistoryRejectionTexture, historyRejection,
                                sampled, all )
                      .Texture( TSRUpdateHistoryShaderParameters::AntiAliasingTexture, antiAliasing, sampled, all )
                      .Texture( TSRUpdateHistoryShaderParameters::PreviousHistoryTexture, color.Previous, sampled,
                                all )
                      .Texture( TSRUpdateHistoryShaderParameters::ClosestDepthTexture, closestDepth, sampled, all )
                      .Texture( TSRUpdateHistoryShaderParameters::ReprojectionJacobianTexture, reprojJacobian,
                                sampled, all )
                      .Texture( TSRUpdateHistoryShaderParameters::ReprojectionBoundaryTexture, reprojBoundary,
                                sampled, all )
                      .Texture( TSRUpdateHistoryShaderParameters::ResurrectionHistoryTexture, resurrectionColor,
                                sampled, all )
                      .Texture( TSRUpdateHistoryShaderParameters::DepthErrorMovingTexture, depthErrorMoving,
                                sampled, all )
                      .Sampler( TSRUpdateHistoryShaderParameters::LinearClampSampler, linear )
                      .Sampler( TSRUpdateHistoryShaderParameters::PointClampSampler, point )
                      // The cycle's single images (Previous == Current): loaded and stored at the pixel, and
                      // StorageWrite is the read-modify-write access.
                      .Storage( TSRUpdateHistoryShaderParameters::CycleEnvelopeTexture, cycleEnvelope.Current,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRUpdateHistoryShaderParameters::CycleAccumTexture, cycleAccum.Current,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRUpdateHistoryShaderParameters::CycleTravelTexture, cycleTravel.Current,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TSRUpdateHistoryShaderParameters::HistoryOutTexture, color.Current,
                                RDG::Access::StorageWrite, 0 );
                 if ( historyIsOutput )
                     bindings.Storage( TSRUpdateHistoryShaderParameters::OutputTexture, sceneColorOutput,
                                       RDG::Access::StorageWrite, 0 );
                 if ( inputs.Probe )
                     bindings.Storage( TSRUpdateHistoryShaderParameters::ProbeOutTexture, probe,
                                       RDG::Access::StorageWrite, 0 );
             },
             dispatch( kUpdateHistory, updateDefines, history ) );

        // History > resolve grid: the separable resolve (Common/TSRResolveKernel.glslh owns the kernel and the
        // transient's format) - the rows into TSR.ResolveRows (resolve width x History height), then the columns
        // into TSR.Output.
        if ( !historyIsOutput )
        {
            const RDG::Extent3D   rowsExtent{ resolve.Width, history.Height, 1 };
            const RDG::TextureRef resolveRows = texture( rowsExtent, kColorFormat, "TSR.ResolveRows" );
            graph.AddPass(
                 "TSR.ResolveHistory", RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     pass.Bindings( TsrResolveHistoryLayout(), RDG::NoOtherRouteFill() )
                          .Storage( TSRResolveHistoryShaderParameters::TSRParamsBuffer, buffer,
                                    RDG::Access::StorageRead )
                          .Texture( TSRResolveHistoryShaderParameters::CurrentHistoryTexture, color.Current,
                                    sampled, all )
                          .Storage( TSRResolveHistoryShaderParameters::ResolveRowsTexture, resolveRows,
                                    RDG::Access::StorageWrite, 0 );
                 },
                 dispatch( kResolveHistory, "", rowsExtent ) );
            graph.AddPass(
                 "TSR.ResolveHistoryVertical", RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     pass.Bindings( TsrResolveHistoryVerticalLayout(), RDG::NoOtherRouteFill() )
                          .Storage( TSRResolveHistoryVerticalShaderParameters::TSRParamsBuffer, buffer,
                                    RDG::Access::StorageRead )
                          .Texture( TSRResolveHistoryVerticalShaderParameters::ResolveRowsTexture, resolveRows,
                                    sampled, all )
                          .Storage( TSRResolveHistoryVerticalShaderParameters::OutputTexture, sceneColorOutput,
                                    RDG::Access::StorageWrite, 0 );
                 },
                 dispatch( kResolveHistoryVertical, "", resolve ) );
        }

        // r.TSR.Resurrection: this frame becomes the oldest persistent frame (UE: a persistent rolling index).
        if ( recordThisFrame )
        {
            const auto record = [&]( const char* name, RDG::TextureRef source, RDG::TextureRef destination,
                                     int guideVariant, RDG::Extent3D extent )
            {
                graph.AddPass(
                     name, RDG::PassFlags::Compute,
                     [&]( RDG::PassBuilder& pass )
                     {
                         pass.Bindings( TsrRecordPersistentFrameLayout(), RDG::NoOtherRouteFill() )
                              .Storage( TSRResurrectionRecordShaderParameters::TSRParamsBuffer, buffer,
                                        RDG::Access::StorageRead )
                              .Texture( TSRResurrectionRecordShaderParameters::PersistentSourceTexture, source,
                                        sampled, all )
                              .Sampler( TSRResurrectionRecordShaderParameters::PointClampSampler, point )
                              .Storage( TSRResurrectionRecordShaderParameters::DestinationColorTexture,
                                        destination, RDG::Access::StorageWrite, 0 );
                     },
                     dispatch( kRecordPersistent, std::format( "TSR_RECORD_GUIDE={}", guideVariant ), extent ) );
            };
            record( "TSR.RecordPersistentFrame.Color", color.Current,
                    inputs.History[kPersistentColorIndex + recordSlot].Current, 0, history );
            record( "TSR.RecordPersistentFrame.Guide", guide.Current,
                    inputs.History[kPersistentGuideIndex + recordSlot].Current, 1, render );
            records->Frames[recordSlot] = TsrPersistentFrame{ .Recorded       = true,
                                                              .Frame          = records->AccumulatedFrames,
                                                              .ViewProjection = frame.ViewProjection,
                                                              .PreExposure    = frame.PreExposure };
            records->NextSlot           = ( recordSlot + 1 ) % kTsrPersistentFrameCount;
        }

        // THE PROBE VIEW (UE TSRVisualize.usf): TSR.Probe drawn as the chain's output, each output pixel the
        // history texel under it (nearest, so one texel's verdict is one colour, never a blend of two). The
        // history above and the persistent frames are written as in every other frame: the view shows what the
        // chain does in Lit, and leaving it resumes from the same history.
        if ( inputs.Probe )
        {
            const RDG::TextureRef probeView = texture( resolve, kColorFormat, "TSR.ProbeView" );
            graph.AddPass(
                 "TSR.ProbeView", RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     pass.Bindings( TsrProbeViewLayout(), RDG::NoOtherRouteFill() )
                          .Storage( TSRProbeViewShaderParameters::TSRParamsBuffer, buffer, RDG::Access::StorageRead )
                          .Texture( TSRProbeViewShaderParameters::ProbeTexture, probe, sampled, all )
                          .Storage( TSRProbeViewShaderParameters::OutputTexture, probeView,
                                    RDG::Access::StorageWrite, 0 );
                 },
                 dispatch( kProbeView, "", resolve ) );
            return Common::MakeSuccess(
                 TemporalUpscalerOutputs{ .SceneColor = probeView, .NewHistory = std::move( records ) } );
        }
        return Common::MakeSuccess(
             TemporalUpscalerOutputs{ .SceneColor = sceneColorOutput, .NewHistory = std::move( records ) } );
    }

    Common::ResultStr<RDG::TextureRef>
    TemporalSuperResolution::AddOpaquePasses( RDG::Builder& graph, const ViewFrame& frame,
                                              const TemporalUpscalerOpaqueInputs& inputs ) const
    {
        if ( inputs.Quality == nullptr )
            return Common::MakeFormattedError<RDG::TextureRef>(
                 "{}", "TSR: TemporalUpscalerOpaqueInputs::Quality is null (its r.TSR.* rows are read from it)" );
        const TsrQuality quality = TemporalQualityOf( m_Method, *inputs.Quality );
        if ( !TsrMeasuresFlickeringLuma( quality ) )
            return Common::MakeSuccess( RDG::TextureRef{} );
        if ( !inputs.SceneColor.IsValid() )
            return Common::MakeFormattedError<RDG::TextureRef>(
                 "{}", "TSR.MeasureFlickeringLuma: the input SceneColor is not a texture of this graph" );
        std::string error;
        if ( !PipelineFor( kMeasureFlickeringLuma, "", error ) )
            return Common::MakeFormattedError<RDG::TextureRef>( "{}", std::format( "TSR refused: {}", error ) );

        const RDG::Extent3D render{ frame.Split.Render.Width, frame.Split.Render.Height, 1 };
        // The shared TSR parameter block (TSRCommon.glslh), of which this pass reads the render extent.
        const TsrParams params =
             MakeTsrParams( frame, TsrHistoryExtent( frame.Split, quality ), quality, nullptr );
        const RDG::BufferRef buffer =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( TsrParams ) }, "TSR.MeasureFlickeringLuma.Params" );
        graph.QueueBufferUpload( buffer, std::as_bytes( std::span( &params, 1 ) ) );
        RDG::TextureDesc desc;
        desc.Size                  = render;
        desc.Format                = kDepthFormat; // one float channel
        const RDG::TextureRef luma = graph.CreateTexture( desc, "TSR.FlickeringLuma" );

        graph.AddPass(
             "TSR.MeasureFlickeringLuma", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.Bindings( TsrMeasureFlickeringLumaLayout(), RDG::NoOtherRouteFill() )
                      .Storage( TSRMeasureFlickeringLumaShaderParameters::TSRParamsBuffer, buffer,
                                RDG::Access::StorageRead )
                      .Texture( TSRMeasureFlickeringLumaShaderParameters::SceneColorTexture, inputs.SceneColor,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( TSRMeasureFlickeringLumaShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Storage( TSRMeasureFlickeringLumaShaderParameters::FlickeringLumaTexture, luma,
                                RDG::Access::StorageWrite, 0 );
             },
             [this, render]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 std::string                            pipelineError;
                 const std::shared_ptr<ComputePipeline> pipeline =
                      PipelineFor( kMeasureFlickeringLuma, "", pipelineError );
                 if ( !pipeline )
                     return Common::MakeError( pipelineError );
                 const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::GetInstance().DispatchCompute(
                      bindings, *pipeline, ( render.Width + kTsrGroupSize - 1 ) / kTsrGroupSize,
                      ( render.Height + kTsrGroupSize - 1 ) / kTsrGroupSize, 1 );
             } );
        return Common::MakeSuccess( luma );
    }

    Core::ShaderVariant TemporalSuperResolution::DefinesVariant( const std::string& defines )
    {
        Core::ShaderVariant variant{ .ShippedByCook = true };
        std::size_t         begin = 0;
        while ( begin <= defines.size() )
        {
            const std::size_t end = std::min( defines.find( ';', begin ), defines.size() );
            variant.Defines.emplace_back( defines.substr( begin, end - begin ) );
            begin = end + 1;
        }
        return variant;
    }

    std::vector<Core::CookedProgramVariant> TemporalSuperResolution::ProgramVariants()
    {
        // Every quality a level or the project can select: each row's range as its parameter spec states it (the
        // one statement the table loader and every selector check against), the project's thin-geometry detection
        // on and off, the render at and below the output (TsrSpatialAntiAliasingIterations), the history at and
        // below the output, a recording frame, the "TSR Probe" view (TSR_PROBE) off and on. The TAA preset
        // (ReadTaaQuality: TemporalAAQuality 0..2 inside the update range, every rejection row at 0) is a subset of
        // these. The two splits stand for the two classes the chain's defines tell apart; their extents are not
        // dispatched.
        namespace Scalability      = ::Common::Scalability;
        const auto& flickeringSpec = Scalability::SpecOf( Scalability::Parameter::TsrShadingRejectionFlickering );
        const auto& antiAliasingSpec  = Scalability::SpecOf( Scalability::Parameter::TsrRejectionAntiAliasing );
        const auto& updateQualitySpec = Scalability::SpecOf( Scalability::Parameter::TsrHistoryUpdateQuality );
        const ResolutionSplit native{ .Render             = { 2, 2 },
                                      .Output             = { 2, 2 },
                                      .RenderScalePercent = 100,
                                      .Mode               = Scalability::ScaleMode::Native };
        const ResolutionSplit upscale{ .Render             = { 1, 1 },
                                       .Output             = { 2, 2 },
                                       .RenderScalePercent = 50,
                                       .Mode               = Scalability::ScaleMode::Upscale };
        std::set<std::pair<std::string, std::string>> unique;
        for ( const bool thinGeometry : { false, true } )
            for ( auto flickering = flickeringSpec.Min; flickering <= flickeringSpec.Max; ++flickering )
                for ( auto antiAliasing = antiAliasingSpec.Min; antiAliasing <= antiAliasingSpec.Max;
                      ++antiAliasing )
                    for ( auto update = updateQualitySpec.Min; update <= updateQualitySpec.Max; ++update )
                        for ( const ResolutionSplit* split : { &native, &upscale } )
                            for ( const bool historyIsOutput : { false, true } )
                                for ( const bool probe : { false, true } )
                                {
                                    TsrQuality quality;
                                    quality.ThinGeometryDetection      = thinGeometry;
                                    quality.ShadingRejectionFlickering = flickering != 0;
                                    quality.RejectionAntiAliasing      = antiAliasing;
                                    quality.HistoryUpdateQuality       = update;
                                    const TsrPassDefines defines =
                                         TsrPassDefinesFor( quality, *split, historyIsOutput, probe );
                                    for ( const auto& [shader, programDefines] :
                                          TsrProgramsUsed( quality, defines, historyIsOutput, true, probe ) )
                                        if ( !programDefines.empty() )
                                            unique.emplace( shader, programDefines );
                                }
        std::vector<Core::CookedProgramVariant> variants;
        for ( const auto& [shader, defines] : unique )
            variants.push_back( { shader, DefinesVariant( defines ) } );
        return variants;
    }

    std::shared_ptr<ComputePipeline> TemporalSuperResolution::PipelineFor( const char*        shaderName,
                                                                           const std::string& defines,
                                                                           std::string&       error ) const
    {
        const std::string     key = std::format( "{}|{}", shaderName, defines );
        const std::lock_guard lock( m_PipelineMutex );
        if ( const auto found = m_Pipelines.find( key ); found != m_Pipelines.end() )
            return found->second;

        Runtime::ShaderService* service = Runtime::ResourceRegistry::GetShaderService();
        if ( !service )
        {
            error = std::format( "TSR: no shader service to compile '{}' ({})", shaderName, defines );
            return nullptr;
        }
        // "" is the default program (AcquireVariant refuses the empty variant); otherwise DefinesVariant.
        std::shared_ptr<Shader> shader;
        if ( defines.empty() )
            shader = service->GetByName( shaderName );
        else
        {
            auto acquired = service->AcquireVariant( shaderName, DefinesVariant( defines ) );
            if ( !acquired )
            {
                error = std::format( "TSR: the shader '{}' ({}) was refused: {}", shaderName, defines,
                                     acquired.GetError() );
                return nullptr;
            }
            shader = acquired.ExtractValue();
        }
        if ( !shader )
        {
            // The chain's programs live in Programs/TemporalSuperResolution; its view, TSRProbeView, in
            // Programs/Debug beside the other view modes' programs.
            error = std::format( "TSR: the shader '{}' ({}) did not compile — expected "
                                 "Editor/Resources/Shaders/Programs/{}/{}.shader",
                                 shaderName, defines,
                                 std::string_view( shaderName ) == kProbeView ? "Debug" : "TemporalSuperResolution",
                                 shaderName );
            return nullptr;
        }
        const std::string pipelineName = std::format( "{} ({})", shaderName, defines );
        const auto        built = ComputePipeline::Create( { .Shader = shader, .DebugName = pipelineName } );
        if ( !built )
        {
            error = std::format( "TSR: pipeline '{}' ({}): {}", shaderName, defines, built.GetError() );
            return nullptr;
        }
        m_Pipelines.emplace( key, built.GetValue() );
        return built.GetValue();
    }
} // namespace Desert::Graphic
