#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Common/Settings/CapabilityCatalog.hpp>
#include <Common/Settings/RenderMethods.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// SCALABILITY — QUALITY GROUPS, THEIR LEVELS, AND THE ONE PLACE A CHOICE BECOMES WHAT A FRAME RUNS (SCAL1).
//
// THE UE SHAPE, KEPT. UE has sg.<Group>Quality CVars, levels 0..4 (Low..Epic) + Cinematic, a data file
// (BaseScalability.ini) mapping each (group, level) to concrete CVar values, per-CVar overrides on top of the
// group level, Scalability::SetQualityLevels() as the one apply point, and GameUserSettings persisting it.
// Every one of those has its counterpart below.
//
// WHAT IS BETTER THAN UE, ON PURPOSE.
//   * Parameters are a closed, TYPED list (Parameter + kParameterSpecs), not free CVar strings: an unknown key in
//     the data file is a load error, not a silently ignored line (UE's most common scalability bug).
//   * The device is known BEFORE any selection: resolution checks every value against the CapabilityCatalog and
//     reports each fallback (requested -> effective + reason) instead of a renderer clamping it later.
//   * Resolve() is PURE — (selection, table, catalog) -> resolved values + fallbacks — so every rule is testable
//     without a GPU (Desert/Tests/Engine/ScalabilityContract). Only Apply() has effects.
//
// LAYERS. This header is Common: the editor's panel and palette, the game's menu (Lua/UI) and the console all
// call the same QualityState API; the renderer READS ResolvedQuality and never sees a group or a level. No
// renderer reads a Level — if one does, the table has a missing parameter.
//
// MachineSettings holds no quality field: `std::optional<QualitySelection> Quality` is the machine's whole choice.
namespace Common::Scalability
{
    // The groups — UE's sg.* set plus AntiAliasing and ResolutionScale, which UE keeps as sg.AntiAliasingQuality
    // and sg.ResolutionQuality. The enum order is the index of a
    // QualitySelection and of the table; the UI orders the groups its own way (ScalabilityPanel).
    enum class Group : int
    {
        Textures = 0, // sg.TextureQuality — streaming pool, mip bias, cooked-size cap
        Filtering,    // texture filter + anisotropy (UE folds this into Textures; split because players tune it
                      // alone)
        Shadows,      // sg.ShadowQuality — shadow map resolution, cascades, filter taps, RT shadows
        GlobalIllumination, // sg.GlobalIlluminationQuality — GI resolve resolution / rays; never ON/OFF (authored,
                            // K1)
        Reflections,     // sg.ReflectionQuality — SSR steps / resolution, RT reflections
        PostProcess,     // sg.PostProcessQuality — bloom taps, DoF, motion blur quality
        Effects,         // sg.EffectsQuality — particles, volumetric clouds, fog quality
        ViewDistance,    // sg.ViewDistanceQuality — LOD distance scale, foliage/HLOD distances
        AntiAliasing,    // sg.AntiAliasingQuality — axis 1
        ResolutionScale, // sg.ResolutionQuality — axis 2
        Shading,         // sg.ShadingQuality — material shader cost: parallax occlusion steps
        PathTracing, // the path tracer's cost (UE r.PathTracing.*): a render MODE, not part of GI quality, so it
                     // has its own level (SCAL-UX); appended so the other groups keep their index
        Foliage,     // sg.FoliageQuality — landscape grass density and cull distances (grass.DensityScale,
                     // grass.CullDistanceScale); appended so the other groups keep their index
        Count
    };
    inline constexpr std::size_t kGroupCount = static_cast<std::size_t>( Group::Count );

    // Levels — UE's 0..4. Cinematic is a real level (offline / screenshots), not a synonym of Epic.
    enum class Level : int
    {
        Low = 0,
        Medium,
        High,
        Epic,
        Cinematic,
        Count
    };
    inline constexpr std::size_t kLevelCount = static_cast<std::size_t>( Level::Count );

