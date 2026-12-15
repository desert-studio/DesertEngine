#pragma once

#include <Engine/Graphic/GlobalIllumination/GILayout.hpp>
#include <Common/Core/DevInstruments.hpp>
#include <Common/Core/ResultStr.hpp>
#include <Engine/Graphic/GlobalIllumination/GITracing.hpp>
#include <Engine/Graphic/GlobalIllumination/ReSTIRGather.hpp>
#include <Engine/Graphic/GlobalIllumination/WorldRadianceCache.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGResources.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <memory>
#include <optional>

// THE SCREEN PROBE GATHER (GI-FINAL-GATHER) — the final gather of the traced GI methods, ported from UE Lumen's
// LumenScreenProbeGather.cpp / LumenScreenProbeTracing.usf / LumenScreenProbeFiltering.usf /
// LumenScreenProbeGather.usf / LumenScreenSpaceBentNormal.usf / LumenScreenProbeGatherTemporal.usf. Sixteen
// compute passes a frame, eleven when the denoiser is skipped (Programs/GlobalIllumination/ScreenProbe*.shader;
// the GPU records are Common/ScreenProbes.glslh):
//   Place ×3   a uniform probe in every 16-pixel tile, at the frame's jitter (UE GetScreenTileJitter: Hammersley
//              over 8 frames), then adaptive probes on the 8 and 4 pixel grids at the same jitter wherever the
//              probes already placed cannot interpolate the pixel (UE ScreenProbeAdaptivePlacementCS), up to the
//              scalability's share of the uniform count (GlobalIllumination.AdaptiveProbeAllocationPercent, UE
//              r.Lumen.ScreenProbeGather.AdaptiveProbeAllocationFraction: 100 % at Epic, 50 % below). An adaptive
//              probe is listed under the uniform tile it falls in (UE ScreenTileAdaptiveProbeHeader / Indices),
//              and a pixel whose uniform corner misses it takes the best adaptive probe of that corner's tile (UE
//              CalculateUpsampleInterpolationWeights).
//   Trace ×5   8x8 rays per probe, in UE's passes (LumenScreenProbeTracing.cpp TraceScreenProbes): the SCREEN over
//              the view's HZB, a hit returning last frame's lit scene (ScreenProbeTraceScreenTexturesCS); the rays
//              it left open listed densely with their indirect arguments by the pass that left them (UE
//              ScreenProbeCompactTracesCS folded into the legs, no pass rescans the rays: THE LEGS' LISTS,
//              Common/ScreenProbeTracing.glslh);
//              from where the screen left off, the GI ray contract's NEAR field over that list (TracerVariant /
//              DeclareTracerReads: the passes name no tracer resource; software: the mesh SDFs of the view's
//              near-field froxel grid, ScreenProbeTraceMeshSDFsCS over LumenMeshSDFCulling's grid,
//              GlobalDistanceField::AddNearFieldCullPasses); every ray still without a hit listed again; its
//              FAR field (software: the global field) out to the world radiance cache's minimum trace distance,
//              past which the cache's radiance answers (RadianceCacheRadianceAt; ScreenProbeTraceVoxelsCS). The
//              legs hand one another each ray's state in a trace hit buffer (Common/ScreenProbeTracing.glslh).
//   Disocclusion  per probe: the share of its tile's pixels whose history holds few frames (UE
//              SpatialFilter.DisocclusionMaxFrames / DisocclusionFraction): the spatial filter relaxes there.
//   SpatialFilter ×3  the probes' radiance filtered across neighbouring probes (UE
//   ScreenProbeFilterGatherTracesCS,
//              SpatialFilterNumPasses): weighted by the plane distance and the hit angle seen from the probe.
//   Filter     the filtered radiance with its border (rough reflections) and its second-order SH irradiance
//              (diffuse); the irradiance from behind the probe's surface, read from the world radiance cache at -N
//              (a hemisphere probe holds nothing there).
//   ShortRangeAO  per pixel: a bent normal and its AO from four cosine rays marched through the scene depth over
//              2 % of the screen (UE ScreenSpaceShortRangeAOCS, r.Lumen.ScreenProbeGather.ShortRangeAO): the
//              occluders between the pixel and its probes, a tile away, which the probes cannot see; blended
//              with the view's AO history (ScreenProbeGatherHistory, reprojected through the history taps,
//              1 / (1 + frames) like the diffuse), whose current texture the integrates read.
//   Integrate  per pixel: the four uniform corners by plane and normal, each missed corner replaced by its
//              tile's best adaptive probe; diffuse from the SH at the bent normal times the short-range AO, rough
//              specular from GGX samples of the probes' radiance each weighted by its visibility in the bent cone
//              (UE CalculateSpecularOcclusion). The composite therefore applies no SSAO to the gather (UE
//              r.Lumen.DiffuseIndirect.SSAO 0). Only a pixel no probe holds after all that (the adaptive budget
//              spent) reads the world radiance cache.
//   Temporal   per pixel: the integrated diffuse, rough specular and backface diffuse blended with the view's
//              history (SceneViewState ScreenProbeGatherHistory, UE FScreenProbeGatherTemporalState) reprojected
//              by the velocity, each bilinear tap kept by a depth and a normal test, by 1 / (1 + frames
//              accumulated) up to ten (UE ScreenProbeTemporalReprojectionCS): a disoccluded pixel restarts and
//              converges in a few frames. A camera cut, a teleport or a resize is the view's HistoryReset: no tap
//              is kept. Run by the integrate itself (FPS-SP-INTEGRATE: each pixel's blend in the thread that
//              integrated it, the uncovered pass's pixels read back from its outputs), not as its own pass.
//              THE REST CYCLE (GRASS-GI-STILL): in a view without jitter nothing after the gather integrates
//              what the running blend leaves over, so the filter is the last integrator of its signal and holds
//              the view's rest cycle (ViewFrame.hpp RestCycleOf, handed over by the view's history set,
//              ScreenProbeGatherHistory::Cycle, into ScreenProbeParamsPayload::Temporal.zw): a pixel at rest sums
//              one whole cycle of noise phases, writes their exact mean into its history at the cycle's close and
//              keeps that texel unchanged until the next close (Common/TemporalAntiFlicker.glslh THE CYCLE
//              ACCUMULATOR, the rule the temporal chain keeps for jittered views). The cycle's sums and bounds are
//              four more textures of the view's set; a view with a temporal method has no rest cycle (its chain
//              holds the rest), and its cycle textures are 1x1 placeholders the filter never reads.
// THE DENOISER (Disocclusion, SpatialFilter, Temporal) runs unless ScreenProbeGatherInputs::Denoise is false: a
// temporal method that denoises the raw signals itself (DLSS Ray Reconstruction) takes the integrate's output.
// The deferred composite reads the two results per pixel (one fetch each) in place of the sky's diffuse
// irradiance and prefiltered radiance: no surface of a traced method reads the sky cube.
//
// WHERE THIS DIFFERS FROM UE (for the owner):
//   * The probe is a hemi-octahedron around its pixel's normal, not a world-space full octahedron: every ray
//     leaves the surface (UE spends the lower half on BRDF importance sampling). Neighbours meet by direction,
//     each in its own frame, in the filter and the integrate.
//   * A screen hit is reprojected by the camera only (UE GetHistoryScreenPosition); UE also rejects it against
//     last frame's depth (HistorySceneDepth), which the view does not keep.
//   * Irradiance SH per probe rather than UE's default octahedral irradiance: nine coefficients, one evaluation
//     per probe and pixel.
//   * Smooth surfaces read the probes' radiance too (UE traces them separately in Lumen Reflections): until a
//     reflection tracer exists, a smooth floor in a closed room reflects the room's light, not the sky cube.
namespace Desert::Graphic
{
    class Image;
    class Image2D;
    class Shader;
    class ComputePipeline;
    class ScreenProbeGatherHistory; // Graphic/View/SceneViewState.hpp
} // namespace Desert::Graphic

