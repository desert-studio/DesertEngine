// Ported from UE 5.5 Engine/Source/Runtime/Renderer/Private/Lumen/LumenScreenProbeGather.cpp (the pass sequence:
// uniform placement, adaptive placement per level, trace, filter + irradiance, integrate, temporal) and UE 5.8
// LumenScreenProbeFiltering.cpp FilterScreenProbes (the spatial filter's passes and its disocclusion input),
// adapted as described in ScreenProbeGather.hpp.
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/GlobalIllumination/ScreenProbeGather.hpp>

#include <Engine/Core/EngineContext.hpp>
#include <Engine/Graphic/DistanceField/DistanceFieldShared.hpp>

#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/View/SceneViewState.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <Common/Core/Logger.hpp>
#include <Common/Core/Math/Rounding.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct ScreenProbeGatherShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferBTexture );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct ScreenProbeGatherPlaceShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeIndexUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbesUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeSpeedUB );
        DESERT_SHADER_PARAMETER( Texture, Velocity );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbePlacedArgsUB );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct ScreenProbeGatherTraceShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeIndexUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbesUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, PointLightsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SpotLightsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridWorldCellsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheIndirectionUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheProbesUB );
        DESERT_SHADER_PARAMETER( Texture, EnvironmentSpecularTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferATexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferEmissiveTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWordTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheIrradianceTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheRadianceAtlasTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, ScreenProbeTracedTexture );
        DESERT_SHADER_PARAMETER( Texture, HzbTexture );
        DESERT_SHADER_PARAMETER( Texture, SceneColorHistoryTexture );
        DESERT_SHADER_PARAMETER( Texture, DistanceFieldBrickAtlasTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearRepeatSampler );
        DESERT_SHADER_PARAMETER( StorageBuffer, DFAssetData );
        DESERT_SHADER_PARAMETER( StorageBuffer, DFIndirection );
        DESERT_SHADER_PARAMETER( StorageBuffer, DFObjects );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIMeshSDFObjectRowsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIMeshSDFCulledUB );
        DESERT_SHADER_PARAMETER( StorageTexture, ShortRangeAoOutTexture );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeHistoryTaps );
        DESERT_SHADER_PARAMETER( Texture, ShortRangeAoHistoryTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeTraceHitUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeSpeedUB );
        DESERT_SHADER_PARAMETER( Texture, Velocity );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeCompactAllocatorUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeCompactTexelsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOutArgsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOutAllocatorUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOutTexelsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOut2ArgsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOut2AllocatorUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOut2TexelsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOut3ArgsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOut3AllocatorUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeOut3TexelsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeNearHitUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeDisocclusionUB ); // the screen leg (FPS-SP-NEAR)
#if DESERT_DEV_INSTRUMENTS
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeMissReasonsUB );
#endif
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct ScreenProbeGatherFilterShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeIndexUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbesUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeTracedTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, ScreenProbeFilteredTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeSHUB );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeRadiance );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeBackfaceUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeTraceHitUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeMovingUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheIndirectionUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheProbesUB );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheIrradianceTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheDepthTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeDisocclusionUB ); // SP_FILTER_SPATIAL
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct ScreenProbeGatherIntegrateShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeIndexUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbesUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeSHUB );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeFilteredTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeDiffuseHistoryTexture );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeSpecularHistoryTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, ScreenProbeDiffuseOutTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, ScreenProbeSpecularOutTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeBackfaceUB );
        DESERT_SHADER_PARAMETER( StorageTexture, ScreenProbeBackfaceOutTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeMovingUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheIndirectionUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheProbesUB );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheIrradianceTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, ShortRangeAoTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferBTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeIntegrateArgsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeIntegrateTilesUB );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWord ); // the uncovered pixels' backface foliage test
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeUncoveredMaskUB ); // the uncovered pass's pixels
        // SP_INTEGRATE_TEMPORAL: the uncovered pass's outputs read back, the history taps, the view's previous set
        // and the new one.
        DESERT_SHADER_PARAMETER( Texture, DiffuseIndirect );
        DESERT_SHADER_PARAMETER( Texture, RoughSpecularIndirect );
        DESERT_SHADER_PARAMETER( Texture, BackfaceDiffuseIndirect );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeHistoryTaps );
        DESERT_SHADER_PARAMETER( Texture, DiffuseIndirectHistory );
        DESERT_SHADER_PARAMETER( Texture, RoughSpecularIndirectHistory );
        DESERT_SHADER_PARAMETER( Texture, BackfaceDiffuseIndirectHistory );
        DESERT_SHADER_PARAMETER( Texture, HistoryGuide );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryDiffuseIndirect );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryRoughSpecularIndirect );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryBackfaceDiffuseIndirect );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryGuide );
        // THE REST CYCLE (SceneViewState ScreenProbeGatherHistory Cycle*): the view's previous cycle textures, read
        // with the history (Temporal.z > 0 only), and this frame's, written by every temporal permutation (the
        // no-history ones a broken cycle).
        DESERT_SHADER_PARAMETER( Texture, CycleDiffuseHistory );
        DESERT_SHADER_PARAMETER( Texture, CycleSpecularHistory );
        DESERT_SHADER_PARAMETER( Texture, CycleBackfaceHistory );
        DESERT_SHADER_PARAMETER( Texture, CycleOpenHistory );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleDiffuse );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleSpecular );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleBackface );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleOpen );
    };
    struct ScreenProbeGatherDisocclusionShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( Texture, Velocity );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWord );
        DESERT_SHADER_PARAMETER( Texture, DiffuseIndirectHistory );
        DESERT_SHADER_PARAMETER( Texture, HistoryGuide );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeDisocclusionUB );
        DESERT_SHADER_PARAMETER( StorageTexture, ScreenProbeHistoryTaps );
    };
    struct ScreenProbeGatherSpatialFilterShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeIndexUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbesUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeDisocclusionUB );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeRadiance );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, FilteredScreenProbeRadiance );
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeTraceHitUB ); // SP_SPATIAL_FILTER_FILLS_SKIPPED
    };
    // The ReSTIR final gather's temporal filter (ScreenProbeTemporal.shader; the probes' is fused into their
    // integrates).
    struct ScreenProbeGatherTemporalShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, ScreenProbeParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( Texture, ScreenProbeHistoryTaps );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWord );
        DESERT_SHADER_PARAMETER( Texture, DiffuseIndirect );
        DESERT_SHADER_PARAMETER( Texture, RoughSpecularIndirect );
        DESERT_SHADER_PARAMETER( Texture, BackfaceDiffuseIndirect );
        DESERT_SHADER_PARAMETER( Texture, DiffuseIndirectHistory );
        DESERT_SHADER_PARAMETER( Texture, RoughSpecularIndirectHistory );
        DESERT_SHADER_PARAMETER( Texture, BackfaceDiffuseIndirectHistory );
        DESERT_SHADER_PARAMETER( Texture, HistoryGuide );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryDiffuseIndirect );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryRoughSpecularIndirect );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryBackfaceDiffuseIndirect );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryGuide );
        // THE REST CYCLE (SceneViewState ScreenProbeGatherHistory Cycle*): the view's previous cycle textures, read
        // with the history (Temporal.z > 0 only), and this frame's, written by every temporal permutation (the
        // no-history ones a broken cycle).
        DESERT_SHADER_PARAMETER( Texture, CycleDiffuseHistory );
        DESERT_SHADER_PARAMETER( Texture, CycleSpecularHistory );
        DESERT_SHADER_PARAMETER( Texture, CycleBackfaceHistory );
        DESERT_SHADER_PARAMETER( Texture, CycleOpenHistory );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleDiffuse );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleSpecular );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleBackface );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleOpen );
    };

} // namespace

namespace Desert::Graphic::GlobalIllumination
{
    namespace
    {
        using Common::Math::DivideRoundUp;

        // One shader name a ScreenProbeGather::Program, in its order: Place, ShortRangeAO and its no-history
        // permutation, the four screen-leg permutations, the seven world legs, Disocclusion, the two spatial
        // filters, the two filters, the eight integrates (classify, simple diffuse, full, uncovered, the two
        // temporal ones, their two no-history ones), the same seven with the short-range AO, the ReSTIR gather's
        // temporal filter and its no-history permutation. Its size is checked against the Program enum where
        // the enum is visible (ScreenProbeGather::Initialize).
        constexpr std::array<std::string_view, 36> kScreenProbeShaderNames{
             "ScreenProbePlace",         "ScreenProbeShortRangeAO",  "ScreenProbeShortRangeAO",
             "ScreenProbeTraceScreen",   "ScreenProbeTraceScreen",   "ScreenProbeTraceScreen",
             "ScreenProbeTraceScreen",   "ScreenProbeTrace",         "ScreenProbeTrace",
             "ScreenProbeTrace",         "ScreenProbeTrace",         "ScreenProbeTrace",
             "ScreenProbeTrace",         "ScreenProbeTrace",         "ScreenProbeDisocclusion",
             "ScreenProbeSpatialFilter", "ScreenProbeSpatialFilter", "ScreenProbeFilter",
             "ScreenProbeFilter",        "ScreenProbeIntegrate",     "ScreenProbeIntegrate",
             "ScreenProbeIntegrate",     "ScreenProbeIntegrate",     "ScreenProbeIntegrate",
             "ScreenProbeIntegrate",     "ScreenProbeIntegrate",     "ScreenProbeIntegrate",
             "ScreenProbeIntegrate",     "ScreenProbeIntegrate",     "ScreenProbeIntegrate",
             "ScreenProbeIntegrate",     "ScreenProbeIntegrate",     "ScreenProbeIntegrate",
             "ScreenProbeIntegrate",     "ScreenProbeTemporal",      "ScreenProbeTemporal" };
        static_assert( kScreenProbeShaderNames.size() == 36u, "one shader name a ScreenProbeGather::Program" );

        // The permutation define of a layout program that shares its shader with another (empty: none); the
        // short-range AO of a frame without the view's AO history (ScreenProbeShortRangeAO.shader), the screen
        // leg of the sparse stable probes (ScreenProbeTraceScreen.shader, the one that reads the disocclusion), the spatial filter's first pass rebuilding the sparse stable probes' skipped texels
        // (ScreenProbeSpatialFilter.shader), the filter with the spatial filter's last pass
        // (ScreenProbeFilter.shader), the integrate's tile
        // classification, its simple-diffuse, uncovered and temporal permutations and the temporal ones of a frame
        // without the view's history (ScreenProbeIntegrate.shader), the ReSTIR gather's temporal filter of a frame
        // without the view's history (ScreenProbeTemporal.shader).
        constexpr std::array<std::string_view, kScreenProbeShaderNames.size()> kScreenProbeProgramDefines{
             "",
             "",
             "SP_SR_AO_NO_HISTORY",
             "",
             "SP_TRACE_SCREEN_SPARSE_STABLE",
             "SP_TRACE_SCREEN_MARCH",
             "SP_TRACE_SCREEN_MARCH SP_TRACE_SCREEN_SPARSE_STABLE",
             "",
             "",
             "",
             "",
             "",
             "",
             "",
             "",
             "",
             "SP_SPATIAL_FILTER_FILLS_SKIPPED",
             "",
             "SP_FILTER_SPATIAL",
             "SP_INTEGRATE_CLASSIFY",
             "SP_INTEGRATE_SIMPLE_DIFFUSE",
             "",
             "SP_INTEGRATE_UNCOVERED",
             "SP_INTEGRATE_SIMPLE_DIFFUSE_TEMPORAL",
             "SP_INTEGRATE_TEMPORAL",
             "SP_INTEGRATE_SIMPLE_DIFFUSE_TEMPORAL SP_INTEGRATE_NO_HISTORY",
             "SP_INTEGRATE_TEMPORAL SP_INTEGRATE_NO_HISTORY",
             "SP_INTEGRATE_SIMPLE_DIFFUSE SP_SHORT_RANGE_AO",
             "SP_SHORT_RANGE_AO",
             "SP_INTEGRATE_UNCOVERED SP_SHORT_RANGE_AO",
             "SP_INTEGRATE_SIMPLE_DIFFUSE_TEMPORAL SP_SHORT_RANGE_AO",
             "SP_INTEGRATE_TEMPORAL SP_SHORT_RANGE_AO",
             "SP_INTEGRATE_SIMPLE_DIFFUSE_TEMPORAL SP_INTEGRATE_NO_HISTORY SP_SHORT_RANGE_AO",
             "SP_INTEGRATE_TEMPORAL SP_INTEGRATE_NO_HISTORY SP_SHORT_RANGE_AO",
             "",
             "SP_TEMPORAL_NO_HISTORY" };

        // ScreenProbeIntegrateArgsUB: the simple-diffuse tiles' dispatch, then the full tiles' (x, y = a 2D grid
        // of SP_INTEGRATE_GROUPS_X groups a row, z = 1, w = the list's count), counted by the classification.
        // Static storage: QueueStaticBufferUpload copies nothing.
        constexpr std::array<uint32_t, 8> kIntegrateArgsReset{ 0u, 0u, 1u, 0u, 0u, 0u, 1u, 0u };
        constexpr uint64_t                kIntegrateFullArgsOffset = 4u * sizeof( uint32_t );

        // UE r.Lumen.ScreenProbeGather.SpatialFilterNumPasses.
        constexpr uint32_t kSpatialFilterPasses = 3;

        // The defines of the world legs' three permutations of ScreenProbeTrace (besides TracerVariant's).
        constexpr std::string_view kTraceNearFieldDefine = "SP_TRACE_NEAR_FIELD";
        constexpr std::string_view kTraceFarFieldDefine  = "SP_TRACE_FAR_FIELD";
        constexpr std::string_view kTraceCacheMissDefine = "SP_TRACE_CACHE_MISS";
        constexpr std::string_view kTraceHitLightingDefine = "SP_TRACE_HIT_LIGHTING";
        constexpr std::string_view kTraceCacheReadDefine   = "SP_TRACE_CACHE_READ";
        constexpr std::string_view kTraceNearHitLightingDefine = "SP_TRACE_NEAR_HIT_LIGHTING";
        constexpr std::string_view kTraceNearHitInPlaceDefine  = "SP_TRACE_NEAR_HIT_IN_PLACE";

        // Whether a tracer has the leg at all: the two hit lightings are the software tracer's deferred passes (its
        // far field defers global-field hits, its near field every mesh SDF hit - FPS-NEAR-FIELD); the hardware
        // legs light their triangle hits in place, so either leg would be an empty dispatch over an empty list.
        [[nodiscard]] constexpr bool TraceLegExists( const Tracer tracer, const std::string_view leg )
        {
            if ( leg == kTraceHitLightingDefine || leg == kTraceNearHitLightingDefine ||
                 leg == kTraceNearHitInPlaceDefine )
                return tracer == Tracer::SoftwareDistanceField;
            return true;
        }