    // EVERY QUALITY VALUE A RENDERER READS. A row exists only when a reader exists (contract §1.3): the comment
    // names it, and so does its spec (ParameterSpec::Reader). A group with no row at all is refused by the loader
    // when the data file gives it levels - a group slider that moves nothing is a dead setting.
    enum class Parameter : int
    {
        AntiAliasingMethod = 0, // SceneRenderer framebuffer setup + post AA pass. Values: AntiAliasingMethod
        AntiAliasingSamples,    // SceneRenderer framebuffer sample count; read only under MSAA. Values: 1/2/4/8
        RenderScalePercent,     // view-target size (RDG) and the method's reconstruction pass. Values:
                                // RenderScaleRange
        TextureFilter,          // sampler cache (RenderConfig push). Values: MachineSettings TextureFilter 0..3
        Anisotropy,             // sampler cache. Values: CapabilityCatalog::AnisotropyLevels
        MeshLOD,                // mesh LOD selection. Values: 0/1
        // The three shadow-map rows: a level's viewport re-allocates its cascade maps when they change.
        ShadowCascades,     // scene view's ShadowQuality::CascadeCount (MeshRenderer). 1..kMaxShadowCascades
        ShadowMapSize,      // ShadowQuality::ShadowMapSize, texels per cascade side. 512..4096
        ShadowDistance,     // ShadowQuality::MaxDistance, centimetres. 10 m .. 1 km
        ShadowContactSteps, // contact-shadow ray steps (DeferredLighting.shader, Common/ContactShadow.glslh). 0
                            // off..32
        // COST knobs of passes whose LOOK is authored per scene (PostProcessSettings): they scale what the pass
        // spends (steps, taps, mips), never its intensity - UE sg.* semantics.
        ReflectionMaxSteps,      // SSR HZB traversal iterations per ray (SSRRenderer push constant). 8..128
        DistanceFieldPoolMiB,    // per-scene ceiling of the grown brick atlas (DistanceFieldSceneData). 32..512 MiB
        AmbientOcclusionSamples, // GTAO horizon taps per direction (SSAORenderer). 4..32, SSAO.shader kMaxTaps
        // Gaussian bloom stages (UE r.BloomQuality): 2..6 of Bloom1..6, the coarsest kept - a lower quality drops
        // the finest. The bloom METHOD is the post-process volume's (Core::PostProcessSettings::BloomMethod).
        BloomQuality,
        MotionBlurQuality, // motion blur gather taps (Graphic::MotionBlurSamplesForQuality). 0 off, 1 Low, 2 High
        DepthOfFieldQuality,    // DOF gather rings (Graphic::DofRingsForQuality). 0 off (no passes), 1 Low, 2 High
        ReflectionCaptureSize,  // reflection capture cube face, texels (r.ReflectionCaptureResolution). 32..1024,
                                // 2^n
        ReflectionRaysPerPixel, // SSR GGX-VNDF rays per traced texel (UE r.SSR.Quality's ray count). 1..12
        // THE MACHINE'S CEILING of each render method (Common/Settings/RenderMethods.hpp): the highest method this
        // level may run, by name. A view's request above it is lowered by Graphic::ResolveRenderMethods, which
        // also applies the device (no device narrowing here: the device's limit and this one are reported
        // together, as one downgrade line, in that one place). A ceiling may name a method not implemented yet: it
        // is a limit, not a request, and the resolution never lands on an unimplemented method. The ceiling names
        // the RENDERED ladder, so its traced rung is the machine's tracer ceiling (UE r.Lumen.HardwareRayTracing
        // per Scalability level): SoftwareTraced keeps a view's Traced request on software rays, HardwareTraced
        // admits hardware rays where the device has them (TRACED-METHOD-AXIS; a view's request names no tracer).
        GlobalIlluminationMethod, // Values: GIMethod
        ReflectionsMethod,        // Values: ReflectionMethod
        ShadowsMethod,            // Values: ShadowMethod
        // GPU skin cache (RayTracing::RayTracingSkinCache): 1 = each skinned primitive skinned once per frame in
        // compute, the raster fetches it and the TLAS traces it; 0 = the raster skins in the vertex stage, no
        // skinned TLAS geometry. Values: 0/1
        SkinCache,
        // Mesh displacement (Graphic::System::DisplacementCache, CONTRACT-DISPLACE §1f): pixels a diced edge
        // covers on screen (UE r.Nanite.DicingRate); 0 = runtime displacement off, the surfaces keep their
        // parallax (the counted Low downgrade, §9.10). 0..8
        DisplacementDicingRate,
        // The displaced geometry pool, MiB: when the requested levels do not fit, levels are lowered from the
        // smallest screen size up and counted (DisplacementStats::LevelsLowered). 64..1024
        DisplacementPoolMiB,
        // The view's light grid (Graphic::LightGridQuality, "Deferred: LightGrid"): what the per-pixel light loop
        // costs against what building the grid costs. The image is the same at every value (a cell whose list is
        // full is shaded by every light), so these are cost knobs only - UE's r.Forward.LightGrid* cvars.
        LightGridPixelSize,        // tile edge in render pixels. 16..256
        LightGridSlices,           // logarithmic depth slices. 8..128
        LightGridMaxLightsPerCell, // list capacity of one cell. 8..256
        // Volumetric fog (Graphic::VolumetricFogQuality, VolumetricFogRenderer) - UE sg.EffectsQuality's
        // r.VolumetricFog / r.VolumetricFog.GridPixelSize / r.VolumetricFog.GridSizeZ. The first is the machine's
        // CEILING: at 0 a scene that authored volumetric fog keeps its analytic height fog only (UE's behaviour on
        // Low/Medium). The other two cut the froxel grid: cost and blur, never the fog's density or colour.
        VolumetricFog,              // 0 off, 1 on
        VolumetricFogGridPixelSize, // froxel edge in render pixels. 4..32
        VolumetricFogGridSizeZ,     // depth slices of the froxel grid. 32..256
        // The translucency lighting volume (Graphic::TranslucencyLightingVolumeQuality,
        // TranslucencyLightingVolumeRenderer) - UE r.TranslucencyLightingVolumeDim: cells per edge of each of its
        // two cascades (even). Cost and blur of the lit particles' light, never its level. 16..64
        TranslucencyLightingVolumeDim,
        // Shadow rays per pixel of "Shadows: Ray Traced Sun" inside the SourceAngle cone (UE
        // r.RayTracing.Shadows.SamplesPerPixel); the denoiser's ShadowVisibility signal takes at most 8. 1..8
        ShadowRayTracedSamplesPerPixel,
        // Under a ray-traced sun, the sun's cascades kept for the blended programs that sample
        // ShadowCascadesTexture (translucency; volumes when one reads them): drawn only on a frame with such a
        // reader (MeshRenderer::SunCascadeReadersQueued). Count 1..4 and texel side 256..2048.
        ShadowRayTracedTranslucencyCascades,
        ShadowRayTracedTranslucencyMapSize,
        // THE QUALITY OF EACH IMPLEMENTED METHOD (METHOD-QUALITY; UE sg.ShadowQuality / GlobalIlluminationQuality
        // / ReflectionQuality set the method's own r.* cost cvars per level). Cost knobs only: the look stays
        // authored, Cinematic spends without compromise.
        // CascadedMaps: the sun's PCSS (Mesh/CascadedShadow.glslh, ShadowUB ShadowFilter) - Vogel-disc taps of
        // the percentage-closer filter (UE r.Shadow.FilterMethod / the r.ShadowQuality kernel) and of the blocker
        // search. 4..64 and 4..32.
        ShadowFilterTaps,
        ShadowBlockerSearchTaps,
        // Iterations of the closest-HZB walk that shadows a casting local light with no shadow map, per pixel
        // (Mesh/LocalLightShadow.glslh; UE r.MegaLights.ScreenTraces.MaxIterations). 8..128
        ShadowLocalScreenTraceIterations,
        // HardwareTraced sun: the ShadowVisibility denoiser's reconstruction kernel, in taps from the centre per
        // side (2 = 5x5; UE r.Shadow.Denoiser.ReconstructionSamples). 1..3
        ShadowRayTracedDenoiserRadius,
        // VirtualMaps sun (Graphic::System::VirtualShadowMapRenderer; UE r.Shadow.Virtual.*): the physical page
        // pool's size in 128 x 128 pages (MaxPhysicalPages; a frame whose requests exceed it shades the rest from
        // coarser levels), the clipmap's resolution LOD bias in tenths of a level (ResolutionLodBiasDirectional;
        // negative = finer), and the shadow-map ray tracing's rays per pixel inside the SourceAngle cone and
        // samples per ray (SMRT.RayCountDirectional / SamplesPerRayDirectional; 0 rays = one hard lookup), and
        // the samples along a local light's ray (MegaLights traces one per light sample through the light's
        // perspective map; UE SMRT.SamplesPerRayLocal). 256..8192, -30..30, 0..16, 1..16 and 1..16.
        ShadowVirtualMaxPhysicalPages,
        ShadowVirtualResolutionLodBias,
        ShadowVirtualSMRTRayCount,
        ShadowVirtualSMRTSamplesPerRay,
        ShadowVirtualSMRTSamplesPerRayLocal,
        // How far from the camera a swaying foliage instance still sways in the SHADOW passes (cm; UE
        // r.Shadow.Virtual.Cache.MaxMaterialPositionInvalidationRange, WPO Disable Distance's rule for the
        // casters): nearer, it is a mover (the movable layer of the VSM and of a CPU-walked cascade, a local
        // light's views redrawn); farther, its shadow is drawn in its rest pose with the still casters and
        // invalidates nothing (MeshRenderer::ShadowIsmInstances). The surface pass sways it at any distance.
        // 500..200000.
        ShadowWindAnimationDistance,
        // Shadows Stochastic (MegaLights, System::MegaLightsRenderer; UE r.MegaLights.*): the traced light samples
        // per sample pixel (each traced once; UE NumSamplesPerPixel), the denoiser's reconstruction kernel, taps
        // per side from the centre (ScreenSpaceDenoiser DiffuseIndirect and DirectSpecular), and the render pixels
        // per sample pixel, per side (UE r.MegaLights.DownsampleFactor: 2 = the samples at half resolution,
        // upsampled by the shading). 1..4, 1..3, 1..2.
        ShadowMegaLightsSamplesPerPixel,
        ShadowMegaLightsDenoiserRadius,
        ShadowMegaLightsDownsampleFactor,
        // The MegaLights translucency volume (System::MegaLightsVolumeRenderer; UE MegaLights' volume, sampled by
        // the forward and translucent surfaces): its froxel edge in render pixels (UE r.MegaLights.Volume's grid
        // cell, the fog grid's 16 px times DownsampleFactor), its depth slices over the light grid's near..far
        // (logarithmic), the traced light samples per froxel per frame (UE NumSamplesPerVoxel), and the history cap in
        // frames of its temporal accumulation (0 = none). 8..64, 16..128, 1..4, 0..30.
        ShadowMegaLightsVolumeTilePixels,
        ShadowMegaLightsVolumeSlices,
        ShadowMegaLightsVolumeSamples,
        ShadowMegaLightsVolumeMaxHistory,
        // The view's rain occlusion (Graphic/RainOcclusion.hpp, MeshRenderer::RainOcclusionPass): the top-down
        // map's texels per side (256..4096), its box's side and depth in world cm (1000..100000), and how far the
        // camera moves from the box's centre, in percent of the side, before the box is recentred and redrawn
        // (5..50). The map is also redrawn when a caster inside it changes.
        ShadowRainOcclusionMapSize,
        ShadowRainOcclusionExtent,
        ShadowRainOcclusionRefreshPercent,
        // Reflections ScreenSpace: the Reflections denoiser's reconstruction kernel, taps per side from the centre
        // (UE r.Reflections.Denoiser.ReconstructionSamples). 1..3
        ReflectionDenoiserRadius,
        // Reflections ScreenSpace/traced: the trace's pixels per side per traced texel (UE
        // r.Lumen.Reflections.DownsampleFactor). 1 = every pixel traced each frame; 2 = one pixel of each 2x2
        // block, rotating per frame, the denoiser's reconstruction and history filling the other three. 1..2
        ReflectionDownsampleFactor,
        // The DLSS preset of each DLSS mode (DLSSUpscaler: the mode its split selects reads its row). Values:
        // DlssPreset (CapabilityCatalog.hpp). Read only while DLSS runs.
        DlssPresetNative, // the 100 % mode (NVIDIA's DLAA)
        DlssPresetUltraQuality,
        DlssPresetQuality,
        DlssPresetBalanced,
        DlssPresetPerformance,
        DlssPresetUltraPerformance,
        // The Ray Reconstruction preset of each DLSS mode (DLSSUpscaler under
        // AntiAliasingMethod::DLSSRayReconstruction: the mode its split selects reads its row). Values:
        // DlssRRPreset (CapabilityCatalog.hpp). Read only while Ray Reconstruction runs.
        DlssRRPresetNative, // the 100 % mode
        DlssRRPresetUltraQuality,
        DlssRRPresetQuality,
        DlssRRPresetBalanced,
        DlssRRPresetPerformance,
        DlssRRPresetUltraPerformance,
        // TSR (Graphic::TemporalSuperResolution), UE's sg.AntiAliasingQuality rows of r.TSR.*. Read only while
        // TSR runs.
        TsrHistoryScreenPercentage,    // r.TSR.History.ScreenPercentage: history extent, % of output. 100..200
        TsrHistoryUpdateQuality,       // r.TSR.History.UpdateQuality: UpdateHistory shader variant. 0..3
        TsrShadingRejectionFlickering, // r.TSR.ShadingRejection.Flickering: flicker-tolerant rejection. 0/1
        TsrRejectionAntiAliasing,      // r.TSR.RejectionAntiAliasingQuality: spatial AA of rejected pixels. 0..2
        TsrReprojectionField,          // r.TSR.ReprojectionField: depth-anti-aliased reprojection + jacobian. 0/1
        TsrResurrection,               // r.TSR.Resurrection: resurrect disoccluded history from a kept frame. 0/1
        // FSR (Graphic::Fsr3Upscaler): the five accumulation keys of FidelityFX FSR 3.1.4
        // (ffx_fsr3upscaler.h FfxFsr3UpscalerConfigureKey), in thousandths (1000 = 1.0); the defaults are the
        // SDK's documented values (333 / -333 for its 1/3 / -1/3), except VelocityFactor 0 (see Scalability.cpp). Handed to ffxFsr3UpscalerSetConstant when the
        // view's context is created and when a value changes.
        // Read only while FSR runs.
        FsrVelocityFactor,            // FVELOCITYFACTOR: how much motion lowers accumulation. 0..1000
        FsrReactivenessScale,         // FREACTIVENESSSCALE: the reactive mask's weight. 0..4000
        FsrShadingChangeScale,        // FSHADINGCHANGESCALE: the reactiveness of FSR's own shading change. 0..4000
        FsrAccumulationAddedPerFrame, // FACCUMULATIONADDEDPERFRAME: accumulation added per frame after a
                                      // disocclusion or under the reactive mask. 0..1000
        FsrMinDisocclusionAccumulation, // FMINDISOCCLUSIONACCUMULATION: the accumulation a disoccluded pixel
                                        // starts from (negative: it adds from frame N+2). -1000..1000
        FsrJitterPhasePercent,          // FSR's jitter sequence length in percent of the SDK's phase count
                                        // (ffxFsr3UpscalerGetJitterPhaseCount, 8 at Native): 100 is FSR's own
                                        // sequence; more phases cover the pixel more finely before they repeat.
                                        // Read by Fsr3Upscaler::JitterSequenceLength. 100..800
        TextureMipBias,          // Textures: material texture LOD bias, 1/100 mip (UE r.Streaming.MipBias): added
                                 // to the view's MaterialMipBias and taken out of the streamed mip. 0..400
        TextureStreamingPoolMiB, // Textures: mip streaming pool budget (r.Streaming.PoolSize),
                                 // TextureService::UpdateStreaming
        TemporalAAQuality,       // AntiAliasing: the history kernel's quality of the TAA preset 0..2 (TAA and
                                 // TAAU resolve through the TSR chain: ReadTaaQuality reads it as
                                 // TsrQuality::HistoryUpdateQuality). Not AntiAliasing.Samples, MSAA-only.
        UpscalerSharpness,       // ResolutionScale: percent
        // GlobalIllumination: the budgets of the surface cache and the world radiance cache (GI-CACHE-IFACE,
        // Graphic/GlobalIllumination); the per-level values are UE's BaseScalability.ini
        // GlobalIlluminationQuality.
        SurfaceCacheAtlasSize,                  // texels per side of the surface cache atlases (UE
                                                // r.LumenScene.SurfaceCache.AtlasSize)
        SurfaceCacheCardTexelDensity,           // card texels per world unit, percent (UE
                                                // r.LumenScene.SurfaceCache.CardTexelDensityScale)
        SurfaceCacheCardMinResolution,          // smallest card side in texels (UE
                                                // r.LumenScene.SurfaceCache.CardMinResolution)
        SurfaceCacheCardMaxResolution,          // largest card side in texels (UE
                                                // r.LumenScene.SurfaceCache.CardMaxResolution)
        SurfaceCacheDirectLightingUpdateFactor, // 1/N of the card texels relit per frame (UE
                                                // r.LumenScene.DirectLighting.UpdateFactor)
        SurfaceCacheRadiosityUpdateFactor,      // 1/N of the card texels re-gathered per frame (UE
                                                // r.LumenScene.Radiosity.UpdateFactor)
        SurfaceCacheRadiosityProbeSpacing,      // card texels between radiosity probes (UE
                                                // r.LumenScene.Radiosity.ProbeSpacing)
        SurfaceCacheRadiosityProbeResolution,   // radiosity hemisphere probe side (UE
                                                // r.LumenScene.Radiosity.HemisphereProbeResolution)
        RadianceCacheProbeResolution,           // octahedral radiance texels per probe side (UE
                                                // r.Lumen.ScreenProbeGather.RadianceCache.ProbeResolution)
        RadianceCacheProbesPerFrame,            // probes traced per frame (UE
                                                // r.Lumen.ScreenProbeGather.RadianceCache.NumProbesToTraceBudget)
        HitLightingAllowed,                     // 0/1: a hardware-traced hit may be lit in place (UE
                                                // r.Lumen.HardwareRayTracing.HitLighting.Allowed)
        // The path tracer (GIMethod / ReflectionMethod PathTraced, System::PathTracer). UE r.PathTracing.*.
        PathTracingPathsPerFrame,    // paths traced per pixel per frame, 1..64 (UE traces one)
        PathTracingMaxBounces,       // bounces after the camera ray's hit, 0..64 (UE r.PathTracing.MaxBounces)
        PathTracingSamplesPerPixel,  // paths per pixel after which the view stops tracing, 1..65536 (UE
                                     // r.PathTracing.SamplesPerPixel: the image is converged and kept)
        PathTracingMaxPathIntensity, // the brightest one path's contribution may be, in exposed units (1 ~ the
                                     // image's white), 0 = no clamp, 0..65536 (UE r.PathTracing.MaxPathIntensity /
                                     // PostProcessSettings.PathTracingMaxPathIntensity, default 24)
        // What denoises the path-traced view (UE r.PathTracing.Denoiser): PathTracingDenoiserMethod
        // (CapabilityCatalog.hpp) - Off, ReLAX (System::PathTracer's own denoiser), RR (DLSS Ray Reconstruction,
        // the paths raw with their own guides), Auto (RR where offered, else ReLAX; never left in a resolved
        // quality), OIDN (ReLAX while the sum grows, Intel Open Image Denoise once it converged).
        PathTracingDenoiser,
        // 0/1: the ReLAX denoiser's anti-firefly (NRD ReLAX enableAntiFirefly, System::PathTracer "Denoise
        // AntiFirefly"): a lobe's luminance above its 3 x 3 neighbourhood is handed to that neighbourhood before
        // the a-trous, by at most two deviations of its mean (energy-conserving; the converged image is untouched)
        PathTracingDenoiserAntiFirefly,
        // What ends a path-traced path early: PathTracingRadianceCacheMethod (CapabilityCatalog.hpp) - Off, Nrc
        // (the neural radiance cache, System::PathTracer + Graphic::NeuralRadianceCache).
        PathTracingRadianceCache,
        // How the path tracer chooses the one light of each vertex (System::PathTracer::LightSampling): 0 = every
        // light by its estimate at the vertex (UE EstimateLight, O(lights) per vertex), 1 = the light grid (NVIDIA
        // RTXDI ReGIR: per-cell light reservoirs built each frame, a few resampled at the vertex). Both unbiased.
        PathTracingLightSampling,
        // GI SoftwareTraced / HardwareTraced screen probe layout, read by SceneRenderer::BeginScene into
        // ScreenProbeGatherInputs: the gather compiles its programs under it (ScreenProbeLayout, the shaders'
        // SP_DOWNSAMPLE_LOG2 / SP_TRACED_TEXELS permutation) and resizes its atlases on a change.
        ScreenProbeDownsample,         // screen pixels per probe side, 8 / 16 / 32 / 64 (UE
                                       // r.Lumen.ScreenProbeGather.DownsampleFactor)
        ScreenProbeTracedTexels,       // traced octahedral texels per probe side, 4..16 (UE
                                       // r.Lumen.ScreenProbeGather.TracingOctahedronResolution)
        IrradianceFieldProbesPerFrame, // ProbeVolume's radiance-cache probes traced per frame (UE
                                       // r.Lumen.IrradianceFieldGather.NumProbesToTraceBudget), read by
                                       // RadianceCache::MakeRadianceCacheInputs for GIMethod::ProbeVolume
        ReflectionsHitLighting,        // 0/1: HardwareTraced reflections run hit lighting - the ray
                                       // tracing pipeline with each hit surface's own material (UE
                                       // r.Lumen.Reflections.HardwareRayTracing.LightingMode = hit lighting)
        ScreenProbeAdaptiveAllocation, // adaptive screen probes per uniform one, percent (UE
                                       // r.Lumen.ScreenProbeGather.AdaptiveProbeAllocationFraction)
        ScreenProbeShortRangeAO,       // 0/1: the screen probe gather's own contact AO + bent normal (UE
                                       // r.Lumen.ScreenProbeGather.ShortRangeAO); 0 = SSAO occludes it
        ScreenProbeSparseStableRays,   // 0/1: a uniform screen probe whose tile's history is settled traces
                                       // half its texels a frame, a checkerboard alternating per frame, the
                                       // other half rebuilt from its traced neighbours (FPS-SP-NEAR); 0 = every
                                       // probe traces every texel
        // The screen probe gather's denoiser stages, read by SceneRenderer::BeginScene into
        // ScreenProbeGatherInputs (GI-FLICKER2):
        // the most frames a screen probe pixel's history holds, 1..64 (UE
        // r.Lumen.ScreenProbeGather.Temporal.MaxFramesAccumulated)
        ScreenProbeTemporalMaxFrames,
        // the largest fast update amount of the temporal filter, percent 0..100 (UE
        // r.Lumen.ScreenProbeGather.Temporal.MaxFastUpdateModeAmount x 100)
        ScreenProbeTemporalFastUpdatePercent,
        // 0/1: the probes' spatial filter passes run (UE filters its probes by setting, e.g.
        // r.Lumen.RadianceCache.SpatialFilterProbes); 0 = the filter reads the traced atlas as it is, and no
        // probe traces sparsely
        ScreenProbeSpatialFilter,
        ScreenProbeGatherMethod,       // the traced GI's final gather: ScreenProbeGatherMethod
                                       // (CapabilityCatalog.hpp) - ScreenProbes, or ReSTIR on the hardware
                                       // tracer (UE r.Lumen.ScreenProbeGather.ReSTIR)
        // GI ScreenSpace (System::SSGIRenderer::Settings, read by SceneRenderer::BeginScene; UE r.SSGI.Quality):
        GlobalIlluminationScreenSpaceRays,           // cosine rays per pixel, 1..32
        GlobalIlluminationScreenSpaceSteps,          // HZB walk iterations per ray, 8..128
        GlobalIlluminationScreenSpaceDenoiserRadius, // the diffuse denoiser's reconstruction taps per side, 1..3
        SurfaceCacheAsyncRadiosity,       // 0/1: the surface cache's radiosity trace + integration as compute on
                                          // the async compute queue (UE Lumen scene lighting on async); 0 = the
                                          // raster passes on the graphics queue (GPU-GI-CRITPATH A/B)
        ReflectionsTranslucentFrontLayer, // 0/1: the nearest translucent surface of a pixel writes its own
                                          // G-buffer and is reflected by the opaque surfaces' tracer and
                                          // denoiser; glass reads that reflection in place of the sky (UE
                                          // r.Lumen.TranslucencyReflections.FrontLayer.Enable)
        // What answers the glass's refraction, kTranslucencyRefractionMethodNames by value (index = the value of
        // System::TranslucencyRefractionMethod, RayTracedTranslucency.hpp): ScreenSpace = the scene copy bent on
        // screen, HardwareTraced = "Translucency: Ray Traced Refraction" (UE r.RayTracedTranslucency). Resolve
        // lowers HardwareTraced to ScreenSpace, with the reason, on a device that offers no ray tracing pipeline.
        TranslucencyRefraction,
        // "Translucency.RefractionMaxInterfaces", group Reflections, 1..8, Default 4 (the Epic value; Low to High
        // are 2 in Scalability.json): the dielectric interfaces a refraction ray follows before it gives up
        // (ShaderPush::RayTracedTranslucencyPush::MaxInterfaces; UE r.RayTracedTranslucency.MaxPrimaryHitEvents).
        TranslucencyRefractionMaxInterfaces,
        // "Translucency.RefractionComposite", group Reflections, 0/1, Default 1: 1 = the glass composites the
        // traced answer; 0 = the pass runs with the same rays and reads but answers "no trace" (a = 0), so the
        // glass bends the scene copy - the pass's cost and graph reads without its picture (the A/B of
        // NG-RT-REFRACTION3 D9 / D11). A number, no value names. ShaderPush::RayTracedTranslucencyPush::Composite.
        TranslucencyRefractionComposite,
        // Parallax occlusion mapping (Mesh/Surface/SurfaceParallax.glslh), through ViewFrame::Parallax and the
        // view block: march steps head-on and at grazing view, and the self-shadow steps toward the sun (0 = no
        // relief self-shadow).
        ShadingParallaxMinSteps,    // 1..64
        ShadingParallaxMaxSteps,    // 1..128
        ShadingParallaxShadowSteps, // 0..64
        // Particles (VFX-11; UE FNiagaraEmitterScalabilitySettings::SpawnCountScale and
        // the effect type's level, UE fx.Niagara.QualityLevel). Each view reports
        // them with its origin (VFXWorld::SubmitView, SceneRenderer::BeginScene); VFXWorld::Tick decides per
        // world.
        EffectsSpawnCountScalePercent, // births per spawn module x this / 100. 1..100
        // UE fx.Niagara.QualityLevel: which level of every VFX effect type (.dfxtype) this view reads - the
        // type, not this table, states MaxDistance and its own SpawnCountScale per level (VFXWorld::Tick).
        EffectsQualityLevel, // 0..4 = Low .. Cinematic
        // VFX-11e: the world's particle pool budget (UE Niagara's global budget, FNiagaraScalabilityManager): the
        // pool slots (emitter Capacity) every playing system of a world may hold together; over it, the least
        // significant systems are refused (their effect type's CullReaction). 0 = no budget.
        EffectsMaxWorldParticles, // 0..4194304
        // The view's TLAS (RayTracing::RayTracingSceneRenderer::SetTlasUpdatesBeforeRebuild): in-place updates in
        // a row before it is built again. An update refits the last build's tree and never re-sorts it, so a
        // moving scene's tree degrades until the next build; 0 = built every frame. A cost/quality knob of every
        // ray-traced method; in the GlobalIllumination group, whose tracer reads the TLAS most. 0..240
        GlobalIlluminationTlasUpdatesBeforeRebuild,
        // RT-FOLIAGE-LOD (UE: a static mesh's ray-tracing LOD / r.RayTracing.Geometry LOD bias, and WPO in ray
        // tracing - r.RayTracing.Geometry.SupportsWPO with its distance cutoff and the dynamic geometry budget;
        // RayTracing::RayTracingFoliageSettings). The error an ISM / foliage instance's RT-LOD may show, in
        // 1/10000 cm per cm of distance from the view (50 = 0.005, ~0.3 degrees); 0 = every instance traces LOD 0.
        // 0..1000
        GlobalIlluminationRayTracingLodError,
        // Swaying instances whose own BLAS is refit from the raster's wind per frame, all views together, nearest
        // first; the rest trace their rest pose. 0 = none. 0..4096
        GlobalIlluminationFoliageWindRefitBudget,
        // The distance (cm) past which a swaying instance traces its rest pose (the raster's casters past their
        // shadow wind distance cast the rest pose too). 0..100000
        GlobalIlluminationFoliageWindDistance,
        // VIRT-GEOM (UE r.Nanite.MaxPixelsPerEdge): the screen-space error, in TENTHS of a pixel, a
        // virtual-geometry cluster may show before the cluster cut refines below it
        // (VirtualGeometryRenderer::AddClusterCull's threshold, x the view's LOD scale). Lower = finer. 1..1000
        ViewDistanceVirtualGeometryMaxPixelsPerEdge,
        // VG-SW-RASTER (UE r.Nanite's SW raster, MinPixelsPerEdgeHW): 0/1, the main view's small virtual-geometry
        // clusters (MaxEdgeLength under kSwRasterMaxEdgePixels) drawn by the compute raster into the view's
        // visibility buffer (VirtualGeometryRenderer::AddSoftwareRaster) instead of the material cells. Needs the
        // visibility buffer (64-bit buffer atomics, the grass's GRASS-VIS path): without it every cluster is HW.
        VirtualGeometrySoftwareRaster,
        // 0/1: the view graph's AsyncCompute passes run on the device's compute queue family, overlapping the
        // graphics queue (UE r.RDG.AsyncCompute and the per-feature r.*.AsyncCompute). 0 = every pass records on
        // the graphics queue in AddPass order. Narrowed by the catalog: a device without a separate compute family
        // (or a portability device, CapabilityCatalog::AsyncCompute) resolves it to 0, said as a fallback. Read by
        // SceneRenderer::OnUpdate -> RDG::Builder::SetAsyncCompute.  Key "RenderPipeline.AsyncCompute": it is not
        // a quality level's choice (equal at every level, so no level of Scalability.json names it), only a
        // machine override; Effects owns it for the selector's listing because the passes it moves are particles,
        // clouds and the light grids.
        AsyncCompute,
        // Landscape grass (GRASS-DENSITY; UE sg.FoliageQuality -> grass.DensityScale, grass.CullDistanceScale),
        // read by GrassRenderer::SetQuality. DensityScalePercent scales every variety's Density (its grid cell
        // grows by 1 / sqrt(scale), so fewer cells are generated); CullDistanceScalePercent scales its Start and
        // End cull distances (and so where its distance thinning begins and where it ends). Percent, 10..100 and
        // 10..400.
        FoliageGrassDensityScalePercent,
        FoliageGrassCullDistanceScalePercent,
        // The blade LOD's screen size (GPU-FRAME-4; UE grass HISM: the instance's LOD by its screen size, GoT: far
        // blades fewer and wider), render pixels: a blade instance whose bounding radius projects below it is in
        // the far LOD - its coarsest strip, and half the field's blades over the band down to 1/sqrt(2) of it,
        // each twice as wide, so the field covers what it did; a mesh variety's instance (GPU-FRAME-6, UE
        // foliage.MinimumScreenSize) the same share by its own screen size, the dropped ones shrinking out (a mesh
        // survivor does not widen). Read by GrassRenderer::SetQuality -> PrepareVariety (GrassParamsGpu::Lod.z) ->
        // GrassFieldShare.glslh GrassFarLodShare (GrassBladeLodAt, GrassMeshFarLod), the one choice the GBuffer,
        // the masked depth prepass and every shadow cascade draw. 0 = no far LOD (the variety's own LOD levels
        // only).
        FoliageGrassLodScreenPixels,
        // Percent (FPS-GRASS-MESH-RASTER; UE foliage.LODDistanceScale / r.StaticMeshLODDistanceScale over the
        // grass HISM): a mesh grass instance's LOD level is selected at its true distance x this / 100, so 200
        // picks every coarser level of the field chain (Mesh::GetFieldLODScreenSizes) at half the distance: its
        // triangles stand 4x the pixels each, past the one 2x2 raster quad the automatic chain's density rule
        // (Geometry::kAutoLODPixelsPerTriangle) ends a level at. Only the level: the instance's distance cull,
        // far LOD and thinning read the true distance. Read by SceneRenderer::BeginScene ->
        // GrassRenderer::SetQuality -> PlanVariety (GrassParamsGpu::Lod.y) -> GrassCull.shader GrassMeshLevel,
        // and the small buckets' screen bound (PrepareVariety: VarietyGpu::PrepassBuckets). 25..400; 100 = the
        // chain as cooked.
        FoliageGrassMeshLodDistanceScalePercent,
        // Render pixels (FPS-GRASS-RASTER-COST; UE / Ghost of Tsushima grass: a blade's vertex count by its screen
        // size, the LOD of the curve): the projected height of a blade's curve one strip segment stands for. A
        // blade draws the coarsest strip level (each halves the segments) whose segments still stand at most this
        // tall on screen - on top of the variety's LodDistance rings, never finer than they are - and a blade
        // whose projected height falls below half a pixel is culled (it covers no sample). Read by SceneRenderer::
        // BeginScene -> GrassRenderer::SetQuality -> PlanVariety (GrassParamsGpu::Lod.x / y of a blade) ->
        // GrassCull.shader through GrassFieldShare.glslh GrassBladeCurveLevel, the one bucket the visibility
        // raster, the masked depth prepass, the G-buffer and every cascade draw. 0 = the rings alone. 0..64.
        FoliageGrassBladeSegmentPixels,
        // 0/1 (FPS-GRASS-HULL): a grass blade's raster strip spans only its card's cooked hull (the opaque part
        // of the card on the atlas, UE SubUV cutout) instead of the whole card. Read by SceneRenderer::BeginScene
        // -> GrassRenderer::SetQuality -> GrassRenderer::PrepareVariety (GrassBladeShapeGpu::HullTexels.z).
        FoliageGrassBladeCardHull,
        // Visibility samples a pixel of the grass coverage raster (GRASS-COVERAGE; C. Burns, W. Hunt, "The
        // Visibility Buffer", JCGT 2013): the grass is rasterised at this many samples a pixel and a pixel's colour
        // mixes its blades by the samples they own, so a blade narrower than a pixel does not jump between pixels
        // with no temporal method. Read by SceneRenderer::BeginScene -> GrassQuality::CoverageSamples ->
        // ClampGrassCoverageSamples (View/GrassCoverage.hpp: the largest of 8, 4, 2 not above it the device
        // rasterises). Memory: 8 bytes a render pixel per sample. 2..8.
        FoliageGrassCoverageSamples,
        // Which meshes the deferred path's early-Z pass draws before the G-buffer (UE r.EarlyZPass):
        // EarlyZPassMode (CapabilityCatalog.hpp) - Off, Masked, All. Read by SceneRenderer::OnUpdate ->
        // MeshRenderer::SetEarlyZPass
        // ("Deferred: Masked Depth Prepass", then "Deferred: GBuffer" EQUAL for what it drew). Key
        // "RenderPipeline.EarlyZPass": Masked at every level (a renderer choice, not a quality step: All costs a
        // depth-only draw per opaque mesh, more than the G-buffer overdraw it saves; a frame with a DBuffer decal
        // runs All whatever the value, SceneRenderer::OnUpdate), so only a machine override names it;
        // ViewDistance owns it for the selector's listing because the meshes it moves are the scene's geometry.
        EarlyZPass,
        // The deferred early-Z pass's LARGE OPAQUE OCCLUDERS under EarlyZPass Masked (UE
        // r.MinScreenRadiusForDepthPrepass, in thousandths: 30 = UE's 0.03): the GPU-driven opaque instances whose
        // bounds' screen radius (Geometry::BoundsScreenRadiusSquared's measure) reaches it write their depth in
        // "Deferred: Occluder Depth Prepass" before the masked prepass, so the grass and foliage they hide fail
        // early-Z before their clip runs; the G-buffer still draws them with their own depth test and write. 0 =
        // no occluder pass. Read by SceneRenderer::OnUpdate -> MeshRenderer::SetEarlyZOccluderScreenRadius. Key
        // "RenderPipeline.EarlyZOccluderScreenRadius": equal at every level (a cost choice that never moves a
        // texel: the depth it writes is the depth the G-buffer writes), so only a machine override names it.
        EarlyZOccluderScreenRadius,
        // 0/1: graph passes record on task workers (RDG-PARALLEL-3; UE r.RDG.ParallelExecute): a Graphics segment
        // of 24+ passes is cut into chunks of about 24 at render pass boundaries, each recorded into secondary
        // command buffers of its own and replayed in pass order (NeverParallel passes record inline). 0 = every
        // pass records on the calling thread: the same commands, for a byte-compare and as the rollback. Read by
        // SceneRenderer::OnUpdate -> RDG::Builder::SetParallelExecute. Key "RenderPipeline.ParallelExecute": equal
        // at every level (a CPU recording choice, not a quality step), so only a machine override names it.
        ParallelExecute,
        // 0/1: a view's pure setup runs as tasks on the workers (RENDER-PARALLEL-SETUP; UE RDG setup tasks,
        // FRDGBuilder::AddSetupTask): the grass varieties' plans and the deferred G-buffer and masked draw lists
        // are computed by index on Common::TaskGroup tasks, then applied on the render thread in fixed order. 0 =
        // every task runs inline in launch order: the same plans, for a byte-compare and as the rollback. Read by
        // SceneRenderer::OnUpdate; the Editor's `--parallel-setup <0|1>` overrides it for the session
        // (RenderConfig::ParallelSetupOverride). Key "RenderPipeline.ParallelSetup": equal at every level (a CPU
        // scheduling choice, not a quality step), so only a machine override names it.
        ParallelSetup,
        // 0/1: the view's hierarchical Z-buffers are built up to four mips per dispatch through group-shared
        // memory (GPU-TERRAIN-HZB; UE BuildHZB, AMD SPD: HZBSinglePass.shader). 0 = one dispatch per mip
        // (HZB.shader): the same texels bit for bit, for the A/B and as the rollback. Read by
        // SceneRenderer::OnUpdate -> HZBRenderer::SetSinglePass. Key "RenderPipeline.HZBSinglePass": equal at
        // every level (a GPU scheduling choice, not a quality step), so only a machine override names it.
        HZBSinglePass,
        // 0/1: the landscape's dice pool is kept across frames and re-evaluated only when a diced row, its maps
        // or their revisions change (GPU-TERRAIN-HZB; UE Landscape's persistent displaced geometry). 0 = the pool
        // is a transient evaluated every frame: the same vertices, for the A/B and as the rollback. Read by
        // SceneRenderer::OnUpdate -> TerrainRenderer::SetDicePoolCache. Key
        // "RenderPipeline.LandscapeDicePoolCache": equal at every level, so only a machine override names it.
        LandscapeDicePoolCache,
        // The landscape grass blades' shadow LOD bias (GPU-COST-20; UE r.Shadow LOD bias / grass shadow LOD): each
        // step draws a blade into every cascade as if the cascade's texel were twice as wide - a strip level
        // coarser and thinned as the camera thins at twice the distance. Read by SceneRenderer::BeginScene ->
        // MeshRenderer::SetFoliageShadowLodBias (MeshRenderer::BladeShadowSet). Steps, 0..3.
        ShadowFoliageLodBias,
        // Where the sun's cascades END when its shadow past them is the distance-field one (DF-SHADOWS; UE
        // DistanceFieldShadowing, r.Shadow.DistanceFieldShadowDistance): ViewMemory ShadowQualityOf takes
        // min(ShadowDistance, this) as ShadowQuality::MaxDistance for a view whose sun reads the DF mask, so the
        // same cascades cover only the near range and the far shadow is traced. Read by SceneRenderer::OnUpdate
        // -> RebudgetShadowsFor. Centimetres, 10 m .. 1 km.
        ShadowDistanceFieldCascadeDistance,
        // THE FAR SHADOW (WP-FAR-13; UE DirectionalLight FarShadowDistance, the far shadow cascade): how far from
        // the camera one more map past the cascades holds the static casters' shadow. ViewMemory ShadowQualityOf
        // -> ShadowQuality::FarDistance; 0 (or not past the cascades' distance) = none. Centimetres, 0 .. 4 km.
        ShadowFarDistance,
        // 0/1 (GPU-TILE-CLASSIFY; UE Substrate ClassificationTiles / r.TiledDeferredShading): the deferred
        // lighting's 8x8 tiles are classified from the G-buffer (sky, DefaultLit-only, mixed) and the direct and
        // composite passes draw only the tiles that hold geometry, a DefaultLit-only tile through the permutation
        // with the shading model folded. 0 = both passes draw the whole view (the A/B and the rollback); the
        // picture is the same. Read by SceneRenderer::AddFrameComposite. Key
        // "RenderPipeline.TileClassify": equal at every level, so only a machine override names it.
        RenderPipelineTileClassify,
        // 0/1: the cloud march's integration step grows with the ray's pixel footprint (GPU-CLOUD-STEPS; the
        // Frostbite / Hillaire footprint step on top of UE's StepT = L / SampleCount): past the distance where
        // one trace texel covers more than the fine step, a lit sample integrates over the texel's footprint,
        // never past the search stride (CloudFootprintStepKm, Common/CloudGeometry.glslh). 0 = the fixed fine
        // step of the 256-step schedule, for the A/B and as the rollback. Read by SceneRenderer::BeginScene ->
        // VolumetricCloudRenderer::SetCloudSettings. Key "Effects.CloudFootprintSteps": equal at every level (it
        // keeps the integral, it is not a quality step), so only a machine override names it.
        CloudFootprintSteps,
        // 0/1: the grass camera cull - its dispatch, the cull, the finalize and the camera's and cascades' draw
        // gathers - runs as one async compute segment (GPU-HZB-SPD; UE InstanceCulling / Nanite culling on the
        // async pipe): the graph forks it after the tile builds and joins it before the first pass that reads its
        // lists (the first grass draw). 0 = the same passes on the graphics queue, for the A/B and as the
        // rollback; RenderPipeline.AsyncCompute 0 or a device without a compute family demotes them anyway.
        // Read by SceneRenderer::OnUpdate -> GrassRenderer::SetCullAsync. Key "RenderPipeline.GrassCullAsync":
        // equal at every level (a GPU scheduling choice, not a quality step), so only a machine override names it.
        RenderPipelineGrassCullAsync,
        // 0/1: the landscape's camera dice cull ("Landscape: Dice Cull": the diced rows' ring cells by the
        // camera's frustum and last frame's HZB) runs as an async compute segment (FPS-TERRAIN-LOD; UE Nanite /
        // InstanceCulling on the async pipe): it reads only the dice pool's corner nodes, the CPU's uploads and
        // last frame's HZB, so the graph forks it after the dice pool and joins it before the terrain's first
        // raster (the depth prepass). 0 = the same pass on the graphics queue, for the A/B and as the rollback;
        // RenderPipeline.AsyncCompute 0 or a device without a compute family demotes it anyway. Read by
        // SceneRenderer::OnUpdate -> TerrainRenderer::AddDiceCullPass (DiceOcclusion::Async). Key
        // "RenderPipeline.LandscapeDiceCullAsync": equal at every level (a GPU scheduling choice, not a quality
        // step), so only a machine override names it.
        RenderPipelineLandscapeDiceCullAsync,
        // 0/1: GPU crash breadcrumbs (FPS-GPU-MARKER; UE r.GPUCrashDebugging + FGPUBreadcrumbs, NVIDIA Aftermath
        // markers): every render-graph pass writes its id into a host-visible word of its queue at its start and
        // at its end (VK_AMD_buffer_marker), so the [DeviceLost] report names, per queue, the last pass the GPU
        // started and the last it finished. 0 = no marker is recorded (zero cost). A device without the extension
        // has no breadcrumbs and says so once. Read by a QualityState listener (VulkanRendererAPI::Init) ->
        // DeviceLost::SetBreadcrumbsWanted -> VulkanRendererAPI::BeginRdgFrame. Key
        // "RenderPipeline.GpuCrashBreadcrumbs": equal at every level (a diagnostic, not a quality step), so only a
        // machine override names it.
        RenderPipelineGpuCrashBreadcrumbs,
        // The ceiling the Effects level puts on VolumetricCloudData::LightMarchLocalSamples: the SHORT sun ray a
        // lit cloud sample marches where the cloud shadow map supplies the far optical depth (Programs/Clouds/
        // CloudRaymarch.shader, CloudSelfShadowOpticalDepth; UE r.VolumetricCloud.ShadowSampleCountScale-style).
        // A ceiling and not a value: the GPU gets min( authored, this ), so an artist who authored fewer keeps
        // them on every level. 16 = ECS::kCloudLightMarchLocalMaxSamples, the identity (caps nothing). On the
        // squared quadrature over the 1 km short ray the first segment is 1 km / n^2: 4 = 62.5 m (half a map
        // texel, the least the map's 117 m texel still meets), 6 = 27.8 m, the authored 8 = 15.6 m. Read by
        // SceneRenderer::BeginScene -> VolumetricCloudRenderer::SetCloudSettings -> CloudSelfShadowPack. Key
        // "Effects.CloudLightLocalSamples".
        CloudLightLocalSamples,
        // 0/1: the view's grass blades and mesh grass rasterise ONCE into a 64-bit visibility buffer and their
        // material is resolved once per pixel (FPS-GRASS-VISBUF; UE 5 Nanite foliage), instead of the masked depth
        // prepass + the EQUAL G-buffer pass that rasterise them twice. The same G-buffer texel either way (one
        // writer, Mesh/Surface/GBufferOutputs.glslh): a cost, not a quality step. What a volume's
        // Core::GrassRasterPath::Scalability (its default) renders; a volume stating GBuffer / VisibilityBuffer
        // overrides it. Read by SceneRenderer::OnUpdate (m_GrassVisibilityBuffer). Key
        // "Foliage.GrassVisibilityBuffer": 1 at every level, so only a machine override names it (0 = the A/B and
        // the rollback).
        FoliageGrassVisibilityBuffer,
        // Landscape runtime virtual texture (UE r.VT.* under sg.TextureQuality, LANDSCAPE-RVT): the landscape
        // layer blend rendered into 128-texel pages of a virtual square over the queued tiles, sampled by
        // TerrainGBuffer. Read by SceneRenderer::OnUpdate -> TerrainRenderer::SetVirtualTextureQuality.
        LandscapeVirtualTextureSizeLog2,        // mip0 side of the virtual square in texels, log2. 12..17
        LandscapeVirtualTexturePoolPages,       // physical atlas side in pages (pool = side^2 pages). 8..64
        LandscapeVirtualTextureUpdatesPerFrame, // pages rendered per frame (r.VT.MaxUploadsPerFrame). 8..256
        // Impostor HLODs (IMPOSTORS-HLOD; UE: an HLOD layer's impostor batches switched by sg.ViewDistanceQuality,
        // r.HLOD.*): 1 = a far cell built by an Impostor layer draws its octahedral impostor cards, 0 = it draws
        // the same cell's source meshes instanced (the fallback the Impostor builder emits beside every card). The
        // HLOD switch picks the variant: Core::WorldStreamer::SetHLODVisible. Key "ViewDistance.HLODImpostors": 1
        // at every level, so only a machine override names it (0 = the A/B and the off switch). 0/1
        ViewDistanceHLODImpostors,
        // Percent (CINEMATIC-LOD; UE r.StaticMeshLODDistanceScale / r.SkeletalMeshLODDistanceScale): every mesh's
        // LOD level - static, skinned, and the skinned instance's animation side (SkinnedLodFeedback screen size)
        // - is selected at its true distance x this / 100, so 50 keeps each finer level out to twice the
        // distance (each level begins at half the screen size). Only the level: culling reads the true
        // distance. Read by SceneRenderer::BeginScene -> MeshRenderer::SetLODDistanceScale ->
        // MeshRenderer::LodView (Geometry::LODView::DistanceScale) -> Geometry::BoundsScreenRadiusSquared /
        // SelectLODsFromBounds. 25..400; 100 = the meshes' screen sizes as authored. Cinematic 50 (MeshLOD stays
        // 1 at every level: UE never forces LOD 0, MeshLOD 0 is a debug/machine override).
        ViewDistanceLODDistanceScalePercent,
        // 0/1: the water's caustics (WATER-CAUSTICS; UE's water caustics under sg.EffectsQuality): each frame the
        // sun is refracted through the drawn wave field onto the floor (Programs/Water/WaterCausticsSplat +
        // WaterCausticsResolve, a 512^2 map around the camera) and the deferred direct pass multiplies the sun on
        // the texels under a water body's surface by it (Common/WaterCaustics.glslh). 0 = no pass, and the
        // receiver's factor is exactly 1 (the frame without caustics, bit for bit). Read by
        // SceneRenderer::OnUpdate -> WaterCaustics::SetEnabled. Key "Effects.WaterCaustics": off at Low and
        // Medium.
        EffectsWaterCaustics,
        // WATER-RIVERS-FFT (UE has no FFT ocean; the tier follows sg.EffectsQuality as UE's r.Water.* do): the
        // ceiling of the water's wave source - an FFT wave set draws its Tessendorf cascades at FFT (Epic,
        // Cinematic) and its Gerstner generator below. Read by WaterRenderer::PrepareFrame. Values:
        // WaterWaveMethod
        EffectsWaterWaveMethod,
        // The side of one level of the water's foam map, texels (System::WaterRenderer::PrepareFoam, three levels
        // of 128 m / 512 m / 2 km). Key "Effects.WaterFoamSize": 512 below Epic's 1024.
        EffectsWaterFoamSize,
        // The water interaction field (WaterFoamSimulation: impacts and wakes stamped into the surface). 0 = no
        // pass. Key "Effects.WaterInteraction": off at Low.
        EffectsWaterInteraction,
        // The impact decal pool's capacity (NG-DECALS-MESH; UE: the spawned decals SpawnDecalAtLocation keeps,
        // r.Decal.FadeDurationScale's quality twin): the ring of records World.spawnDecal writes; a spawn into a
        // full ring replaces the oldest record. Read by ECS::DecalECSSystem::Update -> World::DecalImpactPool::
        // SetCapacity. 0 = no impact decals. 0..4096
        EffectsDecalImpactPoolSize,
        // Every authored draw / cull distance times this percent (UE r.ViewDistanceScale); the LOD is not touched
        // (that is ViewDistanceLODDistanceScalePercent). Read by SceneRenderer::BeginScene ->
        // MeshRenderer::SetDrawDistanceScale (Geometry::LODView::DrawDistance). 25..1000; 100 = as authored.
        ViewDistanceDrawDistanceScalePercent,
        // The landscape grid's allowed screen error, percent of one pixel. Read by
        // SceneRenderer::BeginScene -> TerrainRenderer::SetGridErrorPixels. 25..800; 100 = as authored.
        ViewDistanceLandscapeGridErrorPercent,
        // The share of a foliage type's instances drawn, percent, for types with FoliageType::EnableDensityScaling
        // (UE foliage.DensityScale + bEnableDensityScaling). Collision keeps every instance. Read by
        // ECS::MeshECSSystem (the instanced record). 0..100
        FoliageInstanceDensityScalePercent,
        // The volumetric clouds' cost (Graphic::CloudQualityOf): the ceiling on the component's light-march
        // samples (1..64), the cloud shadow map's side (percent of the component's, 25..100), and the
        // transmittance a view ray may stop at (1/1000, 0..500; 0 = march the whole layer).
        EffectsCloudLightMarchSamples,
        EffectsCloudShadowMapScalePercent,
        EffectsCloudStopTransmittanceMilli,
        Count
    };
    inline constexpr std::size_t kParameterCount = static_cast<std::size_t>( Parameter::Count );