namespace Desert::Graphic::GlobalIllumination
{
    // UE r.Lumen.ScreenProbeGather.MaxRayIntensity (40): the largest component a traced screen probe ray may
    // carry, in the view's pre-exposed units (UE ClampMaxRayIntensity: MaxRayIntensity * View.OneOverPreExposure).
    // One over-bright ray (a sun-lit hit lit through a bad card or a far-field surface rebuilt inside a lit wall)
    // is otherwise spread by the probe filter over the probe's whole hemisphere and every pixel that probe lights
    // (FPS-GLOW-ROOT: the red-orange ball in the grass of FIELD-BARN t0).
    inline constexpr float kScreenProbeMaxRayIntensity = 40.0f;

    // ScreenProbeParamsPayload::Atlas.z carries no flag (0): what a frame has is a program permutation, never a
    // bit a shader tests - the view's history (Program::Integrate*TemporalNoHistory, the ReSTIR gather's
    // Program::TemporalNoHistory), the screen walk and the sparse stable probes (ScreenProbeGather::
    // TraceScreenProgram), the short-range AO (ScreenProbeGather::IntegrateProgram, SP_SHORT_RANGE_AO).

    // The probe layout of an extent (pure; Common/ScreenProbes.glslh computes the same on the GPU).
    struct ScreenProbeLayout
    {
        // The narrowest atlas row, in probes; MakeScreenProbeLayout widens it until the atlas height fits the
        // device's image limit (AtlasProbesRow).
        static constexpr uint32_t kMinAtlasProbesRow = 128;
        static constexpr uint32_t kSHCoefficients  = 9;
        // The coefficients' rgb packed as 27 floats in this many vec4 per probe (ScreenProbes.glslh
        // SP_SH_PACKED_VEC4).
        static constexpr uint32_t kSHPackedVec4    = ( kSHCoefficients * 3 + 3 ) / 4;
        static constexpr uint32_t kMaxLevels       = 5; // 64 px: uniform + adaptive 32, 16, 8, 4

        // UE r.Lumen.ScreenProbeGather.DownsampleFactor (Scalability GlobalIllumination.ScreenProbeDownsample):
        // 8, 16, 32 or 64 pixels a uniform probe side; the shaders' SP_DOWNSAMPLE (ScreenProbeLayoutDefines).
        uint32_t Downsample = 16;
        // Uniform + adaptive levels down to 4 px (UE AdaptiveProbeMinDownsampleFactor 4): log2(Downsample) - 1.
        uint32_t Levels = 3;
        // The adaptive positions one uniform tile holds, the coarser levels' skipped (UE
        // `any((DispatchThreadId.xy & 0x1) != 0)`): (Downsample / 4)² - 1, 15 at 16 px.
        uint32_t AdaptivePerTile = 15;
        // UE r.Lumen.ScreenProbeGather.TracingOctahedronResolution (Scalability
        // GlobalIllumination.ScreenProbeTracedTexels), 4..16: the shaders' SP_RES.
        uint32_t TracedTexels = 8;