        // Whether the leg lights a hit (ScreenProbeTrace.shader SP_TRACE_LIGHTS_HITS - the same rule): only such a
        // leg declares PointClampSampler, the G-buffer textures and (GIHitLighting.glslh) the surface-cache reads,
        // so the pass binds them exactly then (UE: a pass binds the parameters its permutation declares).
        [[nodiscard]] constexpr bool TraceLegLightsHits( const Tracer tracer, const std::string_view leg )
        {
            if ( leg == kTraceCacheMissDefine )
                return true;
            // FPS-SP-HITLIGHT: the near hit lighting reads the cards alone (TraceLegReadsCards); the near hits no card
            // holds are lit in place by their own leg.
            if ( leg == kTraceHitLightingDefine || leg == kTraceNearHitInPlaceDefine )
                return tracer == Tracer::SoftwareDistanceField;
            if ( leg == kTraceNearFieldDefine ) // the software near field defers its hits (SP_TRACE_NEAR_HIT_LIGHTING)
                return tracer != Tracer::SoftwareDistanceField;
            if ( leg == kTraceFarFieldDefine )
                return tracer != Tracer::SoftwareDistanceField;
            return false; // SP_TRACE_CACHE_READ: the radiance cache only
        }

        // Whether the leg reads the radiance cache's probes (ScreenProbeTrace.shader SP_TRACE_READS_CACHE - the
        // same rule): the cache read, and every leg that lights a hit (the hit's bounce). Only such a leg declares
        // the cache's Indirection, Probes and three atlases, so the pass declares them exactly then, and the
        // graph's edge from the cache's writers lands on the first leg that reads them (FPS-QUEUE-WAIT: the
        // software near field's march and far field depend on the cache's clipmaps alone, an upload, and run
        // beside the cache).
        [[nodiscard]] constexpr bool TraceLegReadsCache( const Tracer tracer, const std::string_view leg )
        {
            return leg == kTraceCacheReadDefine || TraceLegLightsHits( tracer, leg );
        }
        // FPS-SP-HITLIGHT (UE ConeTraceMeshSDFsAndInterpolateFromCards: a mesh SDF hit read from the surface cache):
        // whether the leg reads the cards (ScreenProbeTrace.shader SP_TRACE_READS_CARDS, or a leg that lights a hit)
        // - the surface cache's reads and PointClampSampler. The near hit lighting reads only them: no G-buffer, no
        // voxel lighting, no radiance cache, so the graph joins the cache's writers after it and it runs beside the
        // cache's filter.
        [[nodiscard]] constexpr bool TraceLegReadsCards( const Tracer tracer, const std::string_view leg )
        {
            if ( leg == kTraceNearHitLightingDefine )
                return tracer == Tracer::SoftwareDistanceField;
            return TraceLegLightsHits( tracer, leg );
        }
        static_assert( !TraceLegReadsCache( Tracer::SoftwareDistanceField, kTraceNearFieldDefine ) &&
                            !TraceLegReadsCache( Tracer::SoftwareDistanceField, kTraceFarFieldDefine ) &&
                            TraceLegReadsCache( Tracer::SoftwareDistanceField, kTraceCacheReadDefine ) &&
                            !TraceLegReadsCache( Tracer::SoftwareDistanceField, kTraceNearHitLightingDefine ) &&
                            TraceLegReadsCache( Tracer::SoftwareDistanceField, kTraceNearHitInPlaceDefine ),
                       "the legs the cache's writers join at (ScreenProbeTrace.shader SP_TRACE_READS_CACHE)" );
        // Whether the leg samples through LinearClampSampler (ScreenProbeTrace.shader: declared on every leg but
        // the near hit lighting - the same rule): the sky on a miss and the radiance cache's atlases. The near hit
        // lighting reads the cards alone, through PointClampSampler, so it declares no linear sampler and the pass
        // binds none there (UE: a pass binds the parameters its permutation declares).
        [[nodiscard]] constexpr bool TraceLegSamplesLinear( const std::string_view leg )
        {
            return leg != kTraceNearHitLightingDefine;
        }
        static_assert( TraceLegReadsCards( Tracer::SoftwareDistanceField, kTraceNearHitLightingDefine ) &&
                            !TraceLegLightsHits( Tracer::SoftwareDistanceField, kTraceNearHitLightingDefine ),
                       "the near hit lighting reads the cards alone (ScreenProbeTrace.shader SP_TRACE_READS_CARDS)" );

        // A trace leg's list (THE LEGS' LISTS, Common/ScreenProbeTracing.glslh): its dispatch x = groups, y = z =
        // 1 (a dispatch's three counts; w unused), counted up by the pass that lists the rays; the allocator: 0.
        constexpr std::array<uint32_t, 4> kCompactArgsReset{ 0u, 1u, 1u, 0u };
        constexpr uint32_t                kCompactAllocatorReset = 0u;

        // The near field's end along a ray (ScreenProbeTraceScreen's NearFieldEnd: the screen lists a ray past it
        // for the far field): the software tracer's mesh SDFs trace up to DF_MESH_SDF_TRACE_DISTANCE
        // (GITraceNearField); a ray the screen took past it has nothing left there.
        [[nodiscard]] float NearFieldEnd( const Tracer tracer )
        {
            return tracer == Tracer::SoftwareDistanceField ? DistanceField::DFShared::DF_MESH_SDF_TRACE_DISTANCE
                                                           : std::numeric_limits<float>::max();
        }


        constexpr std::array<std::string_view, ScreenProbeLayout::kMaxLevels> kPlaceNames{
             "ScreenProbes: Place Uniform", "ScreenProbes: Place Adaptive 1", "ScreenProbes: Place Adaptive 2",
             "ScreenProbes: Place Adaptive 3", "ScreenProbes: Place Adaptive 4" };

        std::shared_ptr<Image2D>
        CreateTarget( const std::string_view tag, const uint32_t width, const uint32_t height,
                      const Core::Formats::ImageFormat format = Core::Formats::ImageFormat::RGBA16F )
        {
            const Core::Formats::Image2DSpecification spec{
                 .Tag        = std::string( tag ),
                 .Width      = width,
                 .Height     = height,
                 .Format     = format,
                 .Mips       = 1,
                 .Samples    = 1,
                 .Data       = Core::Formats::EmptyPixelData{},
                 .Usage      = Core::Formats::Image2DUsage::Image2D,
                 .Properties = Core::Formats::Storage | Core::Formats::Sample,
                 .InitialContent = Core::Formats::ImageInitialContent::Zero,
            };
            return Image2D::Create( spec );
        }
    } // namespace

    ScreenProbeGather::ScreenProbeGather()  = default;
    ScreenProbeGather::~ScreenProbeGather() = default;

    std::string_view ScreenProbeGather::TraceLegDefine( const Program program )
    {
        switch ( program )
        {
            case TraceNearField:
                return kTraceNearFieldDefine;
            case TraceFarField:
                return kTraceFarFieldDefine;
            case TraceCacheMiss:
                return kTraceCacheMissDefine;
            case TraceHitLighting:
                return kTraceHitLightingDefine;
            case TraceCacheRead:
                return kTraceCacheReadDefine;
            case TraceNearHitLighting:
                return kTraceNearHitLightingDefine;
            case TraceNearHitInPlace:
                return kTraceNearHitInPlaceDefine;
            default:
                return {}; // not a trace leg: no SP_TRACE_* permutation
        }
    }

    namespace
    {
        // The layout permutation every screen-probe program is compiled under (Common/ScreenProbes.glslh
        // SP_DOWNSAMPLE_LOG2 / SP_TRACED_TEXELS): its groupshared arrays and per-probe workgroups are SP_RES² wide.
        std::vector<std::string> ScreenProbeLayoutDefines( const uint32_t downsample, const uint32_t tracedTexels )
        {
            return { std::format( "SP_DOWNSAMPLE_LOG2={}", std::countr_zero( downsample ) ),
                     std::format( "SP_TRACED_TEXELS={}", tracedTexels ) };
        }

        // A layout program's permutation: the layout's defines, then its own (kScreenProbeProgramDefines); cooked
        // (ProgramVariants).
        Core::ShaderVariant LayoutVariant( const uint32_t downsample, const uint32_t tracedTexels,
                                           const std::string_view permutation )
        {
            Core::ShaderVariant variant{ .Defines       = ScreenProbeLayoutDefines( downsample, tracedTexels ),
                                         .ShippedByCook = true };
            // A permutation of several defines lists them space-separated.
            for ( std::string_view rest = permutation; !rest.empty(); )
            {
                const size_t space = rest.find( ' ' );
                if ( const std::string_view define = rest.substr( 0, space ); !define.empty() )
                    variant.Defines.emplace_back( define );
                rest = space == std::string_view::npos ? std::string_view{} : rest.substr( space + 1u );
            }
            return variant;
        }

        // Trace's permutation: TracerVariant's defines, the leg, then the layout's; cooked (ProgramVariants).
        Core::ShaderVariant TraceVariant( const Pipeline& pipeline, const std::string_view leg,
                                          const uint32_t downsample, const uint32_t tracedTexels )
        {
            Core::ShaderVariant variant = TracerVariant( pipeline );
            variant.Defines.emplace_back( leg );
            for ( std::string& define : ScreenProbeLayoutDefines( downsample, tracedTexels ) )
                variant.Defines.push_back( std::move( define ) );
            variant.ShippedByCook = true;
            return variant;
        }

#if DESERT_DEV_INSTRUMENTS
        // PROBE-TURN-1: the cache-read leg - the one that decides a cache miss (GPU-FARFIELD-6; the far field's
        // before) - counts every radiance cache read by why it answered or not, the near-field (FPS-SP-SKY),
        // far-field and hit-lighting legs their ray classes (ScreenProbeTrace.shader SP_TRACE_MISS_REASONS,
        // ScreenProbes.MissReasons). Dev builds compile them in that permutation; the cook ships both.
        constexpr std::string_view kTraceMissReasonsDefine = "SP_TRACE_MISS_REASONS";

        // The legs that count (the permutation above and the pass's ScreenProbes.MissReasons binding: one rule).
        [[nodiscard]] constexpr bool TraceLegCountsRays( const std::string_view leg )
        {
            return leg == kTraceNearFieldDefine || leg == kTraceFarFieldDefine || leg == kTraceHitLightingDefine ||
                   leg == kTraceCacheReadDefine;
        }

        Core::ShaderVariant CountedTraceVariant( const Pipeline& pipeline, const std::string_view leg,
                                                 const uint32_t downsample, const uint32_t tracedTexels )
        {
            Core::ShaderVariant variant = TraceVariant( pipeline, leg, downsample, tracedTexels );
            if ( TraceLegCountsRays( leg ) )
                variant.Defines.emplace_back( kTraceMissReasonsDefine );
            return variant;
        }

        // ScreenProbes.MissReasons, zeroed per frame: one word per RADIANCE_CACHE_READ_* (Common/RadianceCache.glslh).
        constexpr std::array<uint32_t, ScreenProbeMissReasons::kWords> kMissReasonsReset{};
#endif
    } // namespace

    Common::BoolResultStr ScreenProbeGather::Initialize()
    {
        const ScreenProbeLayout defaults;
        return EnsureLayoutPrograms( defaults.Downsample, defaults.TracedTexels );
    }

    Common::BoolResultStr ScreenProbeGather::EnsureLayoutPrograms( const uint32_t downsample,
                                                                   const uint32_t tracedTexels )
    {
        static_assert( kScreenProbeShaderNames.size() == ProgramCount );
        if ( downsample == m_ProgramDownsample && tracedTexels == m_ProgramTracedTexels )
            return BOOLSUCCESS;
        if ( !ScreenProbeLayoutSupported( downsample, tracedTexels ) )
            return RefuseLayout( downsample, tracedTexels, {}, {}, false,
                                 std::format( "screen probes: the layout {} px / {} texels is not one the shaders "
                                              "compile (8, 16, 32 or 64 px a probe; 4..16 traced texels a side)",
                                              downsample, tracedTexels ) );
        const auto shaders = Runtime::ResourceRegistry::GetShaderService();
        for ( uint32_t program = 0; program < ProgramCount; ++program )
        {
            if ( std::ranges::find( kTracePrograms, static_cast<Program>( program ) ) != kTracePrograms.end() )
                continue; // tracer permutations, EnsureTraceProgram
            const std::string         name( kScreenProbeShaderNames[program] );
            const std::string_view    permutation = kScreenProbeProgramDefines[program];
            const Core::ShaderVariant variant     = LayoutVariant( downsample, tracedTexels, permutation );
            auto                      acquired    = shaders->AcquireVariant( name, variant );
            if ( !acquired )
                return RefuseLayout( downsample, tracedTexels, name, permutation, true,
                                     std::format( "screen probes: shader {} {}({} px, {} texels) was refused: {}",
                                                  name, permutation, downsample, tracedTexels,
                                                  acquired.GetError() ) );
            auto shader   = acquired.ExtractValue();
            auto pipeline = ComputePipeline::Create( { .Shader = shader, .DebugName = name } );
            if ( !pipeline )
                return RefuseLayout( downsample, tracedTexels, name, permutation, false,
                                     std::format( "screen probes: {}: {}", name, pipeline.GetError() ) );
            m_Shaders[program]   = std::move( shader );
            m_Pipelines[program] = pipeline.GetValue();
        }
        m_ProgramDownsample   = downsample;
        m_ProgramTracedTexels = tracedTexels;
        m_LayoutRefusal.reset(); // a later refusal is a new one, and is reported
        return BOOLSUCCESS;
    }

    Common::BoolResultStr ScreenProbeGather::RefuseLayout( const uint32_t downsample, const uint32_t tracedTexels,
                                                           std::string program, const std::string_view permutation,
                                                           const bool service, std::string error )
    {
        // The same refusal asked again keeps its Reported; a different layout or program is a new one.
        if ( !m_LayoutRefusal || m_LayoutRefusal->Downsample != downsample ||
             m_LayoutRefusal->TracedTexels != tracedTexels || m_LayoutRefusal->Program != program ||
             m_LayoutRefusal->Permutation != permutation || m_LayoutRefusal->Service != service )
            m_LayoutRefusal = LayoutRefusal{ .Downsample   = downsample,
                                             .TracedTexels = tracedTexels,
                                             .Program      = std::move( program ),
                                             .Permutation  = permutation,
                                             .Service      = service };
        return Common::MakeError<bool>( std::move( error ) );
    }