    // EVERY VALUE IS AN int. Enums are stored by their underlying value, bools as 0/1, percentages as percent.
    // Rejected: std::variant<bool,int,float> — no parameter needs a float, a variant makes every override in
    // machine.json carry a type tag, and a float level boundary (0.7 vs 0.70001) is a fallback nobody can read.
    // The first parameter that needs a fraction states it in its unit (percent, per-mille) instead.
    using ParameterValue = int32_t;

    // Effects.CloudLightMarchSamples' Max: the volumetric cloud march's own sample array size
    // (ECS::kCloudLightMarchMaxSamples, which Graphic/Clouds/CloudQuality.hpp static_asserts equal to this).
    inline constexpr ParameterValue kCloudLightMarchSamplesMax = 64;

    // Translucency.Refraction's value names, index = System::TranslucencyRefractionMethod's value (the engine's
    // enum, RayTracedTranslucency.hpp; its pass's reader static_asserts the count when it lands).
    inline constexpr std::array<std::string_view, 2> kTranslucencyRefractionMethodNames{ "ScreenSpace",
                                                                                          "HardwareTraced" };

    // Which catalog list a parameter's values are checked against, if any.
    enum class CatalogList : int
    {
        None = 0, // a closed range in the spec is the whole truth (MeshLOD, TextureFilter)
        AntiAliasingMethods,
        MSAACounts,
        RenderScale,
        AnisotropyLevels,
        // PathTracingDenoiserMethod: RR needs DLSSRayReconstruction in AntiAliasingMethods; an RR the device does
        // not offer falls back to ReLAX ("not offered by this device"); Auto settles to RR or ReLAX, unreported.
        PathTracingDenoisers,
        // AsyncCompute (0/1): 1 needs CapabilityCatalog::AsyncCompute; a device without it resolves to 0
        // ("not offered by this device").
        AsyncCompute,
    };