        glm::uvec2 Grid{ 0u }; // level-0 tiles
        uint32_t   UniformProbes  = 0;
        uint32_t   AdaptiveProbes = 0; // the budget
        // 1 (the adaptive count) + the uniform grid + per uniform tile: one adaptive count per adaptive level and
        // AdaptivePerTile adaptive probe slots (Common/ScreenProbes.glslh SPTileHeader / SPTileSlot).
        uint32_t   IndexEntries   = 0;
        // Probes a traced / filtered atlas row (the shaders' screenProbeParams.atlas.x) and the rows: at least
        // kMinAtlasProbesRow, widened so AtlasRows * (TracedTexels + 2) fits the device's 2D image limit.
        uint32_t   AtlasProbesRow = kMinAtlasProbesRow;
        uint32_t   AtlasRows      = 0;

        [[nodiscard]] uint32_t Probes() const
        {
            return UniformProbes + AdaptiveProbes;
        }
    };

    // Whether @p downsample / @p tracedTexels are a layout the shaders compile (SP_DOWNSAMPLE_LOG2 3..6,
    // SP_TRACED_TEXELS 4..16 in Common/ScreenProbes.glslh).
    [[nodiscard]] constexpr bool ScreenProbeLayoutSupported( const uint32_t downsample, const uint32_t tracedTexels )
    {
        return ( downsample == 8u || downsample == 16u || downsample == 32u || downsample == 64u ) &&
               tracedTexels >= 4u && tracedTexels <= 16u;
    }

    // @p adaptivePercent: adaptive probes per uniform probe, percent (Scalability
    // GlobalIllumination.AdaptiveProbeAllocationPercent, UE AdaptiveProbeAllocationFraction x 100);
    // @p downsample / @p tracedTexels: ScreenProbeLayoutSupported; @p maxImageDimension: the device's
    // maxImageDimension2D (GpuCapabilities::MaxTexture2DSize), which bounds both atlas sides.
    //
    // THE IMAGE-LIMIT CLAMP. The widest atlas texel a probe takes is the filtered one, side = TracedTexels + 2, so
    // the atlas holds at most C = (maxImageDimension / side)² probes. The row is widened first:
    // AtlasProbesRow = max(kMinAtlasProbesRow, ceil(Probes / (maxImageDimension / side))), capped at
    // maxImageDimension / side. If the probes still exceed C, the ADAPTIVE budget is clamped to C - UniformProbes
    // (the layout permutation, i.e. Downsample / TracedTexels the programs are compiled under, is never changed);
    // a uniform grid alone over C is a layout the device cannot hold: AtlasRows = 0, ScreenProbeLayoutFits false,
    // ScreenProbeGather::AddPasses refuses it with the numbers.
    [[nodiscard]] inline ScreenProbeLayout MakeScreenProbeLayout( const glm::uvec2 extent,
                                                                  const uint32_t   adaptivePercent,
                                                                  const uint32_t   downsample,
                                                                  const uint32_t   tracedTexels,
                                                                  const uint32_t   maxImageDimension )
    {
        ScreenProbeLayout layout;
        layout.Downsample = downsample;
        layout.Levels     = static_cast<uint32_t>( std::countr_zero( downsample ) ) - 1u;
        layout.AdaptivePerTile = ( downsample / 4u ) * ( downsample / 4u ) - 1u;
        layout.TracedTexels    = tracedTexels;
        const auto        grid = [extent]( const uint32_t spacing )
        { return glm::uvec2( ( extent.x + spacing - 1u ) / spacing, ( extent.y + spacing - 1u ) / spacing ); };
        layout.Grid           = grid( downsample );
        layout.UniformProbes  = layout.Grid.x * layout.Grid.y;
        layout.AdaptiveProbes = layout.UniformProbes * adaptivePercent / 100u;
        layout.IndexEntries   = 1u + layout.UniformProbes * ( 1u + ( layout.Levels - 1u ) + layout.AdaptivePerTile );
        const uint32_t side    = tracedTexels + 2u;
        const uint32_t maxSide = maxImageDimension / side; // probes along one atlas side
        const uint64_t capacity = static_cast<uint64_t>( maxSide ) * maxSide;
        if ( layout.UniformProbes > capacity )
        {
            layout.AtlasRows = 0; // ScreenProbeLayoutFits false
            return layout;
        }
        if ( layout.Probes() > capacity )
            layout.AdaptiveProbes = static_cast<uint32_t>( capacity ) - layout.UniformProbes;
        const uint32_t probes = layout.Probes();
        layout.AtlasProbesRow =
             std::min( maxSide, std::max( ScreenProbeLayout::kMinAtlasProbesRow, ( probes + maxSide - 1u ) / maxSide ) );
        layout.AtlasRows = ( probes + layout.AtlasProbesRow - 1u ) / layout.AtlasProbesRow;
        return layout;
    }