    bool ScreenProbeGather::ClaimLayoutRefusalReport()
    {
        // Asked with no standing refusal it answers true, as ShaderService::ClaimRefusalReport does: whoever asks
        // holds a refusal, and suppressing one nobody recorded would be a silent failure.
        if ( !m_LayoutRefusal )
            return true;
        if ( m_LayoutRefusal->Service )
            return Runtime::ResourceRegistry::GetShaderService()->ClaimRefusalReport(
                 m_LayoutRefusal->Program,
                 LayoutVariant( m_LayoutRefusal->Downsample, m_LayoutRefusal->TracedTexels,
                                m_LayoutRefusal->Permutation ) );
        return !std::exchange( m_LayoutRefusal->Reported, true );
    }

#if DESERT_DEV_INSTRUMENTS
    void ScreenProbeMissCounts::AddFrame( RDG::Builder& graph, const uint64_t frameIndex,
                                          const RDG::BufferRef counts )
    {
        const uint32_t slots = std::max( 1u, EngineContext::GetInstance().GetMaxFramesInFlight() );
        if ( m_Slots.size() != slots )
        {
            m_Slots.clear();
            m_Slots.resize( slots );
        }
        RDG::ExternalBuffer& slot = m_Slots[static_cast<std::size_t>( frameIndex % slots )];
        // The words this slot was handed slots-in-flight frames ago: its fence has passed.
        if ( slot.Physical )
        {
            const std::span<const std::byte> bytes = slot.Physical->ReadForHost();
            if ( bytes.size() >= sizeof( m_Last.Rays ) )
            {
                std::memcpy( m_Last.Rays.data(), bytes.data(), sizeof( m_Last.Rays ) );
                m_Last.Valid = true;
            }
        }
        slot = RDG::ExternalBuffer{};
        graph.Extract( counts, slot, RDG::Access::HostRead );
    }

    void ScreenProbeCensusCounts::AddFrame( RDG::Builder& graph, const uint64_t frameIndex, const Frame& frame,
                                            const RDG::BufferRef placedArgs, const RDG::BufferRef integrateArgs )
    {
        const uint32_t slots = std::max( 1u, EngineContext::GetInstance().GetMaxFramesInFlight() );
        if ( m_Slots.size() != slots )
        {
            m_Slots.clear();
            m_Slots.resize( slots );
        }
        Slot& slot = m_Slots[static_cast<std::size_t>( frameIndex % slots )];
        // The words this slot was handed slots-in-flight frames ago: its fence has passed.
        if ( slot.PlacedArgs.Physical && slot.IntegrateArgs.Physical )
        {
            std::array<uint32_t, 4>          placed{};
            std::array<uint32_t, 8>          integrate{};
            const std::span<const std::byte> placedBytes    = slot.PlacedArgs.Physical->ReadForHost();
            const std::span<const std::byte> integrateBytes = slot.IntegrateArgs.Physical->ReadForHost();
            if ( placedBytes.size() >= sizeof( placed ) && integrateBytes.size() >= sizeof( integrate ) )
            {
                std::memcpy( placed.data(), placedBytes.data(), sizeof( placed ) );
                std::memcpy( integrate.data(), integrateBytes.data(), sizeof( integrate ) );
                m_Last.UniformProbes  = slot.Host.UniformProbes;
                m_Last.AdaptiveBudget = slot.Host.AdaptiveBudget;
                m_Last.Tiles          = slot.Host.Tiles;
                m_Last.AdaptiveWanted = placed[3];
                m_Last.AdaptivePlaced =
                     placed[0] > slot.Host.UniformProbes ? placed[0] - slot.Host.UniformProbes : 0u;
                m_Last.SimpleTiles    = integrate[3];
                m_Last.FullTiles      = integrate[7];
                m_Last.Valid          = true;
            }
        }
        slot = Slot{ .Host = frame };
        graph.Extract( placedArgs, slot.PlacedArgs, RDG::Access::HostRead );
        graph.Extract( integrateArgs, slot.IntegrateArgs, RDG::Access::HostRead );
    }
#endif

    Common::BoolResultStr ScreenProbeGather::EnsureTraceProgram( const Pipeline& pipeline )
    {
        bool current = pipeline == m_TraceProgramFor && m_TraceProgramDownsample == m_ProgramDownsample &&
                       m_TraceProgramTracedTexels == m_ProgramTracedTexels;
        for ( const Program program : kTracePrograms )
            if ( TraceLegExists( pipeline.Tracer, TraceLegDefine( program ) ) && !m_Pipelines[program] )
                current = false;
        if ( current )
            return BOOLSUCCESS;
        for ( const Program program : kTracePrograms )
        {
            const std::string_view leg = TraceLegDefine( program );
            if ( !TraceLegExists( pipeline.Tracer, leg ) )
            {
                // the tracer has no such leg: no program, nothing dispatched (Execute)
                m_Shaders[program].reset();
                m_Pipelines[program].reset();
                continue;
            }
            const std::string name( kScreenProbeShaderNames[program] );
#if DESERT_DEV_INSTRUMENTS
            const Core::ShaderVariant variant =
                 CountedTraceVariant( pipeline, leg, m_ProgramDownsample, m_ProgramTracedTexels );
#else
            const Core::ShaderVariant variant = TraceVariant( pipeline, leg, m_ProgramDownsample, m_ProgramTracedTexels );
#endif
            auto acquired = Runtime::ResourceRegistry::GetShaderService()->AcquireVariant( name, variant );
            if ( !acquired )
                return Common::MakeFormattedError<bool>( "screen probes: shader {} ({}, {}, {}) was refused: {}",
                                                         name, TracerDefine( pipeline.Tracer ),
                                                         HitLightingDefine( pipeline.Hits ), leg,
                                                         acquired.GetError() );
            auto shader  = acquired.ExtractValue();
            auto compute = ComputePipeline::Create(
                 { .Shader    = shader,
                   .DebugName = std::format( "{} ({}, {})", name, TracerDefine( pipeline.Tracer ), leg ) } );
            if ( !compute )
                return Common::MakeFormattedError<bool>( "screen probes: {} ({}): {}", name, leg,
                                                         compute.GetError() );
            m_Shaders[program]   = std::move( shader );
            m_Pipelines[program] = compute.GetValue();
        }
        m_TraceProgramFor          = pipeline;
        m_TraceProgramDownsample   = m_ProgramDownsample;
        m_TraceProgramTracedTexels = m_ProgramTracedTexels;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr ScreenProbeGather::EnsureReSTIRPrograms( const Pipeline& pipeline )
    {
        return m_ReSTIR.EnsurePrograms( pipeline );
    }

    std::vector<Core::CookedProgramVariant> ScreenProbeGather::ProgramVariants( const uint32_t downsample,
                                                                              const uint32_t tracedTexels )
    {
        std::vector<Core::CookedProgramVariant> variants;
        for ( uint32_t program = 0; program < ProgramCount; ++program )
            if ( std::ranges::find( kTracePrograms, static_cast<Program>( program ) ) == kTracePrograms.end() )
                variants.push_back(
                     { std::string( kScreenProbeShaderNames[program] ),
                       LayoutVariant( downsample, tracedTexels, kScreenProbeProgramDefines[program] ) } );
        for ( const Pipeline& tracer : kTracerPermutations )
            for ( const Program program : kTracePrograms )
            {
                const std::string_view leg = TraceLegDefine( program );
                if ( !TraceLegExists( tracer.Tracer, leg ) )
                    continue; // the leg EnsureTraceProgram never acquires for this tracer
                variants.push_back( { std::string( kScreenProbeShaderNames[program] ),
                                      TraceVariant( tracer, leg, downsample, tracedTexels ) } );
#if DESERT_DEV_INSTRUMENTS
                if ( leg == kTraceFarFieldDefine || leg == kTraceHitLightingDefine ||
                     leg == kTraceCacheReadDefine )
                    variants.push_back( { std::string( kScreenProbeShaderNames[program] ),
                                          CountedTraceVariant( tracer, leg, downsample, tracedTexels ) } );
#endif
            }
        // The ReSTIR final gather's programs are layout-independent: the cook lists them once
        // (ReSTIRGather::ProgramVariants), not under every layout this list is asked for.
        return variants;
    }

    Common::BoolResultStr ScreenProbeGather::EnsureImages( const glm::uvec2         extent,
                                                           const ScreenProbeLayout& layout )
    {
        if ( m_Traced && extent == m_Extent && layout.AtlasRows == m_AtlasRows &&
             layout.AtlasProbesRow == m_AtlasProbesRow && layout.TracedTexels == m_ImageTracedTexels )
            return BOOLSUCCESS;
        const uint32_t row = layout.AtlasProbesRow;
        const uint32_t res = layout.TracedTexels;
        m_Traced               = CreateTarget( "ScreenProbes.Traced", row * res, layout.AtlasRows * res );
        m_Filtered = CreateTarget( "ScreenProbes.Filtered", row * ( res + 2u ), layout.AtlasRows * ( res + 2u ) );
        if ( !m_Traced || !m_Filtered )
            return Common::MakeError<bool>( "screen probes: an image could not be created" );
        m_Extent    = extent;
        m_AtlasRows         = layout.AtlasRows;
        m_AtlasProbesRow    = layout.AtlasProbesRow;
        m_ImageTracedTexels = layout.TracedTexels;
        return BOOLSUCCESS;
    }

    Common::ResultStr<ScreenProbeGatherFrame>
    ScreenProbeGather::AddPasses( RDG::Builder& graph, const WorldRadianceCache::ImportImage& import,
                                  const ScreenProbeGatherInputs& inputs, ScreenProbeGatherHistory& history )
    {
        // ASYNC COMPUTE (UE Lumen screen probes on the async pipe, ERDGPassFlags::AsyncCompute): every node below
        // is a compute dispatch whose every input and output is a graph resource (G-buffer, HZB, velocity, the
        // radiance cache, the tracer's field / TLAS, the surface cache), so the graph forks at the last graphics
        // writer of what the run reads (the G-buffer, HZB) and joins at the first graphics reader of its lighting
        // (Deferred: Composite). Five nodes are the graphics queue's: the short-range AO (below, FPS-ASYNC-JOIN)
        // and the placement and the screen leg (below, FPS-ASYNC-JOIN2), the disocclusion and the integrate classification (below, FPS-COMPOSITE-WAIT) - the passes the radiance cache
        // does not gate, run beside the cache instead of queued behind it.
        const RDG::PassFlags kAsyncPass    = RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute;
        const RDG::PassFlags kGraphicsPass = RDG::PassFlags::Compute;
        if ( inputs.Extent.x == 0 || inputs.Extent.y == 0 || inputs.Extent.x >= 4096 || inputs.Extent.y >= 4096 )
            return Common::MakeFormattedError<ScreenProbeGatherFrame>(
                 "screen probes: the G-buffer extent {}x{} is outside 1..4095 (a probe packs its pixel in 24 "
                 "bits)",
                 inputs.Extent.x, inputs.Extent.y );
        if ( !inputs.GIFrame.IsValid() || !inputs.RadianceCache.Radiance.IsValid() )
            return Common::MakeError<ScreenProbeGatherFrame>(
                 "screen probes: the GI frame record or the radiance cache of this frame is missing" );
        if ( const std::string_view missing = TracerFrameMissing( inputs.Tracer ); !missing.empty() )
            return Common::MakeFormattedError<ScreenProbeGatherFrame>( "screen probes: {}", missing );
        // A hit reads the cards first (GIHitRadiance) unless the hardware tracer lights every hit in place.
        const bool readsCards = inputs.Tracer.Pipeline.Hits == HitLighting::SurfaceCache;
        if ( const std::string_view missing = SurfaceCacheFrameMissing( inputs.SurfaceCache );
             readsCards && !missing.empty() )
            return Common::MakeFormattedError<ScreenProbeGatherFrame>( "screen probes: {}", missing );
        // FPS-GI-VOXEL-LIGHT-2: a software hit that reads the cards shadows its directional lights from the voxel
        // lighting (GIHitLighting.glslh GI_HIT_VOXEL_LIGHTING).
        const bool softwareTracer = inputs.Tracer.Pipeline.Tracer == Tracer::SoftwareDistanceField;
        if ( const std::string_view missing = VoxelLightingMissing( inputs.Tracer );
             readsCards && softwareTracer && !missing.empty() )
            return Common::MakeFormattedError<ScreenProbeGatherFrame>( "screen probes: {}", missing );
        if ( const auto programs = EnsureLayoutPrograms( inputs.Downsample, inputs.TracedTexels ); !programs )
            return Common::MakeError<ScreenProbeGatherFrame>( programs.GetError() );
        // The ReSTIR gather traces with its own programs. Either set is asked before any pass, so a refusal adds
        // none (no half frame); the view resolves a refused ReSTIR gather to the screen probes.
        if ( !inputs.ReSTIR )
        {
            if ( const auto traced = EnsureTraceProgram( inputs.Tracer.Pipeline ); !traced )
                return Common::MakeError<ScreenProbeGatherFrame>( traced.GetError() );
        }
        else if ( const auto restir = EnsureReSTIRPrograms( inputs.Tracer.Pipeline ); !restir )
            return Common::MakeFormattedError<ScreenProbeGatherFrame>(
                 "screen probes: the ReSTIR final gather is refused ({}); set GlobalIllumination.FinalGather to "
                 "ScreenProbes",
                 restir.GetError() );
        if ( inputs.SceneColorHistoryReadable && ( !inputs.HZB.IsValid() || !inputs.SceneColorHistory.IsValid() ) )
            return Common::MakeError<ScreenProbeGatherFrame>(
                 "screen probes: the screen trace is readable but its HZB or scene colour history is missing" );
        if ( !inputs.Velocity.IsValid() || !inputs.GBufferShadingWord.IsValid() )
            return Common::MakeError<ScreenProbeGatherFrame>(
                 "screen probes: the view's velocity or the G-buffer's shading word is missing (the disocclusion "
                 "reprojects by the velocity, the temporal filter tells foliage by the shading word)" );
        const uint32_t          maxImageDimension = EngineContext::GetInstance().GetCapabilities().MaxTexture2DSize;
        const ScreenProbeLayout layout            = MakeScreenProbeLayout(
             inputs.Extent, inputs.AdaptiveProbePercent, inputs.Downsample, inputs.TracedTexels, maxImageDimension );
        if ( !ScreenProbeLayoutFits( layout ) )
            return Common::MakeFormattedError<ScreenProbeGatherFrame>(
                 "screen probes: {} uniform probes ({}x{} at {} px) with {} traced texels a side do not fit a {} px "
                 "atlas (the device's maxImageDimension2D); raise GlobalIllumination.ScreenProbeDownsample or lower "
                 "ScreenProbeTracedTexels",
                 layout.UniformProbes, layout.Grid.x, layout.Grid.y, layout.Downsample, layout.TracedTexels,
                 maxImageDimension );
        if ( const auto images = EnsureImages( inputs.Extent, layout ); !images )
            return Common::MakeError<ScreenProbeGatherFrame>( images.GetError() );

        const RDG::TextureRef traced       = import( m_Traced, "ScreenProbes.Traced" );
        const RDG::TextureRef filtered     = import( m_Filtered, "ScreenProbes.Filtered" );
        // The integrate's output: this frame's lighting, which the temporal filter blends with the view's history
        // (or the gather's result as it is when the denoiser is skipped).
        using History = ScreenProbeGatherHistory;
        const ViewExtent extent{ .Width = inputs.Extent.x, .Height = inputs.Extent.y };
        const auto       integrated = [&]( const History::Texture texture, const char* name )
        { return graph.CreateTexture( History::Desc( texture, extent, history.Cycle() ), name ); };
        const RDG::TextureRef diffuse  = integrated( History::DiffuseIndirect, "ScreenProbes.Diffuse" );
        const RDG::TextureRef specular = integrated( History::RoughSpecularIndirect, "ScreenProbes.Specular" );
        const RDG::TextureRef backface = integrated( History::BackfaceDiffuseIndirect, "ScreenProbes.Backface" );

        // The view's history set (UE FScreenProbeGatherTemporalState), read only when the view's previous frame is
        // a previous frame of this one: not after a cut, a teleport or a resize (ViewFrame::HistoryValid).
        History::Refs previous{};
        if ( inputs.Denoise )
            previous = history.RegisterPrevious( graph, extent );
        const bool historyReadable =
             inputs.Denoise && inputs.ViewHistoryValid &&
             std::ranges::all_of( previous, []( const RDG::TextureRef& texture ) { return texture.IsValid(); } );
        // Without it (UE !bIsHistoryValid) nothing stands in for it: the disocclusion pass is not added (every
        // tile counts as disoccluded) and the temporal filter is its no-history permutation (the probes'
        // Integrate*TemporalNoHistory, the ReSTIR gather's TemporalNoHistory), which seeds the view's new set from
        // this frame's lighting.
        if ( inputs.Denoise && !historyReadable && !m_LoggedNoHistory )
        {
            LOG_INFO( "[GI] ScreenProbes: no history (first frame, cut or new extent) - disocclusion and temporal "
                      "reprojection skipped, the temporal filter seeds the view's history from this frame" );
            m_LoggedNoHistory = true;
        }

        ScreenProbeParamsPayload params;
        // The temporal filter's previous world position of a pixel (its NDC.xyz minus the velocity).
        params.PrevInvViewProjection = glm::inverse( inputs.PrevViewProjection );

        params.PrevViewProjection = inputs.PrevViewProjection;
        // w = 1 / PrevPreExposure: ScreenProbeTraceScreen undoes the scene colour history's pre-exposure.
        params.PrevCamera =
             glm::vec4( inputs.PrevCameraPosition, 1.0f / std::max( inputs.PrevPreExposure, 1e-30f ) );
        // UE ClampMaxRayIntensity: MaxRayIntensity * View.OneOverPreExposure, the clamp of every traced ray.
        params.RayClamp =
             glm::vec4( kScreenProbeMaxRayIntensity / std::max( inputs.PreExposure, 1e-30f ), 0.0f, 0.0f, 0.0f );
        // The temporal filter's history cap and largest fast update amount (GILayout.hpp Temporal; Scalability
        // GlobalIllumination.ScreenProbeTemporalMaxFrames / ScreenProbeTemporalFastUpdatePercent), and the view's
        // rest cycle (RestCycleOf, through the view's history set): its length (0 = none) and this frame's phase.
        const RestCycle cycle = history.Cycle();
        params.Temporal       = glm::vec4( inputs.TemporalMaxFrames, inputs.TemporalMaxFastUpdate,
                                           static_cast<float>( cycle.Length ), static_cast<float>( cycle.Phase ) );
        params.Jitter             = glm::vec4( inputs.JitterNdc, inputs.PrevJitterNdc );
        params.Grid               = glm::uvec4( layout.Grid, layout.UniformProbes, layout.AdaptiveProbes );
        const glm::uvec2 jitter   = ScreenProbeJitter( inputs.NoiseIndex, layout.Downsample );
        ++m_ReadbackFrame; // the census and miss readback rings' clock, never a seed
        // z: no flag (ScreenProbeGather.hpp, ScreenProbeParamsPayload::Atlas.z).
        params.Atlas = glm::uvec4( layout.AtlasProbesRow, inputs.NoiseIndex, 0u, jitter.x | ( jitter.y << 16u ) );

        const RDG::BufferRef paramsBuffer =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( params ) }, "ScreenProbes.Params" );
        graph.QueueBufferUpload( paramsBuffer, std::as_bytes( std::span( &params, 1 ) ) );
        const RDG::BufferRef index =
             graph.CreateBuffer( RDG::BufferDesc{ layout.IndexEntries * 4ull }, "ScreenProbes.Index" );
        // THE PLACED PROBES' DISPATCH (UE ScreenProbeIndirectArgs, sized by NumAdaptiveScreenProbes): one group a
        // placed probe - the uniform grid plus the adaptive probes the budget let through - written by the
        // placement (ScreenProbePlace.shader), read as the indirect args of every one-group-a-probe pass (the
        // screen trace, the spatial filter, the filter). Was layout.Probes() groups (uniform + the whole adaptive
        // budget), the unplaced ones leaving on screenProbeIndex[0].
        const RDG::BufferRef placedArgs =
             graph.CreateBuffer( RDG::BufferDesc{ 4ull * sizeof( uint32_t ) }, "ScreenProbes.PlacedArgs" );
        const RDG::BufferRef probes = graph.CreateBuffer(
             RDG::BufferDesc{ layout.Probes() * static_cast<uint64_t>( sizeof( ScreenProbePayload ) ) },
             "ScreenProbes.Probes" );
        const RDG::BufferRef sh = graph.CreateBuffer(
             RDG::BufferDesc{ layout.Probes() * ScreenProbeLayout::kSHPackedVec4 * 16ull }, "ScreenProbes.SH" );
        const RDG::BufferRef backfaceIrradiance =
             graph.CreateBuffer( RDG::BufferDesc{ layout.Probes() * 16ull }, "ScreenProbes.BackfaceIrradiance" );
        // The fast update's chain (UE ScreenProbeWorldSpeed -> the trace hit's moving bit -> ScreenProbeMoving ->
        // LightIsMoving): each probe's world speed (the placement), and the share of its rays that hit something
        // moving relative to it (the filter, from the trace hit buffer).
        const RDG::BufferRef speed = graph.CreateBuffer(
             RDG::BufferDesc{ layout.Probes() * static_cast<uint64_t>( sizeof( float ) ) }, "ScreenProbes.Speed" );
        const RDG::BufferRef moving =
             graph.CreateBuffer( RDG::BufferDesc{ layout.Probes() * static_cast<uint64_t>( sizeof( float ) ) },
                                 "ScreenProbes.Moving" );