    // WHO A PARAMETER IS SHOWN TO (SCAL-UX, owner 10-27 "too many switches"). Basic: what a game's graphics menu
    // offers a player (the method, the scale, the filter, the ceilings, the path tracer's budget). Advanced: an
    // internal cost knob (UE's r.* under sg.*) — tuned by the level, shown only in a selector's advanced section.
    enum class ParameterVisibility : int
    {
        Basic = 0,
        Advanced,
    };

    // ONE ROW PER PARAMETER, the single list every check is driven by: the JSON key, its group, its legal range
    // (before the device), which catalog list narrows it, its default and who it is shown to. The census in
    // ScalabilityContract asserts one row per enum value, in enum order, with unique keys.
    struct ParameterSpec
    {
        Parameter        Id;
        Group            Owner;
        std::string_view Key; // JSON / machine.json / console name, e.g. "AntiAliasing.Method"
        ParameterValue   Min;
        ParameterValue   Max;
        CatalogList      NarrowedBy;
        // WHO READS THE RESOLVED VALUE (file / system); never empty (static_assert in Scalability.cpp).
        std::string_view Reader;
        // THE VALUE AT A LEVEL THAT DOES NOT NAME THIS PARAMETER. Scalability.json lists, per level, only the
        // values that differ from it (a line restating it is refused), so a knob that is the same at every level
        // lives here once. Inside [Min, Max] (static_assert in Scalability.cpp). Set to the Epic value (SCAL-UX).
        ParameterValue      Default    = 0;
        ParameterVisibility Visibility = ParameterVisibility::Advanced;
        // THE LEGAL VALUES ARE THE POWERS OF TWO INSIDE [Min, Max], not every integer (a shader permutation keyed
        // by log2, e.g. GlobalIllumination.ScreenProbeDownsample's SP_DOWNSAMPLE_LOG2). The table refuses any
        // other value, Resolve lowers an override to the power of two below it (a Fallback, logged), and the
        // palette offers only these - otherwise "ScreenProbeDownsample 24" was offered and refused by the gather.
        bool PowersOfTwo = false;
    };
    // Whether @p value is a value @p spec can take: inside [Min, Max] and, for a PowersOfTwo spec, a power of two.
    [[nodiscard]] constexpr bool IsLegalValue( const ParameterSpec& spec, const ParameterValue value )
    {
        if ( value < spec.Min || value > spec.Max )
            return false;
        return !spec.PowersOfTwo || ( value > 0 && ( value & ( value - 1 ) ) == 0 );
    }
    [[nodiscard]] constexpr bool IsBasic( const ParameterSpec& spec )
    {
        return spec.Visibility == ParameterVisibility::Basic;
    }
    [[nodiscard]] std::span<const ParameterSpec> ParameterSpecs();
    [[nodiscard]] const ParameterSpec&           SpecOf( Parameter parameter );
    [[nodiscard]] std::string_view               GroupKey( Group group ); // "Shadows", "AntiAliasing", ...
    [[nodiscard]] std::string_view               LevelKey( Level level ); // "Low" ... "Cinematic"
    // The parameters shown to @p visibility (a menu: Basic; a selector's advanced section: Advanced).
    [[nodiscard]] std::vector<Parameter> ListedParameters( ParameterVisibility visibility );
    // The names a by-name parameter's values are written with (Scalability.json, a selector's combo), index =
    // value; empty for a numeric parameter.
    [[nodiscard]] std::span<const std::string_view> ParameterValueNames( Parameter parameter );