    // Whether MakeScreenProbeLayout found an atlas the device holds (its uniform grid fits the image limit).
    [[nodiscard]] inline bool ScreenProbeLayoutFits( const ScreenProbeLayout& layout )
    {
        return layout.AtlasRows != 0u;
    }

    // The probes' pixel offset inside their tiles in frame @p frameIndex (UE GetScreenTileJitter:
    // Hammersley16(TemporalIndex % 8, 8) * DownsampleFactor) — every level's grid is shifted by it, so over eight
    // frames the probes visit eight positions of each tile and the integrate's history gathers them.
    [[nodiscard]] inline glm::uvec2 ScreenProbeJitter( const uint32_t frameIndex, const uint32_t downsample )
    {
        const uint32_t i        = frameIndex % 8u;
        uint32_t       reversed = 0u; // the 3-bit reversal of i: Hammersley's radical inverse over 8 samples
        for ( uint32_t bit = 0; bit < 3u; ++bit )
            reversed |= ( ( i >> bit ) & 1u ) << ( 2u - bit );
        return glm::uvec2( i, reversed ) * ( downsample / 8u );
    }

    // This frame's graph resources the gather reads.
    struct ScreenProbeGatherInputs
    {
        RDG::TextureRef    GBufferDepth;
        RDG::TextureRef    GBufferA; // albedo
        RDG::TextureRef    GBufferB; // normal
        RDG::TextureRef    GBufferShadingWord; // the temporal filter's foliage test (DesertHasBackfaceDiffuse)
        RDG::TextureRef    GBufferEmissive;
        RDG::TextureRef    EnvSpecular;  // the sky's radiance cube (or the system black cube)
        TracerFrame        Tracer;       // the active tracer and its reads (GITracing.hpp)
        SurfaceCacheFrame  SurfaceCache; // the surface cache a hit reads first (GITracing.hpp)
        RDG::BufferRef     PointLights;
        RDG::BufferRef     SpotLights;
        RDG::TextureRef    LightFunctionAtlas; // ViewLightBuffers::LightFunctionAtlas (BindlessRead)
        RDG::BufferRef     WorldGridParams;
        RDG::BufferRef     WorldGridCells;
        RDG::BufferRef     GIFrame; // GIFramePayload, "GIFrameUB"
        RadianceCacheFrame RadianceCache;
        // FPS-PROBE-WAIT-2: declares the radiance cache's last writers (WorldRadianceCache::AddFilterPass, and
        // what reads the filtered cache before the gather: the cards' radiosity). Called once by AddPasses,
        // right before the first pass that reads RadianceCache's Indirection, Probes or atlases (Params is an
        // upload, readable at once): the trace legs that read none of them are declared ahead of it, so the
        // async queue runs them beside the cache's filter (UE Lumen: the far field overlaps the cache). Empty:
        // the cache was finished before the gather. An error it returns is the gather's.
        std::function<Common::BoolResultStr()> FinishRadianceCache;
        glm::uvec2         Extent{ 0u };
        uint32_t AdaptiveProbePercent = 0; // Scalability GlobalIllumination.AdaptiveProbeAllocationPercent
        uint32_t Downsample   = 16; // Scalability GlobalIllumination.ScreenProbeDownsample (ScreenProbeLayout)
        uint32_t TracedTexels = 8;  // Scalability GlobalIllumination.ScreenProbeTracedTexels (ScreenProbeLayout)
        bool     ShortRangeAO = true; // Scalability GlobalIllumination.ShortRangeAO: the ShortRangeAO pass runs
        // Scalability GlobalIllumination.ScreenProbeSparseStableRays (FPS-SP-NEAR): a uniform probe whose tile's
        // history is settled (ScreenProbes.Disocclusion 0: every pixel holds SP_DISOCCLUSION_MAX_FRAMES frames)
        // traces a checkerboard half of its texels, alternating per frame; the spatial filter's first pass
        // rebuilds the other half from their traced neighbours. Only with the denoiser (Denoise): it is what
        // measures the history and accumulates the two halves.
        bool SparseStableRays = true;
        // Scalability GlobalIllumination.ScreenProbeTemporalMaxFrames, 1..64: the most frames a pixel's history
        // holds (ScreenProbeParamsPayload::Temporal.x; UE r.Lumen.ScreenProbeGather.Temporal.MaxFramesAccumulated).
        float TemporalMaxFrames = 10.0f;
        // Scalability GlobalIllumination.ScreenProbeTemporalFastUpdatePercent / 100, 0..1: the largest fast update
        // amount (ScreenProbeParamsPayload::Temporal.y; UE ...Temporal.MaxFastUpdateModeAmount).
        float TemporalMaxFastUpdate = 0.9f;
        // Scalability GlobalIllumination.ScreenProbeSpatialFilter: false = no spatial filter pass is added and the
        // filter runs without its spatial pass (Program Filter). The sparse stable probes' skipped texels are
        // rebuilt by the spatial filter's first pass, so without it no probe traces sparsely either.
        bool SpatialFilter = true;
        // The final gather is the ReSTIR one (SceneRenderer m_ReSTIRGather, ReSTIRGatherRuns: Scalability
        // GlobalIllumination.FinalGather = ReSTIR on the hardware tracer): one ray a reservoir texel, temporal and
        // spatial reservoir reuse, resolved per pixel into the same diffuse / rough specular / backface textures
        // the integrate writes, which the same disocclusion and temporal filter then take.
        bool               ReSTIR = false;
        glm::mat4          PrevViewProjection{ 1.0f }; // unjittered
        glm::vec3          PrevCameraPosition{ 0.0f };
        // ViewFrame::PrevPreExposure: the scale the scene colour history (the screen trace's hit radiance) is
        // stored at; the trace divides by it so its output stays absolute.
        float PrevPreExposure = 1.0f;
        // ViewFrame::PreExposure: this frame's scene colour scale; the ray clamp (kScreenProbeMaxRayIntensity) is
        // relative to it, as UE's is to View.PreExposure.
        float PreExposure = 1.0f;
        // The temporal filter's reprojection: the view's velocity (FrameTransients::Velocity), this frame's and
        // last frame's jitter (ViewFrame::JitterNdc / PrevJitterNdc), and whether the view's previous frame is a
        // previous frame of this one (ViewFrame::HistoryValid: false after a cut, a teleport, a resize). Without
        // that history the disocclusion pass is not added and the temporal filter is its no-history permutation
        // (UE bIsHistoryValid): nothing stands in for the history.
        RDG::TextureRef Velocity;
        glm::vec2       JitterNdc{ 0.0f };
        glm::vec2       PrevJitterNdc{ 0.0f };
        bool            ViewHistoryValid = false;
        // The view's noise frame (SceneResources::ViewNoiseFrame, FrameDeterminism.hpp): the one seed of every
        // stochastic term of the gather and of ReSTIR - the probes' tile jitter, ScreenProbeParamsPayload::Atlas.y
        // and ReSTIRParamsPayload::Frame.x. Frozen while the view's sequences are, so a held frame repeats.
        uint32_t NoiseIndex = 0;
        // The gather's denoiser (disocclusion, spatial filter, temporal filter) runs. False only where the view's
        // temporal method denoises the raw signals itself (DLSS Ray Reconstruction): the one decision point is
        // SceneRenderer's, this flag carries it.
        bool Denoise = true;
        // The screen trace's (SceneRenderer::FrameScreenTrace): this frame's closest-depth HZB and the view's
        // scene colour history, both valid when SceneColorHistoryReadable (the history is last frame's). Without
        // that the screen leg is its no-walk permutation, which binds neither: invalid refs, no stand-in.
        RDG::TextureRef HZB;
        RDG::TextureRef SceneColorHistory;
        bool            SceneColorHistoryReadable = false;
    };