        constexpr RDG::Access kW   = RDG::Access::StorageWrite;
        constexpr RDG::Access kR   = RDG::Access::StorageRead;
        constexpr RDG::Access kS   = RDG::Access::SampledCompute;
        const auto            all  = RDG::SubresourceRange::All();
        const auto            gbuf = [&]( RDG::BindingBlockBuilder& block )
        {
            block.Texture( ScreenProbeGatherShaderParameters::GBufferDepthTexture, inputs.GBufferDepth, kS, all )
                 .Sampler( ScreenProbeGatherShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                 .Texture( ScreenProbeGatherShaderParameters::GBufferBTexture, inputs.GBufferB, kS, all );
        };

        // HISTORY AND INTEGRATION CLASSIFICATION ON THE GRAPHICS QUEUE (FPS-COMPOSITE-WAIT), beside the radiance
        // cache like the placement, the short-range AO and the screen leg (FPS-ASYNC-JOIN / -JOIN2). The async
        // queue is one FIFO and the composite joins the end of radiance cache (~0.9 ms on FIELD_Barn TURN) + near
        // .. temporal (~2.1 ms), a chain every pass of which reads the cache or the traced radiance - except these
        // two: the disocclusion reads the queued params, the GI frame, the velocity, the G-buffer and the view's
        // history; the integrate classification the GI frame and the G-buffer normal - all of it held by Graphics.
        // On AsyncCompute they lengthened the chain the composite waited for (0.71-0.85 ms "RDG Wait .. before
        // 'Deferred: Composite (Simple Tiles)'", scn-1112-195853) by their 0.12 + 0.04 ms; here Graphics runs them
        // while the async queue still runs the cache, and the spatial filter's / the integrate's pieces read what
        // they wrote (a graphics producer before the near field's fork, so no new fork). The same dispatches,
        // inputs and outputs in the same order of their readers: the image is unchanged.
        // RESTIR-GI: declared before the placement (it reads nothing the placement writes), so both final gathers
        // share it - the ReSTIR one branches off right after it and keeps the same disocclusion and temporal
        // filter.
        RDG::BufferRef  disocclusion;
        RDG::TextureRef historyTaps;
        if ( inputs.Denoise )
        {
            disocclusion = graph.CreateBuffer(
                 RDG::BufferDesc{ static_cast<uint64_t>( layout.UniformProbes ) * sizeof( float ) },
                 "ScreenProbes.Disocclusion" );
            if ( !historyReadable )
                // No history: no pixel holds a frame, so every tile is disoccluded - the share the pass measures
                // then, 1.0 - and the spatial filter relaxes its angle test everywhere.
                graph.QueueBufferClear( disocclusion, std::bit_cast<uint32_t>( 1.0f ) );
        }
        if ( inputs.Denoise && historyReadable )
        {
            historyTaps = graph.CreateTexture(
                 RDG::TextureDesc{ .Size   = { .Width = inputs.Extent.x, .Height = inputs.Extent.y },
                                   .Format = Core::Formats::ImageFormat::RG32_UINT },
                 "ScreenProbes.HistoryTaps" );
            {
                // One group per uniform tile, from the strip before the jittered grid (tile -1) to past the frame.
                const glm::uvec2       classifyGroups( DivideRoundUp( inputs.Extent.x, layout.Downsample ) + 1u,
                                                       DivideRoundUp( inputs.Extent.y, layout.Downsample ) + 1u );
                ComputePipeline* const pipeline = m_Pipelines[Disocclusion].get();
                graph.AddPass(
                     "ScreenProbes: Disocclusion", kGraphicsPass,
                     [&]( RDG::PassBuilder& builder )
                     {
                         auto block = builder.Bindings( m_Layouts[Disocclusion].Get( m_Shaders[Disocclusion] ),
                                                        Renderer::GetPipelineRouteFill( *pipeline ) );
                         block.Storage( ScreenProbeGatherDisocclusionShaderParameters::ScreenProbeParamsUB,
                                        paramsBuffer, kR )
                              .Storage( ScreenProbeGatherDisocclusionShaderParameters::ScreenProbeHistoryTaps,
                                        historyTaps, kW )
                              .Storage( ScreenProbeGatherDisocclusionShaderParameters::GIFrameUB, inputs.GIFrame,
                                        kR )
                              .Texture( ScreenProbeGatherDisocclusionShaderParameters::Velocity, inputs.Velocity,
                                        kS, all )
                              .Sampler( ScreenProbeGatherDisocclusionShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( ScreenProbeGatherDisocclusionShaderParameters::GBufferShadingWord,
                                        inputs.GBufferShadingWord, kS, all )
                              .Sampler( ScreenProbeGatherDisocclusionShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( ScreenProbeGatherDisocclusionShaderParameters::DiffuseIndirectHistory,
                                        previous[History::DiffuseIndirect], kS, all )
                              .Sampler( ScreenProbeGatherDisocclusionShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( ScreenProbeGatherDisocclusionShaderParameters::HistoryGuide,
                                        previous[History::Guide], kS, all )
                              .Sampler( ScreenProbeGatherDisocclusionShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Storage( ScreenProbeGatherDisocclusionShaderParameters::ScreenProbeDisocclusionUB,
                                        disocclusion, kW );
                         gbuf( block );
                     },
                     [pipeline, classifyGroups]( RDG::PassContext& context ) -> Common::BoolResultStr
                     {
                         RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                         return Renderer::DispatchCompute( bindings, *pipeline, classifyGroups.x, classifyGroups.y,
                                                           1u );
                     } );
            }
        }

        // THE DENOISER'S TAIL, both final gathers' (the screen probes' integrate, the ReSTIR resolve): the
        // integrate's three textures through the temporal filter into the view's history set, or as they are
        // without the denoiser. @p shortRangeAO: they carry the contact occlusion (the composite applies no SSAO).
        const auto temporalFilter = [&]( const bool shortRangeAO ) -> Common::ResultStr<ScreenProbeGatherFrame>
        {
            if ( !inputs.Denoise )
                return Common::MakeSuccess( ScreenProbeGatherFrame{ .Diffuse      = diffuse,
                                                                    .Specular     = specular,
                                                                    .Backface     = backface,
                                                                    .ShortRangeAO = shortRangeAO } );

            // TEMPORAL FILTER (UE ScreenProbeTemporalReprojectionCS): this frame's lighting blended with the
            // view's history into the view's new history set, which is also what the composite reads.
            const History::Refs current = history.CreateCurrent( graph, extent );
            {
                // Without the view's history the no-history permutation seeds the set from this frame's
                // lighting (UE ScreenProbeTemporalReprojectionCS without VALID_HISTORY): no taps, no history bound.
                const Program          program  = historyReadable ? Temporal : TemporalNoHistory;
                ComputePipeline* const pipeline = m_Pipelines[program].get();
                const char* const      passName =
                     historyReadable ? "ScreenProbes: Temporal" : "ScreenProbes: Temporal (no history)";
                const glm::uvec2       groups( DivideRoundUp( inputs.Extent.x, 8u ),
                                               DivideRoundUp( inputs.Extent.y, 8u ) );
                history.AddWriterPass( graph.GetPassCount() );
                graph.AddPass(
                     passName, kAsyncPass,
                     [&]( RDG::PassBuilder& builder )
                     {
                         using H    = History;
                         auto block = builder.Bindings( m_Layouts[program].Get( m_Shaders[program] ),
                                                        Renderer::GetPipelineRouteFill( *pipeline ) );
                         block.Storage( ScreenProbeGatherTemporalShaderParameters::ScreenProbeParamsUB,
                                        paramsBuffer, kR )
                              .Storage( ScreenProbeGatherTemporalShaderParameters::GIFrameUB, inputs.GIFrame, kR )
                              .Texture( ScreenProbeGatherTemporalShaderParameters::GBufferShadingWord,
                                        inputs.GBufferShadingWord, kS, all )
                              .Sampler( ScreenProbeGatherTemporalShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( ScreenProbeGatherTemporalShaderParameters::DiffuseIndirect, diffuse, kS,
                                        all )
                              .Sampler( ScreenProbeGatherTemporalShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( ScreenProbeGatherTemporalShaderParameters::RoughSpecularIndirect, specular,
                                        kS, all )
                              .Sampler( ScreenProbeGatherTemporalShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( ScreenProbeGatherTemporalShaderParameters::BackfaceDiffuseIndirect,
                                        backface, kS, all )
                              .Sampler( ScreenProbeGatherTemporalShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Storage( ScreenProbeGatherTemporalShaderParameters::NewHistoryDiffuseIndirect,
                                        current[H::DiffuseIndirect], kW )
                              .Storage( ScreenProbeGatherTemporalShaderParameters::NewHistoryRoughSpecularIndirect,
                                        current[H::RoughSpecularIndirect], kW )
                              .Storage(
                                   ScreenProbeGatherTemporalShaderParameters::NewHistoryBackfaceDiffuseIndirect,
                                   current[H::BackfaceDiffuseIndirect], kW )
                              .Storage( ScreenProbeGatherTemporalShaderParameters::NewHistoryGuide,
                                        current[H::Guide], kW )
                              .Storage( ScreenProbeGatherTemporalShaderParameters::NewCycleDiffuse,
                                        current[H::CycleDiffuse], kW )
                              .Storage( ScreenProbeGatherTemporalShaderParameters::NewCycleSpecular,
                                        current[H::CycleSpecular], kW )
                              .Storage( ScreenProbeGatherTemporalShaderParameters::NewCycleBackface,
                                        current[H::CycleBackface], kW )
                              .Storage( ScreenProbeGatherTemporalShaderParameters::NewCycleOpen,
                                        current[H::CycleOpen], kW );
                         if ( historyReadable )
                         {
                             using P = ScreenProbeGatherTemporalShaderParameters;
                             block.Texture( P::ScreenProbeHistoryTaps, historyTaps, kS, all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                                  .Texture( P::DiffuseIndirectHistory, previous[H::DiffuseIndirect], kS, all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                                  .Texture( P::RoughSpecularIndirectHistory, previous[H::RoughSpecularIndirect], kS,
                                            all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                                  .Texture( P::BackfaceDiffuseIndirectHistory, previous[H::BackfaceDiffuseIndirect],
                                            kS, all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                                  .Texture( P::HistoryGuide, previous[H::Guide], kS, all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                                  .Texture( P::CycleDiffuseHistory, previous[H::CycleDiffuse], kS, all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                                  .Texture( P::CycleSpecularHistory, previous[H::CycleSpecular], kS, all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                                  .Texture( P::CycleBackfaceHistory, previous[H::CycleBackface], kS, all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                                  .Texture( P::CycleOpenHistory, previous[H::CycleOpen], kS, all )
                                  .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() );
                         }
                         gbuf( block );
                     },
                     [pipeline, groups]( RDG::PassContext& context ) -> Common::BoolResultStr
                     {
                         RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                         return Renderer::DispatchCompute( bindings, *pipeline, groups.x, groups.y, 1u );
                     } );
            }
            return Common::MakeSuccess(
                 ScreenProbeGatherFrame{ .Diffuse      = current[History::DiffuseIndirect],
                                         .Specular     = current[History::RoughSpecularIndirect],
                                         .Backface     = current[History::BackfaceDiffuseIndirect],
                                         .ShortRangeAO = shortRangeAO } );
        };

        // THE RESTIR FINAL GATHER (ScreenProbeGatherInputs::ReSTIR; ReSTIRGather.hpp): no probes - its resolve
        // writes the integrate's three textures, which the same disocclusion and temporal filter take. Its rays
        // start at each reservoir pixel's own surface, so the contact occlusion is in the signal (ShortRangeAO).
        if ( inputs.ReSTIR )
        {
            if ( const auto gathered = m_ReSTIR.AddPasses(
                      graph, inputs, params.RayClamp.x, inputs.ViewHistoryValid, history,
                      ReSTIRGatherOutputs{ .Diffuse = diffuse, .Specular = specular, .Backface = backface } );
                 !gathered )
                return Common::MakeError<ScreenProbeGatherFrame>( gathered.GetError() );
            return temporalFilter( true );
        }

        // Place: level 0 (uniform, and the tiles' adaptive counts reset), then the two adaptive levels, each
        // reading the probes the coarser ones placed.
        // ON THE GRAPHICS QUEUE, with the screen leg (FPS-ASYNC-JOIN2). The async queue is one FIFO: the radiance
        // cache (Mark .. Filter, ~0.9 ms on FPS-FIELD-BARN-TURN scn-1112-151554) is submitted before the gather,
        // so on AsyncCompute the placement and the screen leg ran only after it, although neither reads anything
        // the cache writes (the placement: the queued params / GI frame, velocity, the G-buffer; the screen leg:
        // those, the HZB, the scene colour history and the cache's queued params - every one a resource Graphics
        // holds, RDGCompile FindAsyncRuns). The first leg that reads the cache is the near field (its indirection
        // and probes). The chain the composite waited for (1.03 ms "RDG Wait .. before 'Deferred: Composite'")
        // was cache + placement + screen + near .. temporal in a row; with the head on Graphics it is cache +
        // near .. temporal, and the head runs on Graphics in the same window (UE overlaps the cache update and the
        // screen trace the same way: the cache's own dispatches and the screen traces do not wait on each other).
        // The near field's piece forks after the screen leg (CutRunsAtConsumers / the fork at its producers), long
        // before the cache ends. The same dispatches, inputs and outputs: the image is unchanged.
        for ( uint32_t level = 0; level < layout.Levels; ++level )
        {
            ComputePipeline* const pipeline = m_Pipelines[Place].get();
            const uint32_t         spacing  = layout.Downsample >> level;
            const glm::uvec2       groups( DivideRoundUp( DivideRoundUp( inputs.Extent.x, spacing ), 8u ),
                                           DivideRoundUp( DivideRoundUp( inputs.Extent.y, spacing ), 8u ) );
            graph.AddPass(
                 kPlaceNames[level], kGraphicsPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     auto block = builder.Bindings( m_Layouts[Place].Get( m_Shaders[Place] ),
                                                    Renderer::GetPipelineRouteFill( *pipeline ) );
                     block.Storage( ScreenProbeGatherPlaceShaderParameters::ScreenProbeParamsUB, paramsBuffer, kR )
                          .Storage( ScreenProbeGatherPlaceShaderParameters::ScreenProbeIndexUB, index, kW )
                          .Storage( ScreenProbeGatherPlaceShaderParameters::ScreenProbesUB, probes, kW )
                          .Storage( ScreenProbeGatherPlaceShaderParameters::GIFrameUB, inputs.GIFrame, kR )
                          .Storage( ScreenProbeGatherPlaceShaderParameters::ScreenProbeSpeedUB, speed, kW )
                          .Texture( ScreenProbeGatherPlaceShaderParameters::Velocity, inputs.Velocity, kS, all )
                          .Sampler( ScreenProbeGatherPlaceShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Storage( ScreenProbeGatherPlaceShaderParameters::ScreenProbePlacedArgsUB, placedArgs, kW )
                          .PushConstants<ShaderPush::ScreenProbePlace>();
                     gbuf( block );
                 },
                 [pipeline, level, groups]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( ShaderPush::ScreenProbePlace{ .Level = level } );
                     return Renderer::DispatchCompute( bindings, *pipeline, groups.x, groups.y, 1u );
                 } );
        }

        // Short-range AO: the bent normal and AO of every pixel, from the scene depth (UE
        // ScreenSpaceShortRangeAOCS). Off by scalability, the integrate reads the shading normal unoccluded (its
        // flag) and the composite applies SSAO to the gather instead.
        // ON THE GRAPHICS QUEUE (FPS-ASYNC-JOIN). UE dispatches it on the async pipe with the rest of the gather,
        // beside the graphics work it renders meanwhile (the shadow depths among it). Here the graph has no more
        // such work: FPS-FIELD-BARN-TURN (scn-1112-132840) - the radiance cache (0.4 ms), this piece (0.94 ms, the
        // AO 0.90 of it) and the trace .. temporal piece (2.04 ms) run back to back on the async queue from 'HZB',
        // the graphics queue renders everything that reads none of them in that window (HZB, the clouds, SSR, the
        // world reflections, the direct lighting - the passes RDGCompile ScheduleIntoAsyncWindows /
        // SinkIntoAsyncWindows can move are already there) and then waits 1.42 ms before 'Deferred: Composite'.
        // The AO reads only what Graphics holds (the G-buffer depth / normal, the queued params and GI frame
        // record: shared read groups Graphics opened, RDGCompile FindAsyncRuns), so it joins no async run; its
        // one reader is the integrate, whose piece the graph forks anew after it (CutRunsAtConsumers). The AO thus
        // runs on Graphics while the async queue runs the radiance cache and the trace legs, which it does not
        // gate (the integrate is ~1.5 ms of async work behind it), and the async chain the composite waits for
        // is shorter by the AO. The same dispatch, inputs and output: the image is unchanged.
        // THE AO HISTORY (D1, GI-FLICKER): four rays a texel are grain a frame; the pass reprojects the view's AO
        // history through the lighting set's history taps (the disocclusion's, graphics queue, above) and blends
        // it 1 / (1 + frames) like the diffuse, so the integrates read the accumulated AO. Without the taps or a
        // previous AO history the no-history permutation starts it at one frame.
        RDG::TextureRef shortRangeAO; // the view's current AO history; invalid when the flag is off
        if ( inputs.ShortRangeAO )
        {
            // Half the G-buffer's resolution, rounded up (UE r.Lumen.ScreenProbeGather.ShortRangeAO.Downsample).
            const ViewExtent      aoExtent{ .Width  = DivideRoundUp( inputs.Extent.x, 2u ),
                                            .Height = DivideRoundUp( inputs.Extent.y, 2u ) };
            const RDG::TextureRef previousAO = history.RegisterPreviousShortRangeAO( graph, aoExtent );
            shortRangeAO                     = history.CreateCurrentShortRangeAO( graph, aoExtent );
            const bool    withHistory        = historyTaps.IsValid() && previousAO.IsValid();
            const Program aoProgram          = withHistory ? ShortRangeAO : ShortRangeAONoHistory;
            ComputePipeline* const pipeline  = m_Pipelines[aoProgram].get();
            // One thread per half-resolution texel (ScreenProbes.ShortRangeAO's extent).
            const glm::uvec2 groups( DivideRoundUp( aoExtent.Width, 8u ), DivideRoundUp( aoExtent.Height, 8u ) );
            history.SetShortRangeAOWriterPass( graph.GetPassCount() );
            graph.AddPass(
                 "ScreenProbes: ShortRangeAO", kGraphicsPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     auto block = builder.Bindings( m_Layouts[aoProgram].Get( m_Shaders[aoProgram] ),
                                                    Renderer::GetPipelineRouteFill( *pipeline ) );
                     block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeParamsUB, paramsBuffer, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::GIFrameUB, inputs.GIFrame, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::ShortRangeAoOutTexture, shortRangeAO,
                                    kW );
                     if ( withHistory )
                         block.Texture( ScreenProbeGatherTraceShaderParameters::ScreenProbeHistoryTaps, historyTaps,
                                        kS, all )
                              .Texture( ScreenProbeGatherTraceShaderParameters::ShortRangeAoHistoryTexture,
                                        previousAO, kS, all );
                     gbuf( block );
                 },
                 [pipeline, groups]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     return Renderer::DispatchCompute( bindings, *pipeline, groups.x, groups.y, 1u );
                 } );
        }

        // TRACE (UE LumenScreenProbeTracing.cpp TraceScreenProbes): the screen; the near field over the rays it
        // left before the near field's end; the far field over every ray still without a hit, out to the radiance
        // cache's coverage and the sky; the cache read, the hit lighting and the cache miss over the rays the far
        // field and the cache read left them. Each ray's state between the legs: the trace hit buffer; each leg's
        // list: written by the pass that left its rays (THE LEGS' LISTS, Common/ScreenProbeTracing.glslh), so no
        // pass rescans the rays (UE's compaction passes, folded in).
        const uint32_t       probeGroups = layout.Probes();
        const uint32_t       kTexels     = layout.TracedTexels * layout.TracedTexels;
        const uint64_t       rayBytes    = static_cast<uint64_t>( probeGroups ) * kTexels * sizeof( uint32_t );
        const RDG::BufferRef traceHit = graph.CreateBuffer( RDG::BufferDesc{ rayBytes }, "ScreenProbes.TraceHit" );
#if DESERT_DEV_INSTRUMENTS
        const RDG::BufferRef missReasons =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( kMissReasonsReset ) }, "ScreenProbes.MissReasons" );
        graph.QueueBufferUpload( missReasons, std::as_bytes( std::span( kMissReasonsReset ) ) );
#endif
        // One leg's list and its dispatch arguments.
        struct RayList
        {
            RDG::BufferRef Args;      // the leg's dispatch (IndirectArgs)
            RDG::BufferRef Allocator; // the rays listed
            RDG::BufferRef Texels;    // probe * SP_RES² + texel
        };
        const auto rayList = [&]( const std::string_view name ) -> RayList
        {
            const RayList list{ graph.CreateBuffer( RDG::BufferDesc{ sizeof( kCompactArgsReset ) },
                                                    std::format( "ScreenProbes.ListArgs ({})", name ) ),
                                graph.CreateBuffer( RDG::BufferDesc{ sizeof( kCompactAllocatorReset ) },
                                                    std::format( "ScreenProbes.ListAllocator ({})", name ) ),
                                graph.CreateBuffer( RDG::BufferDesc{ rayBytes },
                                                    std::format( "ScreenProbes.ListTexels ({})", name ) ) };
            graph.QueueBufferUpload( list.Args, std::as_bytes( std::span( kCompactArgsReset ) ) );
            graph.QueueBufferUpload( list.Allocator, std::as_bytes( std::span( &kCompactAllocatorReset, 1 ) ) );
            return list;
        };
        const RayList nearList      = rayList( "near field" );
        const RayList farList       = rayList( "far field" );
        const RayList cacheReadList = rayList( "cache read" );
        const RayList cacheMissList = rayList( "cache miss" );
        // The hardware far field lights its hits in place: no hit-lighting leg (TraceLegExists), no list.
        std::optional<RayList> hitLightingList;
        if ( TraceLegExists( inputs.Tracer.Pipeline.Tracer, kTraceHitLightingDefine ) )
            hitLightingList = rayList( "hit lighting" );
        // FPS-NEAR-FIELD: the software near field's hits (UE TraceMeshSDFs leaves its hits to the hit lighting
        // pass) - their list, and each listed ray's hit object and exact distance (ScreenProbes.NearHit, two uints
        // a ray, indexed like the trace hit buffer). FPS-SP-TRACE-FIELD: a near-field miss listed for the far
        // field holds its near offset and far-field span in the same slot (read by the far field,
        // SP_TRACE_FAR_SPAN_BIT).
        // FPS-SP-HITLIGHT: the near hits no card holds, listed by the near hit lighting for the in-place leg.
        std::optional<RayList> nearHitLightingList;
        std::optional<RayList> nearHitInPlaceList;
        RDG::BufferRef         nearHit;
        if ( TraceLegExists( inputs.Tracer.Pipeline.Tracer, kTraceNearHitLightingDefine ) )
        {
            nearHitLightingList = rayList( "near hit lighting" );
            nearHitInPlaceList  = rayList( "near hit in place" );
            nearHit = graph.CreateBuffer( RDG::BufferDesc{ rayBytes * 2u }, "ScreenProbes.NearHit" );
        }

        // A pass's first, second and third output lists (ScreenProbeOut* / ScreenProbeOut2* / ScreenProbeOut3*).
        const auto bindOut = [&]( auto& block, const RayList& list )
        {
            block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOutArgsUB, list.Args, kW )
                 .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOutAllocatorUB, list.Allocator, kW )
                 .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOutTexelsUB, list.Texels, kW );
        };
        const auto bindOut2 = [&]( auto& block, const RayList& list )
        {
            block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOut2ArgsUB, list.Args, kW )
                 .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOut2AllocatorUB, list.Allocator, kW )
                 .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOut2TexelsUB, list.Texels, kW );
        };
        const auto bindOut3 = [&]( auto& block, const RayList& list )
        {
            block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOut3ArgsUB, list.Args, kW )
                 .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOut3AllocatorUB, list.Allocator, kW )
                 .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeOut3TexelsUB, list.Texels, kW );
        };

        // FPS-SP-NEAR: the classification runs before the screen leg, which reads the tiles' disoccluded share to
        // pick the sparse stable probes (ScreenProbeTraceScreen.shader SPTexelSkipped) - the same Graphics queue,
        // inputs the placement already holds. The leg is the permutation of what the view has (UE: no stand-in
        // resource): the walk only with a readable screen trace (SP_TRACE_SCREEN_MARCH), the sparse stable probes
        // only with the denoiser and the view's history (SP_TRACE_SCREEN_SPARSE_STABLE, the one that reads the
        // disocclusion; the temporal filter accumulates the two checkerboard halves into that history) and the
        // spatial filter, whose first pass rebuilds the skipped half (SpatialFilterFill).
        const bool screenMarch  = inputs.SceneColorHistoryReadable;
        const bool sparseStable = inputs.SparseStableRays && inputs.SpatialFilter && historyReadable;
        static_assert( TraceScreenSparseStable == TraceScreen + 1u && TraceScreenMarch == TraceScreen + 2u &&
                       TraceScreenMarchSparseStable == TraceScreen + 3u );
        const Program traceScreen =
             static_cast<Program>( TraceScreen + ( screenMarch ? 2u : 0u ) + ( sparseStable ? 1u : 0u ) );
        {
            ComputePipeline* const                    pipeline = m_Pipelines[traceScreen].get();
            const ShaderPush::ScreenProbeTraceScreen  push{ NearFieldEnd( inputs.Tracer.Pipeline.Tracer ) };
            graph.AddPass(
                 "ScreenProbes: Trace Screen", kGraphicsPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     using P    = ScreenProbeGatherTraceShaderParameters;
                     auto block = builder.Bindings( m_Layouts[traceScreen].Get( m_Shaders[traceScreen] ),
                                                    Renderer::GetPipelineRouteFill( *pipeline ) );
                     block.Storage( P::ScreenProbeParamsUB, paramsBuffer, kR )
                          .Storage( P::ScreenProbeIndexUB, index, kR )
                          .Storage( P::ScreenProbesUB, probes, kR )
                          .Storage( P::GIFrameUB, inputs.GIFrame, kR )
                          .Storage( P::RadianceCacheParamsUB, inputs.RadianceCache.Params, kR )
                          .Storage( P::ScreenProbeTraceHitUB, traceHit, kW )
                          .PushConstants<ShaderPush::ScreenProbeTraceScreen>();
                     if ( screenMarch )
                         block.Storage( P::ScreenProbeTracedTexture, traced, kW )
                              .Texture( P::HzbTexture, inputs.HZB, kS, all )
                              .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                              .Texture( P::SceneColorHistoryTexture, inputs.SceneColorHistory, kS, all )
                              .Sampler( P::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                              .Storage( P::ScreenProbeSpeedUB, speed, kR )
                              .Texture( P::Velocity, inputs.Velocity, kS, all )
                              .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() );
                     if ( sparseStable )
                         block.Storage( P::ScreenProbeDisocclusionUB, disocclusion, kR );
                     // The near field's list, the far field's (the screen's misses past the near field) and the
                     // cache read's (FPS-SP-TRACE-4: the misses it walked to the cache have nothing left to
                     // march).
                     bindOut( block, nearList );
                     bindOut2( block, farList );
                     bindOut3( block, cacheReadList );
                     builder.Read( placedArgs, RDG::Access::IndirectArgs );
                 },
                 [pipeline, args = placedArgs, push]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     return Renderer::DispatchComputeIndirect( bindings, *pipeline, args, 0u );
                 } );
        }

        // One world leg over its list, one thread per ray (ScreenProbeTrace.shader's permutation), listing the
        // rays it leaves for the next legs in @p out (and @p out2: the far field's hits for the hit lighting, the
        // near field's misses at the cache for the cache read).
        const auto traceWorld = [&]( const Program program, const std::string_view name, const RayList& in,
                                     const RayList* const out, const RayList* const out2 )
        {
            ComputePipeline* const pipeline = m_Pipelines[program].get();
            // the declaration's own rule (ScreenProbeTrace.shader SP_TRACE_LIGHTS_HITS)
            const bool lightsHits = TraceLegLightsHits( inputs.Tracer.Pipeline.Tracer, TraceLegDefine( program ) );
            // (ScreenProbeTrace.shader SP_TRACE_READS_CARDS: the near hit lighting; every leg that lights a hit)
            const bool cardsRead = TraceLegReadsCards( inputs.Tracer.Pipeline.Tracer, TraceLegDefine( program ) );
            // (ScreenProbeTrace.shader SP_TRACE_READS_CACHE)
            const bool readsCache = TraceLegReadsCache( inputs.Tracer.Pipeline.Tracer, TraceLegDefine( program ) );
            graph.AddPass(
                 name, kAsyncPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     auto block = builder.Bindings( m_Layouts[program].Get( m_Shaders[program] ),
                                                    Renderer::GetPipelineRouteFill( *pipeline ) );
                     builder.Read( in.Args, RDG::Access::IndirectArgs );
                     block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeParamsUB, paramsBuffer, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeIndexUB, index, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbesUB, probes, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::GIFrameUB, inputs.GIFrame, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::PointLightsUB, inputs.PointLights, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::SpotLightsUB, inputs.SpotLights, kR )
                          .BindlessRead( inputs.LightFunctionAtlas, kS )
                          .Storage( ScreenProbeGatherTraceShaderParameters::LightGridParamsUB,
                                    inputs.WorldGridParams, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::LightGridWorldCellsUB,
                                    inputs.WorldGridCells, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::RadianceCacheParamsUB,
                                    inputs.RadianceCache.Params, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeTraceHitUB, traceHit, kW )
                          .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeCompactAllocatorUB,
                                    in.Allocator, kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeCompactTexelsUB, in.Texels,
                                    kR )
                          .Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeSpeedUB, speed, kR );
                     // The lists of the legs after it (ScreenProbeTrace.shader SP_TRACE_LISTS_RAYS / _HITS).
                     if ( out )
                         bindOut( block, *out );
                     if ( out2 )
                         bindOut2( block, *out2 );
                     // The software near field's hits (ScreenProbeTrace.shader SP_TRACE_DEFERS_NEAR_HITS) and the
                     // leg that lights them.
                     if ( program == TraceNearField && nearHitLightingList )
                     {
                         bindOut3( block, *nearHitLightingList );
                         block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeNearHitUB, nearHit, kW );
                     }
                     if ( program == TraceNearHitLighting || program == TraceNearHitInPlace )
                         block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeNearHitUB, nearHit, kR );
                     // FPS-SP-TRACE-FIELD: the software far field reads the near offset and far-field span the
                     // near field handed each ray it listed (ScreenProbeTrace.shader SP_TRACE_TAKES_FAR_SPAN, the
                     // software tracer's far field - the tracer that has the near hit lighting's list).
                     if ( program == TraceFarField && nearHitLightingList )
                         block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeNearHitUB, nearHit,
                                        kR );
                     // The cache-read leg traces nothing (ScreenProbeTrace.shader includes no tracer); a leg that
                     // lights no hit samples nothing point-clamped (the object grid is fetched).
                     const TracerPointClamp pointClamp = cardsRead ? TracerPointClamp::Bind : TracerPointClamp::Skip;
                     if ( program != TraceCacheRead )
                         DeclareTracerReads( block, inputs.Tracer, kS, pointClamp );
                     if ( readsCards && cardsRead )
                         DeclareSurfaceCacheReads( block, inputs.SurfaceCache );
                     // FPS-GI-VOXEL-LIGHT-2: the software legs that light a hit read the directional visibility
                     // from the global field's voxel lighting (ScreenProbeTrace.shader GI_VOXEL_LIGHTING_BINDING,
                     // declared by Common/GIHitLighting.glslh under the same rule).
                     if ( readsCards && lightsHits && softwareTracer )
                         DeclareVoxelLightingReads( block, inputs.Tracer, kS );