    // A full set of values, one per parameter, indexed by Parameter. Unset slots do not exist: the table loader
    // refuses a level that does not set every parameter of its group.
    // A level that does not name one fills it with the spec Default.
    using ParameterValues = std::array<ParameterValue, kParameterCount>;

    // ---- The data file (UE BaseScalability.ini) ----------------------------------------------------------
    //
    // `Editor/Resources/Config/Scalability.json`, shipped by the packager in its Config tree, read with the
    // engine's own Common/Json (no third-party parser). Shape:
    //
    //   { "Version": 4,
    //     "Groups": {
    //       "AntiAliasing": {
    //         "Low":       { "AntiAliasing.Method": "FXAA", ... },   // only what differs from the spec Default
    //         ...
    //         "Epic":      { },                                     // every parameter at its Default
    //         "Cinematic": { } }, ... },
    //     "Recommend": {
    //       "Thresholds": { "Shadows": [ 40, 110, 250 ] },   // index >= t[i] -> level i+1; never Cinematic
    //       "MinVideoMemoryMiB": { "Textures": [ 0, 2048, 4096, 6144, 8192 ] }, // per level; VRAM gate
    //       "DeviceClass": { "Unknown": 10, "Integrated": 15, "AppleUnified": 60, "Discrete": 80 } } }
    //
    // Enum values are written by name. Every error names its JSON path and all of them are reported together. The
    // table is DATA, not code: changing what "Medium shadows" means is a data edit, never a recompile.
    struct ScalabilityTable
    {
        uint32_t Version = 0;
        // Values[group][level] — only the slots of that group's parameters are meaningful; the rest are the
        // spec Default and never read (Resolve takes each parameter from its own group's level).
        std::array<std::array<ParameterValues, kLevelCount>, kGroupCount> Values{};
        // Recommend thresholds per group: kLevelCount - 2 ascending perf-index boundaries (Low|Medium|High|Epic).
        std::array<std::array<float, kLevelCount - 2>, kGroupCount> RecommendThresholds{};