    // What the deferred composite reads (rgba16f, the G-buffer's extent).
    struct ScreenProbeGatherFrame
    {
        RDG::TextureRef
             Diffuse; // rgb = irradiance / pi, a = distance to the camera — "GiDiffuseTexture" in the composite
        RDG::TextureRef Specular; // rgb = radiance in the reflection direction — "GiSpecularTexture" in the composite
        RDG::TextureRef Backface; // rgb = irradiance / pi from -N (a two-sided leaf's) — "GiBackfaceTexture"
        bool ShortRangeAO = false; // Diffuse and Specular carry the short-range AO: the composite applies no SSAO
    };

#if DESERT_DEV_INSTRUMENTS
    // PROBE-TURN-1: one frame's radiance cache reads by the far-field leg (the leg that hands a ray to the cache-miss
    // leg), by why each answered or not - RADIANCE_CACHE_READ_* of Common/RadianceCache.glslh, in that order. Every
    // read but an answered one is a ray "ScreenProbes: Trace Cache Miss" traces on to the full distance.
    struct ScreenProbeMissReasons
    {
        static constexpr uint32_t kReasons = 6; // RADIANCE_CACHE_READ_REASONS
        // GPU-FARFIELD-1: then the far-field leg's own rays (ScreenProbeTrace.shader SP_FAR_FIELD_RAYS_*): [6]
        // every ray listed, [7] the rays the global field hit (lit by GIHitRadiance), [8] the rays outside the
        // cache's coverage (marched to the full trace distance). GPU-FARFIELD-3: [9] the global field's
        // sphere-trace steps of the far field's own marches (steps a listed ray = [9] / [6]), [10] the hits
        // handed to the hit-lighting leg (GPU-FARFIELD-5: every software hit, = [7]), [11] that leg's steps (its
        // shadow marches: a hit = [11] / [10]), [12] that leg's hits a card holds (lit by the cards).
        static constexpr uint32_t kFarFieldClasses = 7;
        // FPS-SP-SKY: then the software near field's misses it hands on past the far field, each with a provably
        // empty far-field span (ScreenProbeTrace.shader SP_NEAR_FIELD_RAYS_*): [13] the uncovered rays it answers
        // with the sky itself, [14] the cache-bound rays it lists for the cache read directly.
        static constexpr uint32_t kNearFieldClasses = 2;
        static constexpr uint32_t kWords            = kReasons + kFarFieldClasses + kNearFieldClasses;
        // [why]: answered, empty (no probe in the eight cells: the atlas had no free slot), untraced, rejected
        // (every traced probe's visibility 0), nan (a NaN weight), coarser (the coverage's clipmap had no traced
        // probe, a coarser clipmap answered: not a miss). Empty and untraced count the reads no clipmap answered.
        // Covered rays only: the read takes the coverage's clipmap, so none is past the coarsest one. Rays.
        std::array<uint32_t, kWords>   Rays{};
        bool                           Valid = false; // a frame's words have come back
    };