#if DESERT_DEV_INSTRUMENTS
                     if ( TraceLegCountsRays( TraceLegDefine( program ) ) )
                         block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeMissReasonsUB, missReasons,
                                        kW );
#endif
                     // The sky, declared on every leg (ScreenProbeTrace.shader: FPS-SP-SKY, the software near
                     // field answers its provably escaping uncovered misses with it); the linear sampler only
                     // where the leg samples through it (TraceLegSamplesLinear: not the near hit lighting, which
                     // reads the cards alone).
                     block.Texture( ScreenProbeGatherTraceShaderParameters::EnvironmentSpecularTexture,
                                    inputs.EnvSpecular, kS, all );
                     if ( TraceLegSamplesLinear( TraceLegDefine( program ) ) )
                         block.Sampler( ScreenProbeGatherTraceShaderParameters::LinearClampSampler,
                                        RDG::SamplerDesc::LinearClamp() );
                     // The radiance cache's probes, only where the leg reads them (ScreenProbeTrace.shader
                     // SP_TRACE_READS_CACHE): the graph joins the cache's writers at that leg, so the software
                     // near field's march and far field overlap the cache (FPS-QUEUE-WAIT).
                     if ( readsCache )
                         block.Storage( ScreenProbeGatherTraceShaderParameters::RadianceCacheIndirectionUB,
                                        inputs.RadianceCache.Indirection, kR )
                              .Storage( ScreenProbeGatherTraceShaderParameters::RadianceCacheProbesUB,
                                        inputs.RadianceCache.Probes, kR )
                              .Texture( ScreenProbeGatherTraceShaderParameters::RadianceCacheIrradianceTexture,
                                        inputs.RadianceCache.Irradiance, kS, all )
                              .Texture( ScreenProbeGatherTraceShaderParameters::RadianceCacheDepthTexture,
                                        inputs.RadianceCache.Depth, kS, all )
                              .Texture( ScreenProbeGatherTraceShaderParameters::RadianceCacheRadianceAtlasTexture,
                                        inputs.RadianceCache.Radiance, kS, all );
                     if ( lightsHits )
                         block.Texture( ScreenProbeGatherTraceShaderParameters::GBufferDepthTexture,
                                        inputs.GBufferDepth, kS, all )
                              .Sampler( ScreenProbeGatherTraceShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Texture( ScreenProbeGatherTraceShaderParameters::GBufferATexture, inputs.GBufferA,
                                        kS, all )
                              .Texture( ScreenProbeGatherTraceShaderParameters::GBufferEmissiveTexture,
                                        inputs.GBufferEmissive, kS, all )
                              .Texture( ScreenProbeGatherTraceShaderParameters::GBufferShadingWordTexture,
                                        inputs.GBufferShadingWord, kS, all );
                     block.Storage( ScreenProbeGatherTraceShaderParameters::ScreenProbeTracedTexture, traced, kW );
                     // FPS-GI-ASYNC (UE SkipBarrier on the Lumen trace UAVs): a ray is in one leg's list at a time,
                     // so two legs no list orders (the near field's hit lighting and the far field; the cache read
                     // and the hit lighting) write disjoint texels of the traced atlas and disjoint slots of the
                     // hit buffer, and the dev counters only add: no barrier between them, they overlap on the
                     // async queue. A leg after a leg it reads a list of still waits for it (that list's barrier).
                     builder.SkipBarrier( traced );
                     builder.SkipBarrier( traceHit );
#if DESERT_DEV_INSTRUMENTS
                     if ( TraceLegCountsRays( TraceLegDefine( program ) ) )
                         builder.SkipBarrier( missReasons );
#endif
                 },
                 [pipeline, args = in.Args]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     return Renderer::DispatchComputeIndirect( bindings, *pipeline, args, 0u );
                 } );
        };

        // FPS-PROBE-WAIT-2 (UE Lumen: the far-field trace overlaps the radiance cache): the cache's last writers
        // (inputs.FinishRadianceCache: its Filter) are declared right before the first leg that reads the cache,
        // so the legs that read none of it (the software near field's march and far field) come before them on
        // the async queue's order and run beside the cache's filter instead of after it. Once per gather.
        bool       cacheFinished = false;
        const auto finishCacheBefore = [&]( const Program program ) -> Common::BoolResultStr
        {
            if ( cacheFinished || !TraceLegReadsCache( inputs.Tracer.Pipeline.Tracer, TraceLegDefine( program ) ) )
                return BOOLSUCCESS;
            cacheFinished = true;
            if ( !inputs.FinishRadianceCache )
                return BOOLSUCCESS;
            return inputs.FinishRadianceCache();
        };
        const auto declareLeg = [&]( const Program program, const std::string_view name, const RayList& in,
                              const RayList* const out, const RayList* const out2 ) -> Common::BoolResultStr
        {
            if ( const auto finished = finishCacheBefore( program ); !finished )
                return finished;
            traceWorld( program, name, in, out, out2 );
            return BOOLSUCCESS;
        };
        const auto refuseLeg = []( const Common::BoolResultStr& finished )
        {
            return Common::MakeFormattedError<ScreenProbeGatherFrame>( "screen probes: the radiance cache: {}",
                                                                       finished.GetError() );
        };

        using IntegrateSlots = ScreenProbeGatherIntegrateShaderParameters;
        const glm::uvec2     integrateTiles( DivideRoundUp( inputs.Extent.x, 8u ),
                                             DivideRoundUp( inputs.Extent.y, 8u ) );
        // INTEGRATION TILE CLASSIFICATION (UE r.Lumen.ScreenProbeGather.IntegrationTileClassification): every 8x8
        // tile listed simple-diffuse or full (ScreenProbeIntegrate.shader SP_INTEGRATE_CLASSIFY), then the two
        // integrate permutations dispatched indirectly over their own lists. It runs on AsyncCompute (UE: the tile
        // classification is dispatched on the same compute pipe as the ScreenProbeIntegrate it lists tiles for).
        // FPS-SP-CLASSIFY-COST: as a Graphics pass - declared after the filter (scn-1121-080838) or before the
        // screen leg (b1ee077a8, scn-1121-090107) - its 8x8-tile waves found every SM held by the async traces'
        // waves and the 0.028 ms pass measured 0.746 ms; on the async queue the integrates take their args with no
        // graphics -> async edge. FPS-SP-TRACE: declared at the head of the async chain, before the near field - it
        // reads the G-buffer alone and shares no resource with any leg or filter, so no barrier orders it against
        // them: its few waves fill the near field's ramp instead of holding a slot of their own (and a drain)
        // between the filter and the integrates, whose one barrier on the filter's output now covers its args too.
        // The same dispatch, inputs and outputs: the image is unchanged.
        const RDG::BufferRef integrateArgs =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( kIntegrateArgsReset ) }, "ScreenProbes.IntegrateArgs" );
        graph.QueueStaticBufferUpload( integrateArgs, std::as_bytes( std::span( kIntegrateArgsReset ) ) );
        const RDG::BufferRef integrateTileList = graph.CreateBuffer(
             RDG::BufferDesc{ static_cast<uint64_t>( integrateTiles.x ) * integrateTiles.y * sizeof( uint32_t ) },
             "ScreenProbes.IntegrateTiles" );
        {
            // FPS-SP-INTEGRATE-WAIT: one group per 4 x 4 tiles, one list append per group and list
            // (ScreenProbeIntegrate.shader SP_CLASSIFY_TILES): the one-group-a-tile pass's ~3 same-address atomics
            // a tile measured 0.75-0.83 ms beside the traces or the clouds wherever it was queued.
            constexpr uint32_t     kClassifyTiles = 4u; // SP_CLASSIFY_TILES
            const glm::uvec2       classifyGroups( DivideRoundUp( integrateTiles.x, kClassifyTiles ),
                                                   DivideRoundUp( integrateTiles.y, kClassifyTiles ) );
            ComputePipeline* const pipeline = m_Pipelines[IntegrateClassify].get();
            graph.AddPass(
                 "ScreenProbes: Integrate Classify", kAsyncPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     auto block =
                          builder.Bindings( m_Layouts[IntegrateClassify].Get( m_Shaders[IntegrateClassify] ),
                                            Renderer::GetPipelineRouteFill( *pipeline ) );
                     block.Storage( IntegrateSlots::GIFrameUB, inputs.GIFrame, kR )
                          .Texture( IntegrateSlots::GBufferBTexture, inputs.GBufferB, kS, all )
                          .Sampler( IntegrateSlots::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                          .Storage( IntegrateSlots::ScreenProbeIntegrateArgsUB, integrateArgs, kW )
                          .Storage( IntegrateSlots::ScreenProbeIntegrateTilesUB, integrateTileList, kW );
                 },
                 [pipeline, classifyGroups]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     return Renderer::DispatchCompute( bindings, *pipeline, classifyGroups.x, classifyGroups.y,
                                                       1u );
                 } );
        }

        const RayList* const hitLightingOut = hitLightingList ? &*hitLightingList : nullptr;
        // FPS-SP-TRACE-4 (UE compacts the voxel trace's rays to those with distance left): the screen and the near
        // field list a miss at the cache straight for the cache read, so the far field's dispatch holds only rays
        // with distance left to march (a ray at the cache has walked to its tMax already).
        if ( const auto traced = declareLeg( TraceNearField, "ScreenProbes: Trace Near Field", nearList, &farList,
                                      &cacheReadList );
             !traced )
            return refuseLeg( traced );
        // The far field before the near field's hit lighting (FPS-PROBE-WAIT-2): it reads only the near field's
        // list, the hit lighting the cache; the two write disjoint rays (SkipBarrier above), so the order changes
        // no texel, and the far field is the leg the cache's filter overlaps.
        if ( const auto traced =
                  declareLeg( TraceFarField, "ScreenProbes: Trace Far Field", farList, &cacheReadList, hitLightingOut );
             !traced )
            return refuseLeg( traced );
        // FPS-NEAR-FIELD (UE TraceMeshSDFs, then its hit lighting pass over the compacted hits): the software near
        // field's hits lit in a list of their own, so the near field's waves wait on no card search, no gradient of
        // an object later passed and no shadow ray of their few hit lanes.
        // FPS-SP-HITLIGHT: the near hit lighting reads the cards alone and lists the hits no card holds - it reads
        // no radiance cache, so it is declared before the cache's last writers (finishCacheBefore) and runs beside
        // the cache's filter; the in-place lighting of the listed hits joins the cache after the cache read.
        if ( nearHitLightingList )
            if ( const auto traced = declareLeg( TraceNearHitLighting, "ScreenProbes: Trace Near Hit Lighting",
                                          *nearHitLightingList, &*nearHitInPlaceList, nullptr );
                 !traced )
                return refuseLeg( traced );
        // GPU-FARFIELD-6: the rays the far field left at the radiance cache's coverage read the cache in a list of
        // their own (UE's trace / shading split), so the far field's waves hold no cache read on their march
        // lanes.
        if ( const auto traced =
                  declareLeg( TraceCacheRead, "ScreenProbes: Trace Cache Read", cacheReadList, &cacheMissList, nullptr );
             !traced )
            return refuseLeg( traced );
        // FPS-SP-HITLIGHT (UE: hit lighting is its own compacted pass): the near hits no card holds, lit in place.
        if ( nearHitInPlaceList )
            if ( const auto traced = declareLeg( TraceNearHitInPlace, "ScreenProbes: Trace Near Hit In Place",
                                          *nearHitInPlaceList, nullptr, nullptr );
                 !traced )
                return refuseLeg( traced );
        // GPU-FARFIELD-3: the far field's global-field hits no card holds, lit in a list of their own (UE's hit
        // lighting is its own compacted pass), so the far field's waves do not wait on their shadow marches.
        if ( hitLightingOut )
            if ( const auto traced =
                      declareLeg( TraceHitLighting, "ScreenProbes: Trace Hit Lighting", *hitLightingOut, nullptr, nullptr );
                 !traced )
                return refuseLeg( traced );
        // The rays the far field took to the radiance cache's coverage and no traced probe answered (cells the view
        // just reached: allocated this frame past the trace budget, or not yet marked) go on to the full trace
        // distance in a list of their own, so the far field's waves stay as short as its own leg.
        if ( const auto traced =
                  declareLeg( TraceCacheMiss, "ScreenProbes: Trace Cache Miss", cacheMissList, nullptr, nullptr );
             !traced )
            return refuseLeg( traced );
        // Every pass below reads the cache (the filter's and the integrates' uncovered fallbacks): finished by now
        // whatever the legs read (the cache read always does).
        if ( !cacheFinished )
        {
            cacheFinished = true;
            if ( inputs.FinishRadianceCache )
                if ( const auto finished = inputs.FinishRadianceCache(); !finished )
                    return refuseLeg( finished );
        }