        // Recommend.MinVideoMemoryMiB: per group, per level, the device-local memory a level needs (0 = none).
        // RecommendLevels never recommends a level the machine's VideoMemory does not reach.
        std::array<std::array<uint32_t, kLevelCount>, kGroupCount> MinVideoMemoryMiB{};
        // Recommend.DeviceClass: the stand-in perf index per DeviceClass, used when the benchmark cannot time.
        std::array<float, 4> DeviceClassPerfIndex{};

        // PURE. Refuses, naming file position and the offending key/value, on: unknown group, level or parameter
        // key; a parameter listed under a group that does not own it; a level missing for a group that has
        // parameters; a value that restates the parameter's spec Default; a value outside the spec range; an enum
        // name that is not a value; a group WITHOUT parameters given levels (dead group); thresholds not strictly
        // ascending; a DeviceClass entry missing. Every error found, not the first.
        [[nodiscard]] static Common::ResultStr<ScalabilityTable> Parse( std::string_view jsonText );

        [[nodiscard]] ParameterValue ValueAt( Parameter parameter, Level level ) const;
    };

    // ---- The persisted choice (machine.json, MachineSettings::Quality) ----------------------------------

    // A player's/developer's value for ONE parameter that sits on top of its group's level (UE: setting a CVar
    // after sg.* applied it). Keyed by the spec Key, not the enum index, so reordering the enum never moves a
    // stored override.
    struct ParameterOverride
    {
        std::string    Key;
        ParameterValue Value = 0;