    // ScreenProbes.MissReasons read back through a frame-in-flight slot (the CullPhaseCounts pattern): when the slot
    // comes round again its fence has passed. Last() is the newest frame read, slots-in-flight late.
    class ScreenProbeMissCounts
    {
    public:
        // Reads the slot of @p frameIndex, then hands it this frame's @p counts (extracted for the host).
        void AddFrame( RDG::Builder& graph, uint64_t frameIndex, RDG::BufferRef counts );
        [[nodiscard]] const ScreenProbeMissReasons& Last() const
        {
            return m_Last;
        }

    private:
        std::vector<RDG::ExternalBuffer> m_Slots;
        ScreenProbeMissReasons           m_Last;
    };

    // FPS-SP-INTEGRATE: one frame's census of the gather - the probes placed against the budget and the integrate's
    // tiles by kind - read back through frame-in-flight slots as ScreenProbeMissCounts does (the profile dump's line).
    struct ScreenProbeCensus
    {
        uint32_t UniformProbes  = 0; // the uniform grid (layout)
        uint32_t AdaptiveBudget = 0; // the adaptive probes the layout holds
        uint32_t AdaptiveWanted = 0; // the adaptive probes the placement wanted (ScreenProbes.PlacedArgs.w)
        uint32_t AdaptivePlaced = 0; // of them placed within the budget (PlacedArgs.x - the uniform grid)
        uint32_t Tiles          = 0; // the integrate's 8x8 tiles
        uint32_t SimpleTiles    = 0; // integrated by the simple-diffuse permutation (IntegrateArgs[3])
        uint32_t FullTiles      = 0; // by the full one (IntegrateArgs[7])
        bool     Valid          = false; // a frame's words have come back
    };

    class ScreenProbeCensusCounts
    {
    public:
        // The host's side of this frame's census (the layout's counts, the tiles).
        struct Frame
        {
            uint32_t UniformProbes  = 0;
            uint32_t AdaptiveBudget = 0;
            uint32_t Tiles          = 0;
        };
        // Reads the slot of @p frameIndex, then hands it this frame's buffers (extracted for the host).
        void AddFrame( RDG::Builder& graph, uint64_t frameIndex, const Frame& frame, RDG::BufferRef placedArgs,
                       RDG::BufferRef integrateArgs );
        [[nodiscard]] const ScreenProbeCensus& Last() const
        {
            return m_Last;
        }

    private:
        struct Slot
        {
            RDG::ExternalBuffer PlacedArgs;
            RDG::ExternalBuffer IntegrateArgs;
            Frame               Host;
        };
        std::vector<Slot> m_Slots;
        ScreenProbeCensus m_Last;
    };
#endif

    class ScreenProbeGather
    {
    public:
        ScreenProbeGather();
        ~ScreenProbeGather();
        ScreenProbeGather( const ScreenProbeGather& )            = delete;
        ScreenProbeGather& operator=( const ScreenProbeGather& ) = delete;

        // The tracer-independent shaders and pipelines; the world legs' are acquired per tracer permutation.
        [[nodiscard]] Common::BoolResultStr Initialize();
        // Trace's program under TracerVariant( @p pipeline ), re-acquired when the pipeline changes. Public so the
        // view asks for it first and refuses the GI method of that tracer by name when it does not build
        // (SceneRenderer::AddFrameTracedGI); AddPasses asks again (cached).
        [[nodiscard]] Common::BoolResultStr EnsureTraceProgram( const Pipeline& pipeline );
        // The ReSTIR final gather's programs (ReSTIRGather::EnsurePrograms) under TracerVariant( @p pipeline ).
        // Public so the view asks for them when it chooses that final gather and resolves to the screen probes
        // with the reason when they do not build; AddPasses asks again (cached) before it adds any pass, so a
        // refusal never leaves half a frame.
        [[nodiscard]] Common::BoolResultStr EnsureReSTIRPrograms( const Pipeline& pipeline );

        // Every program under the layout permutation of @p downsample / @p tracedTexels (rebuilt on a change;
        // the trace legs re-acquired by EnsureTraceProgram). Public so the view validates the layout ONCE, when
        // it chooses the screen-probe method and before the trace legs are compiled under it
        // (SceneRenderer::AddFrameTracedGI); AddPasses asks again (cached). A refusal is remembered
        // (ClaimLayoutRefusalReport), so asking again every frame never re-logs it.
        [[nodiscard]] Common::BoolResultStr EnsureLayoutPrograms( uint32_t downsample, uint32_t tracedTexels );
        // Whether the caller holding EnsureLayoutPrograms' refusal is the one to report it: true once per refusal.
        // A program the shader service refused is answered by ShaderService::ClaimRefusalReport of that program
        // under the layout variant (the one memory, keyed by shader + variant: a recompile of the fixed shader
        // forgets it, and a refusal that remains is reported again with its new reason); a layout the shaders do
        // not compile, or a pipeline that did not build, once per (layout, program).
        [[nodiscard]] bool ClaimLayoutRefusalReport();