#if DESERT_DEV_INSTRUMENTS
        m_MissCounts.AddFrame( graph, m_ReadbackFrame, missReasons );
#endif

        // THE UNCOVERED PIXELS, ON THE GRAPHICS QUEUE (FPS-SP-COMPOSITE-WAIT; ScreenProbeIntegrate.shader
        // SP_INTEGRATE_UNCOVERED): the pixels no probe holds read the world radiance cache. They read the
        // placement's index and probes, the G-buffer, the short-range AO and the cache (finished above) - none of
        // the trace legs' or the filter's output - so they run while the async queue traces, not at the tail of
        // the integrate the composite waited for (0.765 ms 'RDG Wait .. before Deferred: Composite (Simple
        // Tiles)', FIELD_Barn TURN scn-1121-182810; the merged uncovered phase was ~0.2 ms of the integrate's
        // 0.658). The pass records its pixels in a two-word-a-tile mask, by which the integrates below skip them:
        // disjoint pixels, the same values, the same picture. Every tile's words are written each frame (no
        // reset).
        const RDG::BufferRef uncoveredMask =
             graph.CreateBuffer( RDG::BufferDesc{ static_cast<uint64_t>( integrateTiles.x ) * integrateTiles.y *
                                                  2u * sizeof( uint32_t ) },
                                 "ScreenProbes.UncoveredMask" );
        {
            const Program uncoveredProgram  = IntegrateProgram( IntegrateUncovered, shortRangeAO.IsValid() );
            ComputePipeline* const pipeline = m_Pipelines[uncoveredProgram].get();
            graph.AddPass(
                 "ScreenProbes: Integrate Uncovered", kGraphicsPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     auto block =
                          builder.Bindings( m_Layouts[uncoveredProgram].Get( m_Shaders[uncoveredProgram] ),
                                            Renderer::GetPipelineRouteFill( *pipeline ) );
                     block.Sampler( IntegrateSlots::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                          .Storage( IntegrateSlots::ScreenProbeParamsUB, paramsBuffer, kR )
                          .Storage( IntegrateSlots::ScreenProbeIndexUB, index, kR )
                          .Storage( IntegrateSlots::ScreenProbesUB, probes, kR )
                          .Storage( IntegrateSlots::GIFrameUB, inputs.GIFrame, kR )
                          .Storage( IntegrateSlots::ScreenProbeDiffuseOutTexture, diffuse, kW )
                          .Storage( IntegrateSlots::ScreenProbeSpecularOutTexture, specular, kW )
                          .Storage( IntegrateSlots::ScreenProbeBackfaceOutTexture, backface, kW )
                          .Storage( IntegrateSlots::ScreenProbeUncoveredMaskUB, uncoveredMask, kW )
                          .Storage( IntegrateSlots::RadianceCacheParamsUB, inputs.RadianceCache.Params, kR )
                          .Storage( IntegrateSlots::RadianceCacheIndirectionUB, inputs.RadianceCache.Indirection,
                                    kR )
                          .Storage( IntegrateSlots::RadianceCacheProbesUB, inputs.RadianceCache.Probes, kR )
                          .Texture( IntegrateSlots::RadianceCacheIrradianceTexture,
                                    inputs.RadianceCache.Irradiance, kS, all )
                          .Texture( IntegrateSlots::RadianceCacheDepthTexture, inputs.RadianceCache.Depth, kS,
                                    all )
                          .Texture( IntegrateSlots::GBufferShadingWord, inputs.GBufferShadingWord, kS, all )
                          .Sampler( IntegrateSlots::PointClampSampler, RDG::SamplerDesc::PointClamp() );
                     if ( shortRangeAO.IsValid() ) // the SP_SHORT_RANGE_AO permutation's slot (IntegrateProgram)
                         block.Texture( IntegrateSlots::ShortRangeAoTexture, shortRangeAO, kS, all );
                     gbuf( block );
                 },
                 [pipeline, integrateTiles]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     return Renderer::DispatchCompute( bindings, *pipeline, integrateTiles.x, integrateTiles.y,
                                                       1u );
                 } );
        }

        // HISTORY CLASSIFICATION (UE StochasticLightingTileClassification, PackedPixelData): every surface pixel's
        // history taps reprojected and tested once (ScreenProbeDisocclusion.shader), packed for the temporal
        // filter, and every uniform tile's disoccluded share for the spatial filter. SPATIAL FILTER (UE
        // FilterScreenProbes, SpatialFilterNumPasses): then three passes across neighbouring probes, each reading
        // the last one's radiance; the last of them inside the filter (FilterSpatial, FPS-GI-FARFIELD: its output
        // was read by its own probe's filter workgroup alone, so it skips the atlas round trip and a barrier).
        // Scalability GlobalIllumination.ScreenProbeSpatialFilter 0 adds none of them: the filter reads the traced
        // atlas (Program Filter), the history classification and the temporal filter still run.
        const bool      spatialFilter = inputs.Denoise && inputs.SpatialFilter;
        RDG::TextureRef radiance      = traced;
        if ( spatialFilter )
        {
            const uint32_t         res = layout.TracedTexels;
            const RDG::TextureDesc atlasDesc{
                 .Size   = { .Width = layout.AtlasProbesRow * res, .Height = layout.AtlasRows * res },
                 .Format = Core::Formats::ImageFormat::RGBA16F };
            // The first pass rebuilds the texels the sparse stable probes skipped (FPS-SP-NEAR,
            // SP_SPATIAL_FILTER_FILLS_SKIPPED) from the traced atlas, before any other pass reads it.
            static_assert( kSpatialFilterPasses >= 2u, "the sparse stable probes' fill is the first spatial pass" );
            for ( uint32_t pass = 0; pass + 1u < kSpatialFilterPasses; ++pass )
            {
                const Program          program  = pass == 0u ? SpatialFilterFill : SpatialFilter;
                ComputePipeline* const pipeline = m_Pipelines[program].get();
                const RDG::TextureRef  input    = radiance;
                const RDG::TextureRef  output   = graph.CreateTexture( atlasDesc, "ScreenProbes.SpatialFiltered" );
                graph.AddPass(
                     "ScreenProbes: Spatial Filter", kAsyncPass,
                     [&]( RDG::PassBuilder& builder )
                     {
                         auto block = builder.Bindings( m_Layouts[program].Get( m_Shaders[program] ),
                                                        Renderer::GetPipelineRouteFill( *pipeline ) );
                         if ( program == SpatialFilterFill )
                             block.Storage( ScreenProbeGatherSpatialFilterShaderParameters::ScreenProbeTraceHitUB,
                                            traceHit, kR );
                         block
                              .Storage( ScreenProbeGatherSpatialFilterShaderParameters::ScreenProbeParamsUB,
                                        paramsBuffer, kR )
                              .Storage( ScreenProbeGatherSpatialFilterShaderParameters::ScreenProbeIndexUB, index,
                                        kR )
                              .Storage( ScreenProbeGatherSpatialFilterShaderParameters::ScreenProbesUB, probes,
                                        kR )
                              .Storage( ScreenProbeGatherSpatialFilterShaderParameters::ScreenProbeDisocclusionUB,
                                        disocclusion, kR )
                              .Texture( ScreenProbeGatherSpatialFilterShaderParameters::ScreenProbeRadiance, input,
                                        kS, all )
                              .Sampler( ScreenProbeGatherSpatialFilterShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() )
                              .Storage(
                                   ScreenProbeGatherSpatialFilterShaderParameters::FilteredScreenProbeRadiance,
                                   output, kW );
                         builder.Read( placedArgs, RDG::Access::IndirectArgs );
                     },
                     [pipeline, args = placedArgs]( RDG::PassContext& context ) -> Common::BoolResultStr
                     {
                         RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                         return Renderer::DispatchComputeIndirect( bindings, *pipeline, args, 0u );
                     } );
                radiance = output;
            }
        }
        {
            // With the spatial filter the filter runs its last pass on its texels first (FilterSpatial).
            const Program          program  = spatialFilter ? FilterSpatial : Filter;
            ComputePipeline* const pipeline = m_Pipelines[program].get();
            graph.AddPass(
                 "ScreenProbes: Filter", kAsyncPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     auto block = builder.Bindings( m_Layouts[program].Get( m_Shaders[program] ),
                                                    Renderer::GetPipelineRouteFill( *pipeline ) );
                     if ( program == FilterSpatial )
                         block.Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbeDisocclusionUB,
                                        disocclusion, kR );
                     block.Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbeParamsUB, paramsBuffer,
                                    kR )
                          .Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbeIndexUB, index, kR )
                          .Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbesUB, probes, kR )
                          .Storage( ScreenProbeGatherFilterShaderParameters::GIFrameUB, inputs.GIFrame, kR )
                          .Texture( ScreenProbeGatherFilterShaderParameters::ScreenProbeRadiance, radiance, kS,
                                    all )
                          .Sampler( ScreenProbeGatherFilterShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbeFilteredTexture, filtered,
                                    kW )
                          .Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbeSHUB, sh, kW )
                          .Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbeBackfaceUB,
                                    backfaceIrradiance, kW )
                          .Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbeTraceHitUB, traceHit, kR )
                          .Storage( ScreenProbeGatherFilterShaderParameters::ScreenProbeMovingUB, moving, kW )
                          .Storage( ScreenProbeGatherFilterShaderParameters::RadianceCacheParamsUB,
                                    inputs.RadianceCache.Params, kR )
                          .Storage( ScreenProbeGatherFilterShaderParameters::RadianceCacheIndirectionUB,
                                    inputs.RadianceCache.Indirection, kR )
                          .Storage( ScreenProbeGatherFilterShaderParameters::RadianceCacheProbesUB,
                                    inputs.RadianceCache.Probes, kR )
                          .Texture( ScreenProbeGatherFilterShaderParameters::RadianceCacheIrradianceTexture,
                                    inputs.RadianceCache.Irradiance, kS, all )
                          .Sampler( ScreenProbeGatherFilterShaderParameters::LinearClampSampler,
                                    RDG::SamplerDesc::LinearClamp() )
                          .Texture( ScreenProbeGatherFilterShaderParameters::RadianceCacheDepthTexture,
                                    inputs.RadianceCache.Depth, kS, all )
                          .Sampler( ScreenProbeGatherFilterShaderParameters::LinearClampSampler,
                                    RDG::SamplerDesc::LinearClamp() );
                     builder.Read( placedArgs, RDG::Access::IndirectArgs );
                 },
                 [pipeline, args = placedArgs]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     return Renderer::DispatchComputeIndirect( bindings, *pipeline, args, 0u );
                 } );
        }
        // One integrate permutation over its tiles: the simple-diffuse one binds no filtered radiance (it samples
        // no GGX direction).
        // FPS-SP-INTEGRATE (UE ScreenProbeTemporalReprojectionCS reads the pixel's own value only): a denoised
        // frame's integrates blend each pixel with its history and write the view's new set themselves - the
        // separate per-pixel temporal pass, its async slot and the three intermediates' round trip are gone. Both
        // integrates write the set (disjoint tiles): both are its writers.
        const bool          temporal = inputs.Denoise;
        const History::Refs current  = temporal ? history.CreateCurrent( graph, extent ) : History::Refs{};
        const auto integrate = [&]( const Program base, const std::string_view name, const uint64_t argsOffset )
        {
            const Program          program  = IntegrateProgram( base, shortRangeAO.IsValid() );
            ComputePipeline* const pipeline = m_Pipelines[program].get();
            const bool simple = base == IntegrateSimpleDiffuse || base == IntegrateSimpleDiffuseTemporal ||
                                base == IntegrateSimpleDiffuseTemporalNoHistory;
            if ( temporal )
                history.AddWriterPass( graph.GetPassCount() );
            graph.AddPass(
                 name, kAsyncPass,
                 [&]( RDG::PassBuilder& builder )
                 {
                     auto block = builder.Bindings( m_Layouts[program].Get( m_Shaders[program] ),
                                                    Renderer::GetPipelineRouteFill( *pipeline ) );
                     builder.Read( integrateArgs, RDG::Access::IndirectArgs );
                     // The simple-diffuse program samples no filtered radiance and, since the uncovered pixels
                     // went to their own pass (FPS-SP-COMPOSITE-WAIT), nothing linearly: it declares no linear
                     // sampler.
                     if ( !simple )
                     {
                         block.Texture( IntegrateSlots::ScreenProbeFilteredTexture, filtered, kS, all );
                         block.Sampler( IntegrateSlots::LinearClampSampler, RDG::SamplerDesc::LinearClamp() );
                     }
                     // The args again as storage: the 2D grid's groups past the count read it (a buffer's two
                     // reads merge into one barrier).
                     block.Storage( IntegrateSlots::ScreenProbeIntegrateArgsUB, integrateArgs, kR )
                          .Storage( IntegrateSlots::ScreenProbeIntegrateTilesUB, integrateTileList, kR )
                          .Storage( IntegrateSlots::ScreenProbeUncoveredMaskUB, uncoveredMask, kR );
                     block.Storage( ScreenProbeGatherIntegrateShaderParameters::ScreenProbeParamsUB, paramsBuffer,
                                    kR )
                          .Storage( ScreenProbeGatherIntegrateShaderParameters::ScreenProbeIndexUB, index, kR )
                          .Storage( ScreenProbeGatherIntegrateShaderParameters::ScreenProbesUB, probes, kR )
                          .Storage( ScreenProbeGatherIntegrateShaderParameters::GIFrameUB, inputs.GIFrame, kR )
                          .Storage( ScreenProbeGatherIntegrateShaderParameters::ScreenProbeSHUB, sh, kR )
                          .Storage( ScreenProbeGatherIntegrateShaderParameters::ScreenProbeBackfaceUB,
                                    backfaceIrradiance, kR )
                          .Storage( ScreenProbeGatherIntegrateShaderParameters::ScreenProbeMovingUB, moving, kR )
                          // A pixel no screen probe holds reads the world radiance cache in the same group
                          // (THE UNCOVERED PIXELS, FPS-SP-SEGMENT: was the separate "Integrate Uncovered" pass).
                          .Storage( IntegrateSlots::RadianceCacheParamsUB, inputs.RadianceCache.Params, kR )
                          .Storage( IntegrateSlots::RadianceCacheIndirectionUB, inputs.RadianceCache.Indirection,
                                    kR )
                          .Storage( IntegrateSlots::RadianceCacheProbesUB, inputs.RadianceCache.Probes, kR )
                          .Texture( IntegrateSlots::RadianceCacheIrradianceTexture, inputs.RadianceCache.Irradiance,
                                    kS, all )
                          .Texture( IntegrateSlots::RadianceCacheDepthTexture, inputs.RadianceCache.Depth, kS, all )
                          .Texture( IntegrateSlots::GBufferShadingWord, inputs.GBufferShadingWord, kS, all )
                          .Sampler( ScreenProbeGatherIntegrateShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() );
                     if ( shortRangeAO.IsValid() ) // the SP_SHORT_RANGE_AO permutation's slot (IntegrateProgram)
                         block.Texture( ScreenProbeGatherIntegrateShaderParameters::ShortRangeAoTexture,
                                        shortRangeAO, kS, all );
                     gbuf( block );
                     // FPS-GI-ASYNC (UE SkipBarrier): the classification lists every tile in one integrate
                     // permutation only, so the simple-diffuse and the full integrate write disjoint pixels (each
                     // group its tile's uncovered ones too): they overlap on the async queue.
                     if ( temporal )
                     {
                         // FPS-SP-INTEGRATE: the temporal filter in the integrate (SP_INTEGRATE_TEMPORAL): the
                         // uncovered pass's outputs read back at its pixels, the taps, the previous set, the new one.
                         // RESTIR-GI: without the view's history the no-history permutation declares no taps and
                         // no previous set - nothing stands in for them.
                         using H = History;
                         block.Texture( IntegrateSlots::DiffuseIndirect, diffuse, kS, all )
                              .Texture( IntegrateSlots::RoughSpecularIndirect, specular, kS, all )
                              .Texture( IntegrateSlots::BackfaceDiffuseIndirect, backface, kS, all );
                         if ( historyReadable )
                             block.Texture( IntegrateSlots::ScreenProbeHistoryTaps, historyTaps, kS, all )
                                  .Texture( IntegrateSlots::DiffuseIndirectHistory, previous[H::DiffuseIndirect], kS,
                                            all )
                                  .Texture( IntegrateSlots::RoughSpecularIndirectHistory,
                                            previous[H::RoughSpecularIndirect], kS, all )
                                  .Texture( IntegrateSlots::BackfaceDiffuseIndirectHistory,
                                            previous[H::BackfaceDiffuseIndirect], kS, all )
                                  .Texture( IntegrateSlots::HistoryGuide, previous[H::Guide], kS, all )
                                  .Texture( IntegrateSlots::CycleDiffuseHistory, previous[H::CycleDiffuse], kS, all )
                                  .Texture( IntegrateSlots::CycleSpecularHistory, previous[H::CycleSpecular], kS,
                                            all )
                                  .Texture( IntegrateSlots::CycleBackfaceHistory, previous[H::CycleBackface], kS,
                                            all )
                                  .Texture( IntegrateSlots::CycleOpenHistory, previous[H::CycleOpen], kS, all );
                         block.Storage( IntegrateSlots::NewHistoryDiffuseIndirect, current[H::DiffuseIndirect], kW )
                              .Storage( IntegrateSlots::NewHistoryRoughSpecularIndirect,
                                        current[H::RoughSpecularIndirect], kW )
                              .Storage( IntegrateSlots::NewHistoryBackfaceDiffuseIndirect,
                                        current[H::BackfaceDiffuseIndirect], kW )
                              .Storage( IntegrateSlots::NewHistoryGuide, current[H::Guide], kW )
                              .Storage( IntegrateSlots::NewCycleDiffuse, current[H::CycleDiffuse], kW )
                              .Storage( IntegrateSlots::NewCycleSpecular, current[H::CycleSpecular], kW )
                              .Storage( IntegrateSlots::NewCycleBackface, current[H::CycleBackface], kW )
                              .Storage( IntegrateSlots::NewCycleOpen, current[H::CycleOpen], kW );
                         for ( const RDG::TextureRef& texture : current )
                             builder.SkipBarrier( texture );
                     }
                     else
                     {
                         block.Storage( IntegrateSlots::ScreenProbeDiffuseOutTexture, diffuse, kW )
                              .Storage( IntegrateSlots::ScreenProbeSpecularOutTexture, specular, kW )
                              .Storage( IntegrateSlots::ScreenProbeBackfaceOutTexture, backface, kW );
                         builder.SkipBarrier( diffuse );
                         builder.SkipBarrier( specular );
                         builder.SkipBarrier( backface );
                     }
                 },
                 [pipeline, args = integrateArgs, argsOffset]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     return Renderer::DispatchComputeIndirect( bindings, *pipeline, args, argsOffset );
                 } );
        };
        // FPS-SP-HALFRES-DIFFUSE: the simple-diffuse permutation interpolates the probes at half resolution (16
        // samples a tile) and upsamples depth/normal-aware in the same group (ScreenProbeIntegrate.shader
        // HALF-RESOLUTION SIMPLE DIFFUSE); the GGX tiles stay full resolution. Same bindings, same dispatch.
        // RESTIR-GI: a denoised frame without the view's history runs the integrates' no-history permutations.
        const Program simpleDiffuseProgram =
             !temporal ? IntegrateSimpleDiffuse
                       : ( historyReadable ? IntegrateSimpleDiffuseTemporal : IntegrateSimpleDiffuseTemporalNoHistory );
        const Program fullProgram =
             !temporal ? Integrate : ( historyReadable ? IntegrateTemporal : IntegrateTemporalNoHistory );
        integrate( simpleDiffuseProgram, "ScreenProbes: Integrate Simple Diffuse", 0u );
        integrate( fullProgram, "ScreenProbes: Integrate", kIntegrateFullArgsOffset );
#if DESERT_DEV_INSTRUMENTS
        // FPS-SP-INTEGRATE: the placement's and the integrate's census, after the last pass that writes its words.
        m_Census.AddFrame( graph, m_ReadbackFrame,
                           ScreenProbeCensusCounts::Frame{ .UniformProbes  = layout.UniformProbes,
                                                           .AdaptiveBudget = layout.AdaptiveProbes,
                                                           .Tiles = integrateTiles.x * integrateTiles.y },
                           placedArgs, integrateArgs );
#endif

        if ( !temporal )
            return Common::MakeSuccess( ScreenProbeGatherFrame{ .Diffuse      = diffuse,
                                                                .Specular     = specular,
                                                                .Backface     = backface,
                                                                .ShortRangeAO = inputs.ShortRangeAO } );
        return Common::MakeSuccess( ScreenProbeGatherFrame{ .Diffuse  = current[History::DiffuseIndirect],
                                                            .Specular = current[History::RoughSpecularIndirect],
                                                            .Backface = current[History::BackfaceDiffuseIndirect],
                                                            .ShortRangeAO = inputs.ShortRangeAO } );
    }
} // namespace Desert::Graphic::GlobalIllumination