        bool operator==( const ParameterOverride& ) const = default;
    };

    // THE RECOMMENDED TEMPORAL UPSCALER (RecommendUpscaler, RecommendedQuality.hpp): the overrides
    // QualityState::ApplyRecommended adds to the benchmark's levels, and why. Empty Overrides = the table's
    // AntiAliasing level stands. Reason is the host's log line: the architecture, the target and the rule.
    struct UpscalerRecommendation
    {
        std::vector<ParameterOverride> Overrides;
        std::string                    Reason;

        bool operator==( const UpscalerRecommendation& ) const = default;
    };

    // One level per group, PERSISTED BY GROUP NAME (machine.json: {"Textures": "High", ...}), the way UE keys
    // sg.TextureQuality & co. and the way ParameterOverride keys its parameter: a group added to or moved in the
    // enum never shifts what a file says about the others. In memory it is indexed by Group. Its JSON form is
    // MachineSettings.hpp's rfl::Reflector<GroupLevels>: an unknown group name or a missing group refuses the
    // read (the machine.json loader screens both first: unknown = ERROR, missing = WARN + the group's start
    // level; the former positional list is migrated there and the file rewritten).
    struct GroupLevels : std::array<Level, kGroupCount>
    {
        GroupLevels() : std::array<Level, kGroupCount>{}
        {
        }
        GroupLevels( const std::array<Level, kGroupCount>& levels ) // NOLINT(google-explicit-constructor)
             : std::array<Level, kGroupCount>( levels )
        {
        }
    };

    struct QualitySelection
    {
        GroupLevels                    Levels; // per group; the UI's "Custom" is a group with an override
        std::vector<ParameterOverride> Overrides;

        bool operator==( const QualitySelection& ) const = default;
    };

    // ---- Resolution: the selection against the table and the device ------------------------------------

    // One value that does not run as asked, and why. Reason is a static string ("not offered by this device",
    // "the upscaler anti-aliases below 100 %", ...); FormatFallback renders the log line.
    struct Fallback
    {
        Parameter        Id;
        ParameterValue   Requested = 0;
        ParameterValue   Effective = 0;
        std::string_view Reason;

        bool operator==( const Fallback& ) const = default;
    };

    // How axis 2 renders this frame.
    enum class ScaleMode : int
    {
        Upscale,     // RenderScalePercent < 100: the method's pass (UpscalerForScale, never None) reconstructs
        Native,      // == 100
        Supersample, // > 100: SSAA, fixed downsample filter; UpscalerForScale None
    };

    // WHAT EVERY RENDERER READS. The only product of the scalability system the renderer may see.
    struct ResolvedQuality
    {
        ParameterValues       Values{};  // effective value per parameter, after table, overrides and catalog
        std::vector<Fallback> Fallbacks; // every value that differs from the request, in Parameter order
        ScaleMode             Scale      = ScaleMode::Native;
        uint64_t              Generation = 0; // bumped by every Apply that changed Values; renderers compare it
        // Per parameter: a ParameterOverride replaced the group level's value (Resolve step 2). For the three
        // *.Method parameters this is the user's explicit choice: it REPLACES the view's PostProcessSettings
        // request (UE: r.DynamicGlobalIlluminationMethod set by hand) instead of only capping it the way a level
        // does (ResolveRenderMethods).
        std::array<bool, kParameterCount> Overridden{};

        template <typename T>
        [[nodiscard]] T As( Parameter parameter ) const
        {
            return static_cast<T>( Values[static_cast<std::size_t>( parameter )] );
        }

        bool operator==( const ResolvedQuality& ) const = default;
    };