        // Every program variant the gather can acquire under the layout @p downsample / @p tracedTexels
        // (ScreenProbeLayoutSupported): the layout-only programs, and Trace's near- and far-field legs under each
        // tracer permutation a Pipeline resolves to (software + surface cache, hardware + surface cache, hardware
        // + in-place hit lighting). Each is ShaderVariant::ShippedByCook.
        // (UE: a global shader's permutations are cooked by the same ShouldCompilePermutation the runtime is
        // served from.)
        [[nodiscard]] static std::vector<Core::CookedProgramVariant> ProgramVariants( uint32_t downsample,
                                                                                    uint32_t tracedTexels );

        // The gather of one frame, its passes added to @p graph after the radiance cache's update. @p history:
        // the view's (SceneViewState::ScreenProbeGather), read and written by the temporal filter.
        [[nodiscard]] Common::ResultStr<ScreenProbeGatherFrame>
        AddPasses( RDG::Builder& graph, const WorldRadianceCache::ImportImage& import,
                   const ScreenProbeGatherInputs& inputs, ScreenProbeGatherHistory& history );
#if DESERT_DEV_INSTRUMENTS
        // Why the far field's cache reads missed, frames in flight late (the profile dump's line).
        [[nodiscard]] const ScreenProbeMissReasons& LastMissReasons() const
        {
            return m_MissCounts.Last();
        }
        // The placement's and the integrate's census, frames in flight late (the profile dump's line).
        [[nodiscard]] const ScreenProbeCensus& LastCensus() const
        {
            return m_Census.Last();
        }
#endif

    private:
        enum Program : uint32_t
        {
            Place = 0,
            ShortRangeAO,          // reprojects the view's AO history through the history taps and blends it
            ShortRangeAONoHistory, // SP_SR_AO_NO_HISTORY: a frame without the AO history or the taps starts it
            TraceScreen, // every texel traced: binds no disocclusion (no denoiser, no history or no sparse rays)
            TraceScreenSparseStable, // ScreenProbeTraceScreen SP_TRACE_SCREEN_SPARSE_STABLE: the sparse stable
                                     // probes skip texels of settled tiles (reads the disocclusion, FPS-SP-NEAR)
            TraceScreenMarch, // SP_TRACE_SCREEN_MARCH: the view's screen trace walks the HZB
            TraceScreenMarchSparseStable, // both (the order AddPasses' traceScreen pick relies on)
            TraceNearField,          // ScreenProbeTrace, a tracer permutation (EnsureTraceProgram)
            TraceFarField,           // the same program's far-field leg
            TraceCacheMiss,   // the same program's leg past the radiance cache, for the rays it did not answer
            TraceHitLighting, // the same program's leg lighting the far field's global-field hits no card holds
            TraceCacheRead,   // the same program's leg reading the radiance cache for the rays the far field left
                              // there
            TraceNearHitLighting, // the same program's leg reading the software near field's hits from the cards
                                  // (FPS-NEAR-FIELD, FPS-SP-HITLIGHT)
            TraceNearHitInPlace,  // the same program's leg lighting in place the near hits no card holds
                                  // (FPS-SP-HITLIGHT)
            Disocclusion,
            SpatialFilter,
            SpatialFilterFill, // ScreenProbeSpatialFilter SP_SPATIAL_FILTER_FILLS_SKIPPED: the first pass,
                               // rebuilding the texels the sparse stable probes skipped (FPS-SP-NEAR)
            Filter,
            FilterSpatial,          // ScreenProbeFilter SP_FILTER_SPATIAL: the spatial filter's last pass first
            IntegrateClassify,      // ScreenProbeIntegrate SP_INTEGRATE_CLASSIFY: the 8x8 tiles' two lists
            IntegrateSimpleDiffuse, // ScreenProbeIntegrate SP_INTEGRATE_SIMPLE_DIFFUSE: the simple tiles
            Integrate,              // the full permutation: the tiles that evaluate GGX samples
            IntegrateUncovered,     // ScreenProbeIntegrate SP_INTEGRATE_UNCOVERED: the pixels no probe holds, from
                                    // the world radiance cache, on the graphics queue (FPS-SP-COMPOSITE-WAIT)
            // A denoised frame's two integrates: the same, with the temporal filter fused in (FPS-SP-INTEGRATE:
            // ScreenProbeIntegrate SP_INTEGRATE_SIMPLE_DIFFUSE_TEMPORAL / SP_INTEGRATE_TEMPORAL write the view's
            // new history set; the probes run no separate temporal pass).
            IntegrateSimpleDiffuseTemporal,
            IntegrateTemporal,
            // The same two on a denoised frame without the view's history (+ SP_INTEGRATE_NO_HISTORY): they seed
            // the set from this frame's lighting and bind no history, no taps (RESTIR-GI).
            IntegrateSimpleDiffuseTemporalNoHistory,
            IntegrateTemporalNoHistory,
            // The same seven, in their order, on a frame whose ShortRangeAO pass ran (ScreenProbeIntegrate
            // SP_SHORT_RANGE_AO, IntegrateProgram): they declare and bind the AO, the seven above neither.
            IntegrateSimpleDiffuseShortRangeAO,
            IntegrateShortRangeAO,
            IntegrateUncoveredShortRangeAO,
            IntegrateSimpleDiffuseTemporalShortRangeAO,
            IntegrateTemporalShortRangeAO,
            IntegrateSimpleDiffuseTemporalNoHistoryShortRangeAO,
            IntegrateTemporalNoHistoryShortRangeAO,
            // The ReSTIR final gather's temporal filter (ScreenProbeTemporal): its resolve writes the three
            // intermediates, this pass blends them into the view's new history set.
            Temporal,
            TemporalNoHistory, // ScreenProbeTemporal SP_TEMPORAL_NO_HISTORY: a frame without the view's history
                               // seeds it from this frame's lighting (binds no history, no taps)
            ProgramCount
        };