    // THE RULES OF RESOLUTION, in order, and the reason each one writes:
    //   1. Every parameter takes its group's level value from the table.
    //   2. An override replaces it and marks it Overridden (an override whose Key no spec has is dropped and
    //      reported — the file came from a newer build; it stays in machine.json through the UnknownKeys
    //      carrier, not here).
    //   3. A value outside its spec range is clamped ("outside the parameter's range").
    //   4. A value its catalog list does not offer walks DOWN the list to the nearest offered value below it;
    //      if none, the list's front ("not offered by this device"). MSAACounts/AnisotropyLevels: largest offered
    //      <= requested. AA methods: DLSSRayReconstruction -> DLSS where offered, else TSR; FSR / DLSS / XeSS /
    //      MetalFX -> TSR (always offered; TAA if a catalog lacks it); MSAA -> FXAA.
    //   5. Axis coupling — two rules only, every temporal method is valid at any percent <= 100:
    //      RenderScale > 100 and a vendor method or TSR -> TAA, the reason naming the method ("DLSS does not run
    //      above 100 %", SupersampleRefusal); AntiAliasingMethod MSAA with RenderScale != 100 -> FXAA ("MSAA
    //      renders at native scale only"). The reconstruction pass is not a parameter: UpscalerForScale.
    //   6. The render-path rule of MachineSettings' EffectiveAntiAliasing table (MSAA on a path that cannot
    //      multisample) is NOT here: it is per path, and stays a pure function of (ResolvedQuality, path) —
    //      ResolveAntiAliasingForPath below.
    // PURE: no log, no globals. Apply() logs.
    [[nodiscard]] ResolvedQuality Resolve( const QualitySelection& selection, const ScalabilityTable& table,
                                           const CapabilityCatalog& catalog );

    // TAA, TSR and the vendor methods: the methods with a history, which reconstruct the output themselves at
    // any render scale <= 100 %.
    [[nodiscard]] bool IsTemporalAntiAliasing( AntiAliasingMethod method );

    // FSR, DLSS, DLSSRayReconstruction, XeSS, MetalFX: a third-party network (UE: an upscaler plugin).
    [[nodiscard]] bool IsVendorTemporalMethod( AntiAliasingMethod method );

    // Why @p method does not run on a supersampled (> 100 %) frame — the vendor networks take no input larger than
    // their output, and TSR reconstructs at or below output size — or empty when it does (TAA, the post AA
    // methods, MSAA whose own rule is separate). The Fallback reason of Resolve step 5.
    [[nodiscard]] std::string_view SupersampleRefusal( AntiAliasingMethod method );

    // THE RECONSTRUCTION PASS of (method, percent), the one place it is derived (Resolve's game setting and the
    // renderer's per-view resolution of an editor viewport's Screen Percentage both ask it, so they cannot
    // disagree). Total: a temporal method at <= 100 % is its own pass (TAA: None at 100 %, TAAU below; TSR, FSR,
    // DLSS, DLSSRayReconstruction, XeSS, MetalFX: the pass of that name at any percent <= 100); a method without
    // history (None / FXAA / SMAA / MSAA) below 100 % is brought to the output by Spatial; above 100 % nothing
    // reconstructs (None: the supersample resolve). Resolve has already refused the methods that cannot run there.
    [[nodiscard]] Upscaler UpscalerForScale( AntiAliasingMethod method, int percent );

    // Per-path AA: what the scene framebuffer and the post pass run on a path that can / cannot multisample.
    struct PathAntiAliasing
    {
        AntiAliasingMethod Method      = AntiAliasingMethod::FXAA;
        int                Samples     = 1;
        AntiAliasingMethod PostProcess = AntiAliasingMethod::FXAA; // None under MSAA and under temporal methods
        std::string_view   Reason; // empty when the path runs the resolved method unchanged

        bool operator==( const PathAntiAliasing& ) const = default;
    };
    [[nodiscard]] PathAntiAliasing ResolveAntiAliasingForPath( const ResolvedQuality& resolved,
                                                               bool                   pathSupportsMSAA );

    // "[Scalability] AntiAliasing.Method: DLSS -> TSR (not offered by this device)"
    [[nodiscard]] std::string FormatFallback( const Fallback& fallback );

    // ---- Menu presets: one entry of a game's AA menu, decomposed into the two axes -----------------------
    struct AntiAliasingPreset
    {
        std::string_view   Key; // "DLSS.Quality", "FSR.Native", "Native.TAA", "MSAA.4x", "SSAA.150", ...
        AntiAliasingMethod Method             = AntiAliasingMethod::TAA;
        int                Samples            = 1;
        int                RenderScalePercent = 100;
    };
    // The engine's preset list (UE's DLSS/FSR mode names: Quality 67 %, Balanced 58 %, Performance 50 %).
    [[nodiscard]] std::span<const AntiAliasingPreset> AntiAliasingPresets();
    // The presets this device can run unchanged — what a menu lists. A preset that would resolve with a
    // fallback is not offered (a menu entry that silently becomes another one is a dead setting).
    [[nodiscard]] std::vector<AntiAliasingPreset> OfferedPresets( const CapabilityCatalog& catalog );
    // The preset as three overrides (AntiAliasing.Method, .Samples, Resolution.Percent).
    [[nodiscard]] std::vector<ParameterOverride> Decompose( const AntiAliasingPreset& preset );

    // ---- THE ONE APPLY POINT, and the game-facing API ----------------------------------------------------
    //
    // UE's Scalability::SetQualityLevels. Process-wide like MachineSettings::Get(): one machine, one quality.
    // The editor panel, the palette, the game's menu (Lua binding) and the console all call these and nothing
    // else; nobody writes MachineSettings::Quality directly.
    class QualityState
    {
    public:
        // Once, after the device exists (the catalog) and machine.json is loaded (the selection). The table is
        // parsed by the host from Scalability.json; a parse failure stops the host — there is no built-in table to
        // fall back to (a second copy of the levels in code would be the two-sources defect).
        //
        // `save` persists a selection (the host's machine.json writer); Apply calls it after publishing. Injected
        // so the one apply point does not depend on how the host stores machine settings, and so tests mock it.
        using Saver = Common::BoolResultStr ( * )( const QualitySelection& selection );
        static void Initialize( ScalabilityTable table, CapabilityCatalog catalog, QualitySelection saved,
                                Saver save );
        // Initialize has run: Selection() is the machine's, not the empty default before it.
        [[nodiscard]] static bool Initialized();
        // An UNATTENDED run (a scenario, a capture: Editor::IsUnattendedSession) changes the quality of THIS
        // PROCESS only; the Saver is not called. UE: a cvar set by -ExecCmds or an automation test lives in the
        // process and never reaches GameUserSettings.ini. Without this, one scenario's
        // "GlobalIllumination.Method Off" became the machine's ceiling for every later run (Overrides cap all
        // scenes). Called by the host right after Initialize; `why` names the run in the log.
        static void KeepInSession( std::string_view why );
        // A device loss / new device: same selection, new catalog -> re-resolve, report what changed.
        static void ReplaceCatalog( CapabilityCatalog catalog );

        // What Apply reports: the new fallbacks (each logged once, here — the only place a quality fallback is
        // logged) and whether machine.json now holds the selection.
        struct ApplyReport
        {
            std::vector<Fallback> NewFallbacks; // fallbacks not present in the previous resolution
            bool                  ValuesChanged = false;
            bool                  Saved         = false;
            bool                  SessionOnly   = false; // KeepInSession: applied, deliberately not saved
            // The change is where the caller asked: on disk, or (an unattended run) in this process by design.
            [[nodiscard]] bool Kept() const noexcept
            {
                return Saved || SessionOnly;
            }
            std::string_view      Refused; // non-empty: nothing was applied, and why (logged at ERROR)
        };
        // THE apply point: resolve, log each NEW fallback once, publish ResolvedQuality (Generation + 1 when
        // values changed), notify listeners, save machine.json. Every setter below is this with an edited
        // selection.
        static ApplyReport Apply( const QualitySelection& selection );

        static ApplyReport SetGroupLevel( Group group,
                                          Level level ); // drops that group's overrides (UE behaviour)
        // Several groups in ONE apply (one resolve, one publish, one save) — UE's Scalability::SetQualityLevels
        // without bForce, which a game's ApplySettings calls at start and on every menu change: a group whose level
        // CHANGES drops its overrides (as SetGroupLevel); a group already at the asked level is left as it is, its
        // overrides kept, so re-applying the same settings on every start does not wipe a tuned group.
        struct GroupLevel
        {
            Group Of = Group::Textures;
            Level To = Level::High;
        };
        static ApplyReport SetGroupLevels( std::span<const GroupLevel> levels );
        static ApplyReport SetAllGroups( Level level );  // a menu's "Overall quality"; drops all overrides
        static ApplyReport SetOverride( Parameter parameter, ParameterValue value );
        static ApplyReport ClearOverride( Parameter parameter );
        static ApplyReport ApplyPreset( const AntiAliasingPreset& preset ); // Decompose + overrides
        static ApplyReport ApplyRecommended( const std::array<Level, kGroupCount>& levels ); // benchmark result
        // The host's upscaler recommendation for this device and display (QualityBoot, RecommendUpscaler):
        // ApplyRecommended adds its overrides to the levels. Never set = the levels alone.
        static void SetUpscalerRecommendation( UpscalerRecommendation recommendation );

        [[nodiscard]] static const QualitySelection&  Selection();
        [[nodiscard]] static const ResolvedQuality&   Resolved();
        [[nodiscard]] static const CapabilityCatalog& Catalog();
        [[nodiscard]] static const ScalabilityTable&  Table();

        // Renderers and the sampler push subscribe; called on the main thread inside Apply, after publishing.
        using Listener = void ( * )( const ResolvedQuality& resolved, void* user );
        static void Subscribe( Listener listener, void* user );
        static void Unsubscribe( Listener listener, void* user );
    };
} // namespace Common::Scalability