        // ScreenProbeTrace's world legs, each a permutation of one program (EnsureTraceProgram, ProgramVariants).
        static constexpr std::array<Program, 7> kTracePrograms{
             TraceNearField, TraceFarField,        TraceCacheMiss,     TraceHitLighting,
             TraceCacheRead, TraceNearHitLighting, TraceNearHitInPlace };

        // A trace leg's permutation define (SP_TRACE_*): the one key TraceLegExists / TraceLegLightsHits decide
        // on.
        [[nodiscard]] static std::string_view TraceLegDefine( Program program );

        // @p program (one of the seven integrates from IntegrateSimpleDiffuse to IntegrateTemporalNoHistory) or,
        // when the frame's ShortRangeAO pass ran (@p shortRangeAO), its SP_SHORT_RANGE_AO permutation: the one
        // place the AO selects a program, so a frame without it binds no AO (the order is static_asserted).
        [[nodiscard]] static constexpr Program IntegrateProgram( const Program program, const bool shortRangeAO )
        {
            return shortRangeAO ? static_cast<Program>( program + ( IntegrateSimpleDiffuseShortRangeAO -
                                                                    IntegrateSimpleDiffuse ) )
                                : program;
        }
        static_assert( IntegrateTemporalNoHistoryShortRangeAO - IntegrateSimpleDiffuseShortRangeAO ==
                            IntegrateTemporalNoHistory - IntegrateSimpleDiffuse &&
                       IntegrateUncoveredShortRangeAO - IntegrateSimpleDiffuseShortRangeAO ==
                            IntegrateUncovered - IntegrateSimpleDiffuse,
                       "the integrates' short-range AO permutations follow the plain ones' order" );

        [[nodiscard]] Common::BoolResultStr EnsureImages( glm::uvec2 extent, const ScreenProbeLayout& layout );

        // EnsureLayoutPrograms' standing refusal (ClaimLayoutRefusalReport); none after a success.
        struct LayoutRefusal
        {
            uint32_t    Downsample   = 0;
            uint32_t    TracedTexels = 0;
            std::string Program;   // the refused program; empty: the layout itself was refused
            std::string_view Permutation; // its kScreenProbeProgramDefines entry (static storage)
            bool Service  = false; // AcquireVariant refused Program (the service's memory answers the report)
            bool Reported = false; // a refusal that is not the service's was reported
        };
        // Record the refusal of (@p downsample, @p tracedTexels) and return @p error as EnsureLayoutPrograms'.
        [[nodiscard]] Common::BoolResultStr RefuseLayout( uint32_t downsample, uint32_t tracedTexels,
                                                          std::string program, std::string_view permutation,
                                                          bool service, std::string error );

        std::array<std::shared_ptr<Shader>, ProgramCount>          m_Shaders;
        std::array<std::shared_ptr<ComputePipeline>, ProgramCount> m_Pipelines;
        mutable std::array<ShaderBindingLayoutCache, ProgramCount> m_Layouts;
        Pipeline                                                   m_TraceProgramFor{};
        std::optional<LayoutRefusal>                               m_LayoutRefusal;
        uint32_t m_ProgramDownsample   = 0; // the layout the programs are compiled under (0 = none yet)
        uint32_t m_ProgramTracedTexels = 0;
        uint32_t m_TraceProgramDownsample   = 0; // the layout the trace legs are compiled under
        uint32_t m_TraceProgramTracedTexels = 0;

        std::shared_ptr<Image2D>                m_Traced;   // SP_RES² texels per probe
        std::shared_ptr<Image2D>                m_Filtered; // (SP_RES + 2)² per probe
        glm::uvec2                              m_Extent{ 0u };
        uint32_t                                m_AtlasRows  = 0;
        uint32_t                                m_AtlasProbesRow    = 0;
        uint32_t                                m_ImageTracedTexels = 0;
        uint32_t                                m_ReadbackFrame = 0; // the readback rings' clock (seeds: inputs.NoiseIndex)
        // The one-time "[GI] ScreenProbes: no history" line was logged (the first frame without the view's
        // history).
        bool m_LoggedNoHistory = false;
        // The ReSTIR final gather (ScreenProbeGatherInputs::ReSTIR): its programs and frame sequence.
        ReSTIRGather m_ReSTIR;
#if DESERT_DEV_INSTRUMENTS
        ScreenProbeMissCounts   m_MissCounts;
        ScreenProbeCensusCounts m_Census;
#endif
    };
} // namespace Desert::Graphic::GlobalIllumination
