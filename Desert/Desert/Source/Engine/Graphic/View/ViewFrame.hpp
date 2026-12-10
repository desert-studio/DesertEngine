#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Common/Settings/CapabilityCatalog.hpp>
#include <Common/Settings/Scalability.hpp>
#include <Engine/Geometry/LODSelection.hpp>
#include <Engine/Graphic/ViewMemory.hpp>
#include <Engine/Graphic/WindGust.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>

// TAA1 — THE PER-FRAME VIEW (UE: FViewInfo built from FSceneViewState). What every pass of one view reads for one
// frame: matrices, their previous-frame copies, the sub-pixel jitter and the two extents of the resolution split.
//
// Why it exists. Before TAA1 each temporal consumer kept its own previous matrix (SSRRenderer::m_PrevViewProj,
// the RSM GI resolve's m_PrevViewProj, VolumetricCloudRenderer::m_PrevViewProj) and wrote it at its own point of
// the frame. Three copies of one value drift: a renderer that skips a frame (GI off for one frame, clouds culled)
// reprojects through a matrix two frames old, and a renderer shared by two views (the editor viewport and a
// preview) reprojects one view's pixels through the other view's camera. TAA would be a fourth copy and the
// velocity pass a fifth. Now: ONE previous-frame source per view (SceneViewState), ONE immutable product per frame
// (ViewFrame), and the per-renderer copies are deleted with no bridge (REMAINDER-TAA1-C0.md, step 3).
//
// The camera stays the lens and the pose (ECS::CameraData / Core::Camera): it never sees jitter, history or a
// previous matrix, because one camera can feed several views and each view has its own history.
namespace Desert::Graphic
{
    // ---- The resolution split (SCAL1 axis 2) ------------------------------------------------------------
    //
    // ViewExtent is ViewMemory.hpp's (the extent a view's targets are built at); not redeclared.
    // Every view renders its scene at RenderExtent and presents at OutputExtent. One split for the three modes of
    // Common::Scalability::ScaleMode, so the scene passes never ask which mode is on:
    //   * Upscale     (percent < 100): RenderExtent < OutputExtent; the ITemporalUpscaler (TAAU) reconstructs;
    //   * Native      (percent == 100): equal extents; TAA, if on, resolves in place;
    //   * Supersample (percent > 100): RenderExtent > OutputExtent; SSAA — the fixed downsample filter after the
    //     temporal pass (or in its place when the method is not temporal).
    // Everything before the temporal / downsample pass (GBuffer, lighting, SSR, GI, clouds, fog, translucency) is
    // at RenderExtent; everything after it (bloom, exposure, tonemap, post AA, UI, editor overlays) at
    // OutputExtent.
    struct ResolutionSplit
    {
        ViewExtent                     Render;
        ViewExtent                     Output;
        int                            RenderScalePercent = 100;
        Common::Scalability::ScaleMode Mode               = Common::Scalability::ScaleMode::Native;

        bool operator==( const ResolutionSplit& ) const = default;
    };

    // PURE. Render = round-to-nearest(Output * percent / 100) per axis, never below 1 (a 1-pixel-high preview at
    // 50 % is still a view). Mode follows the percent exactly as SCAL1's Resolve classified it, so the split and
    // ResolvedQuality::Scale can never disagree. @p output empty -> empty Render (a minimised viewport draws
    // nothing; SceneViewState treats the resize back as a history reset).
    // Error (both extents and the percent named) when a Render side would exceed kMaxViewExtentSide (ViewMemory):
    // SSAA at 200 % of a 10K output cannot be allocated, and silently clamping the percent would be a fallback.
    [[nodiscard]] Common::ResultStr<ResolutionSplit> MakeResolutionSplit( ViewExtent output,
                                                                          int        renderScalePercent );

    // ---- The temporal method of this frame -------------------------------------------------------------
    //
    // What resolves the frame's samples over time, derived from the two SCAL1 axes after
    // ResolveAntiAliasingForPath. A vendor method is one value here per ITemporalUpscaler implementation behind
    // its Common::Scalability::AntiAliasingMethod, and SelectTemporalMethod refuses a value with no implementation
    // (it is never offered by CapabilityCatalog until one exists, so reaching it means the catalog and the build
    // disagree).
    enum class TemporalMethod : uint8_t
    {
        None, // FXAA / SMAA / MSAA / None at any split (below 100 % the spatial upscale brings them to the
              // output): no jitter, no history, no temporal pass
        // AntiAliasingMethod::TAA at Native or Supersample, and TAAU below 100 %: the engine's ONE temporal history
        // chain (Graphic::TemporalSuperResolution) under the TAA quality preset (ReadTaaQuality: history at
        // kTaaHistoryScreenPercentage, every rejection row at its lowest), never a resolve of its own.
        TAA,  // Native: the chain writes OutputExtent; Supersample: RenderExtent, SupersampleResolve follows
        TAAU, // below 100 %: the chain writes OutputExtent
        // The vendor methods. Each is one method at every split <= 100 % (its native AA at 100 %): one
        // SDK feature resolves either split (the upscale ratio is an argument), and its history is internal to the
        // SDK, carried per view as an ITemporalUpscalerHistory. Present only in a build that has the SDK
        // (Graphic/API/UpscalerBuild.hpp).
        // NVIDIA DLSS Super Resolution (Graphic::DLSSUpscaler, Streamline): AntiAliasingMethod::DLSS (NVIDIA's
        // DLAA at 100 %).
        DLSS,
        // AMD FSR 3.1 (Graphic::Fsr3Upscaler, FidelityFX SDK): AntiAliasingMethod::FSR ("Native AA" at 100 %).
        FSR,
        // The engine's temporal super resolution (Graphic::TemporalSuperResolution, UE TSR):
        // AntiAliasingMethod::TSR at every split <= 100 %. Vendor-neutral, pure compute.
        TSR,
        // NVIDIA DLSS Ray Reconstruction (Graphic::DLSSUpscaler of Streamline::DlssFeature::RayReconstruction):
        // AntiAliasingMethod::DLSSRayReconstruction at every split <= 100 %. The upscaler
        // that also denoises: the view's noisy lighting signals reach it raw (ITemporalUpscaler::
        // TakesRawLightingSignals).
        DLSSRR,
    };

    // PURE. From the path's effective method alone: TAA at Native/Supersample and TAAU at Upscale under
    // AntiAliasingMethod::TAA; TSR / DLSS / DLSSRR / FSR under the method of that name at any split, in a build
    // with its SDK — at Supersample too: the implementation's Supports refuses that split and
    // ResolveViewResolution clamps to 100 %, saying why; None for a method without history at any split (below 100
    // % the spatial upscale, Scalability UpscalerForScale, is not temporal). A vendor method in a build without
    // its SDK, or one with no implementation (XeSS / MetalFX), is an error naming the value — Resolve never keeps
    // one the catalog does not offer, so it is a contract break, not a fallback.
    [[nodiscard]] Common::ResultStr<TemporalMethod>
    SelectTemporalMethod( const Common::Scalability::PathAntiAliasing& path, const ResolutionSplit& split );

    // ---- Sub-pixel jitter (UE: Halton(2,3) sample offsets) ---------------------------------------------
    //
    // PURE. THE ENGINE'S sequence (TAA / TAAU; ITemporalUpscaler::JitterSequenceLength's default — a vendor
    // upscaler with its own sample pattern overrides it there, and SceneViewState asks the upscaler). Length: 8 at
    // Native/Supersample (UE r.TemporalAASamples), and at Upscale 8 x (output pixels / render pixels) rounded up,
    // capped at 64 (UE: TAAU keeps the samples-per-OUTPUT-pixel constant). 0 for TemporalMethod::None — no
    // jitter at all, so a non-temporal frame is bit-identical to the pre-TAA1 frame. FSR is given the TAAU rule
    // here only so the function stays total; its frames take Fsr3Upscaler's sequence.
    [[nodiscard]] uint32_t TemporalJitterSequenceLength( TemporalMethod method, const ResolutionSplit& split );

    // ---- THE TEMPORAL CYCLE (TAA-CYCLE): one period for the jitter and every per-frame noise ------------------
    //
    // Frames after which a view's frame repeats exactly at rest: the jitter sequence and the noise frame
    // (ViewFrame::NoiseIndex) are both periodic with it, so the mean over one cycle is a frame that stands
    // (the temporal chain's cycle accumulator, Common/TemporalAntiFlicker.glslh) and a replay from a cut draws the same
    // samples. The smallest multiple of the jitter length that is at least kTemporalCycleMinFrames: every reader
    // that walks the noise frame modulo its own N (contact march 8, volumetric fog 16, the landscape virtual
    // texture's feedback phase 16, GTAO 24) visits each of its phases within one cycle. Jitter length 0 (method
    // None): kTemporalCycleMinFrames.
    inline constexpr uint32_t kTemporalCycleMinFrames = 32;

    // PURE. 8 -> 32, 11 -> 33, 32 -> 32, 72 -> 72, 0 -> 32.
    [[nodiscard]] constexpr uint32_t TemporalCycleLength( const uint32_t jitterSequenceLength )
    {
        if ( jitterSequenceLength == 0 )
            return kTemporalCycleMinFrames;
        return ( ( kTemporalCycleMinFrames + jitterSequenceLength - 1 ) / jitterSequenceLength ) * jitterSequenceLength;
    }
    static_assert( TemporalCycleLength( 8 ) == 32 && TemporalCycleLength( 11 ) == 33 && TemporalCycleLength( 0 ) == 32 &&
                   TemporalCycleLength( 72 ) == 72 );

    // ---- THE REST CYCLE (GRASS-GI-STILL): the cycle of a view WITHOUT jitter, for integrators that own a history -
    //
    // A view without a temporal method draws no jitter, so a pixel at rest reprojects onto its own history texel
    // with weight 1, and nothing downstream integrates what a stochastic system leaves over: such a system (the
    // screen probe gather's temporal filter, the screen space denoiser's temporal accumulation) is then the LAST
    // integrator of its signal and owes the view a value that stands. It closes one whole temporal cycle of its
    // signal into the exact mean at a pixel at rest and holds that mean until the next one replaces it (the screen
    // probe gather reaches each new mean over the cycle after its close, never on one frame)
    // (Common/TemporalAntiFlicker.glslh THE CYCLE ACCUMULATOR - the same rule the temporal chain keeps for jittered
    // views). A view WITH a temporal method has Length 0 here: its chain owns the rest hold, and a per-pixel hold
    // under jitter would hold another surface every phase.
    //
    // Length: frames of one cycle, 0 = the integrator keeps its running filter only (no cycle textures exist).
    // Phase:  0 .. Length - 1; phase 0 closes the open cycle and opens the next. An integrator closes a cycle only
    //         when it summed exactly Length frames whose phases ran 0 .. Length - 1 in order, so a frozen noise frame
    //         (FrameDeterminism::FreezeSequences: the phase stands) never closes one and stays on the running filter.
    struct RestCycle
    {
        uint32_t Length = 0;
        uint32_t Phase  = 0;

        [[nodiscard]] constexpr bool Active() const
        {
            return Length != 0;
        }
        [[nodiscard]] bool operator==( const RestCycle& ) const = default;
    };

    // PURE. Halton(base 2, base 3) at 1-based index (index % length) + 1, minus 0.5: an offset in RENDER pixels in
    // [-0.5, 0.5) per axis. +x right, +y down (Vulkan framebuffer and NDC agree on y-down). Length 0 -> (0, 0).
    [[nodiscard]] glm::vec2 TemporalJitterPixels( uint32_t index, uint32_t length );

    // PURE. The same offset in NDC: 2 * pixels / RenderExtent. Empty extent -> (0, 0).
    [[nodiscard]] glm::vec2 JitterPixelsToNdc( glm::vec2 pixels, ViewExtent render );

    // PURE. Translate(ndc.x, ndc.y, 0) * projection: shifts every clip-space point by ndc * w, i.e. the whole
    // image by exactly @p ndc in NDC, for a perspective (w = -z) and an orthographic (w = 1) projection alike.
    // Adding the offset to projection[2][0..1] instead is right for perspective only and moves an ortho view not
    // at all.
    [[nodiscard]] glm::mat4 ApplyJitter( const glm::mat4& projection, glm::vec2 ndc );

    // ---- Why a history may not be read -----------------------------------------------------------------
    enum class HistoryResetReason : uint8_t
    {
        None = 0,             // history valid: previous matrices and history textures belong to the last frame
        FirstFrame,           // the view has never rendered
        CameraCut,            // ViewInputs::CameraCut, or the view now follows a different camera
        Resize,               // OutputExtent or RenderExtent changed (history textures are recreated)
        TemporalMethodChange, // TemporalMethod changed (incl. to/from None): history shape or meaning changed
        PassFault,            // RDG-FAULT1: the pass that writes the history was removed (InvalidateHistory)
    };

    // ---- THE PER-FRAME VIEW ----------------------------------------------------------------------------
    //
    // Immutable once SceneViewState::BeginFrame returned it. Matrices are right-handed, reversed-Z
    // (Core/Projection), world units centimetres.
    //
    // WHICH MATRIX A PASS USES (the rule a reviewer checks):
    //   * rasterising scene geometry into the depth/GBuffer/forward targets: JitteredViewProjection;
    //   * reconstructing a world position from that depth (lighting, SSAO, SSR, GI, fog):
    //     InvJitteredViewProjection — the depth was written jittered;
    //   * the volumetric clouds (march, temporal resolve, upsample): InvViewProjection, UNJITTERED — Unreal's
    //     HackRemoveTemporalAAProjectionJitter for the volumetric render target. The layer walks its own
    //     sub-pixels and reprojects its own history through PrevViewProjection; a TAA jitter in its rays is an
    //     offset that reprojection never undoes (SKY-FLICKER). Its depth test un-projects the jittered depth
    //     through this matrix: the distance moves by a few parts in ten thousand;
    //   * reprojecting into the previous frame (velocity, TAA, SSR/GI/cloud temporal reuse): world position ->
    //     PrevViewProjection (UNJITTERED), compared with the current UNJITTERED ViewProjection. Velocity therefore
    //     carries motion only, never the jitter, and a still camera over a still scene has velocity exactly 0;
    //   * anything drawn after the temporal pass at OutputExtent (editor grid, gizmos, collider lines, UI in 3D):
    //     ViewProjection — unjittered, or the overlay shimmers by the jitter;
    //   * the sky backdrop's ray (ProceduralSky, Skybox): the unjittered Projection / View with JitterNdc taken off the
    //     pixel's NDC (Common/ViewRay.glslh WorldViewRayJittered), so the sky and its sun disc are sampled where the
    //     geometry is and where the upscaler is told the sample is (Unreal: SVPositionToTranslatedWorld, jittered).
    //     An unjittered sky pulsed the sun's halo with the Halton x parity (SUN-HALO-PARITY-1). The clouds keep
    //     their own unjittered rule above.
    // The parallax occlusion march's step counts (Mesh/Surface/SurfaceParallax.glslh): the machine's, from the
    // Scalability group Shading (Shading.ParallaxMinSteps / MaxSteps / ShadowSteps). MaxSteps at a grazing view,
    // MinSteps head-on; ShadowSteps for the relief's self-shadow toward the sun.
    struct ParallaxQuality
    {
        int32_t MinSteps    = 0;
        int32_t MaxSteps    = 0;
        int32_t ShadowSteps = 0;

        bool operator==( const ParallaxQuality& ) const = default;
    };

    // The pre-exposure of this frame's scene colour (ViewFrame::PreExposure) — THE one switch.
    //
    // THE SOURCE (UE FViewInfo::UpdatePreExposure): @p lastExposure is the exposure the view tonemaps with, as
    // the CPU last knew it — manual metering: ManualExposureScale (known this frame); auto: key / adapted
    // luminance read back from the GPU FramesInFlight frames ago (AutoExposureRenderer::GetReadBackLuminance).
    // <= 0 (or not finite) = no exposure known yet (first frames, a view without the post chain, a capture
    // view whose output is stored absolute) -> 1.0. SceneRenderer fills ViewInputs::LastExposure.
    //
    // A POWER OF TWO (GRASS-FLICKER-RESIDUE D4): every RGBA16F history written at PrevPreExposure is rescaled by
    // PreExposure / PrevPreExposure. A continuous pre-exposure makes that factor != 1 on every frame the auto
    // exposure moves, and each history texel (held mean, accumulator, envelope) is multiplied and re-rounded to
    // half: held pixels walk one code at a time along the exposure path. With a power of two the factor is
    // exactly 1 while the value is kept and exactly 2^k on a switch, so rescaling a half-float loses no bit and
    // the stored bits depend on the exposure path only through the exponent. The value is held while
    // @p lastExposure stays within 2^-kPreExposureHoldStops .. 2^+kPreExposureHoldStops of @p previousPreExposure
    // (a band 1.5 stops wide against switches of 1 stop: no chatter at a boundary); outside it, or with no
    // previous value (a reset passes 0), it is 2^round(log2(lastExposure)), the exponent clamped to
    // +-kPreExposureMaxExponent. The scene colour then sits up to 2^0.75 = 1.68x off the exact exposed scale;
    // the displayed exposure stays continuous (the tonemap divides the pre-exposure out in float32).
    //
    // ON since PRE-EXPOSURE pass 11b (10-20): writers, readers, thresholds and histories are converted
    // (DesertEngine-scratch/PRE-EXPOSURE/REMAINDER.md items 1-4); false holds every view at 1.0.
    inline constexpr bool    kScenePreExposureEnabled = true;
    inline constexpr float   kPreExposureHoldStops    = 0.75f; // half-width of the hold band, stops
    inline constexpr int32_t kPreExposureMaxExponent  = 24;    // |log2(PreExposure)| <= this

    [[nodiscard]] inline float ScenePreExposure( float lastExposure, float previousPreExposure )
    {
        if ( !kScenePreExposureEnabled || !( lastExposure > 0.0f ) || !( lastExposure < 3.0e38f ) )
            return 1.0f;
        const float stops = std::log2( lastExposure );
        if ( previousPreExposure > 0.0f && previousPreExposure < 3.0e38f &&
             std::abs( stops - std::log2( previousPreExposure ) ) <= kPreExposureHoldStops )
            return previousPreExposure;
        const int32_t exponent = std::clamp( static_cast<int32_t>( std::lround( stops ) ), -kPreExposureMaxExponent,
                                             kPreExposureMaxExponent );
        return std::ldexp( 1.0f, exponent );
    }

    struct ViewFrame
    {
        uint64_t FrameIndex = 0; // this view's frame count (SceneViewState), not the engine's
        // THE NOISE FRAME (NG-MEASURE, TAA-CYCLE): what every stochastic term cycles on. The frames since the last
        // history reset MODULO TemporalCycleLength (0 on the reset's frame, as JitterIndex; JitterIndex ==
        // NoiseIndex % JitterSequenceLength whenever the jitter runs), or stands at FrameDeterminism::FrozenNoiseIndex
        // while the sequences are frozen. Periodic, never free-running: a frame at rest repeats every
        // TemporalCycleLength frames. Decided once in SceneViewState::BeginFrame.
        uint64_t NoiseIndex = 0;
        // TemporalCycleLength( JitterSequenceLength ): the period of NoiseIndex and of the TAA cycle accumulator.
        uint32_t NoiseCycleLength = kTemporalCycleMinFrames;

        // Pose and lens of this frame. View / Projection are the camera's, unmodified.
        glm::mat4 View{ 1.0f };
        glm::mat4 InvView{ 1.0f };
        glm::mat4 Projection{ 1.0f }; // unjittered
        glm::mat4 InvProjection{ 1.0f };
        glm::mat4 JitteredProjection{ 1.0f }; // ApplyJitter( Projection, JitterNdc )
        glm::mat4 ViewProjection{ 1.0f };     // Projection * View
        glm::mat4 InvViewProjection{ 1.0f };
        glm::mat4 JitteredViewProjection{ 1.0f }; // JitteredProjection * View
        glm::mat4 InvJitteredViewProjection{ 1.0f };
        glm::vec3 CameraPosition{ 0.0f }; // world, cm
        float     NearPlane = 0.0f;       // cm, as the camera gave it (the projection holds it reversed)
        float     FarPlane  = 0.0f;

        // The previous frame of THIS view. Equal to the current values when HistoryReset != None (a reset view
        // reprojects onto itself: velocity of a static pixel is 0, not garbage from another camera).
        glm::mat4 PrevView{ 1.0f };
        glm::mat4 PrevProjection{ 1.0f };     // unjittered
        glm::mat4 PrevViewProjection{ 1.0f }; // unjittered
        glm::mat4 PrevInvViewProjection{ 1.0f };
        glm::mat4 PrevJitteredViewProjection{ 1.0f };
        glm::vec3 PrevCameraPosition{ 0.0f };

        // Jitter of this frame and of the previous one (the temporal chain removes the previous jitter when it
        // samples history).
        uint32_t  JitterIndex          = 0; // position in the sequence, < JitterSequenceLength (0 when length 0)
        uint32_t  JitterSequenceLength = 0; // TemporalJitterSequenceLength( Method, Split )
        glm::vec2 JitterPixels{ 0.0f };     // render pixels, [-0.5, 0.5)
        glm::vec2 JitterNdc{ 0.0f };
        glm::vec2 PrevJitterNdc{ 0.0f };

        ResolutionSplit Split;
        TemporalMethod  Method = TemporalMethod::None;

        // Texture LOD bias every material sampler adds: the quality's (ViewInputs::TextureMipBias, the mip the
        // streamer was asked for) plus, while a temporal method upscales (Split.Mode Upscale,
        // Method not None): log2(Render.Width / Output.Width) (negative), so textures are sampled at the detail of
        // the OUTPUT pixel the upscaler reconstructs (UE: the screen-percentage mip bias). 0 at Native,
        // Supersample and under the spatial upscale (one sample per render pixel: nothing reconstructs the finer
        // mip).
        float MaterialMipBias = 0.0f;

        // LIGHT VIEWS ONLY (a shadow cascade's caster pass, Graphic::WriteLightCamera): the slope term of the
        // caster's depth bias, Graphic::CascadeCasterBias::SlopeBias / ::SlopeClamp, which the caster's vertex
        // stage adds to its clip depth (Common/ShadowCasterBias.glslh). 0 for every other view.
        float ShadowSlopeBias  = 0.0f;
        float ShadowSlopeClamp = 0.0f;
        // LIGHT VIEWS ONLY (Graphic::WriteLightCamera): the measure of WHO SWAYS IN THE SHADOWS
        // (GpuDriven::CastsRestPose, UE WPO Disable Distance) for the casters whose instances the vertex stage
        // splits itself (Mesh/Surface/CasterWindLayer.glslh): xyz the main camera's origin (world cm), w
        // Shadows.WindAnimationDistance (cm) - the caster cull view's LodOrigin. 0 for every other view.
        glm::vec4 CasterWindOrigin{ 0.0f };
        // LIGHT VIEWS ONLY: the movers' ring of a caster draw whose vertex stage splits its instances
        // (GPU-FRAME-6, CasterWindLayer.glslh): x the inner distance (cm, 0 = none) nearer than which an instance
        // casts its rest pose too - its shadow reaches no receiver that samples this cascade
        // (MeshRenderer::ShadowWindInnerOf). y, z, w unused. 0 for every other view.
        glm::vec4 CasterWindRing{ 0.0f };
        // SCENE VIEWS ONLY: the view's grass field lens (System::MakeGrassFieldLens of the Foliage quality through
        // this frame's camera and render extent: x DistanceScale, y PixelsPerUnit). Written once by the frame's
        // owner right after the view resolved its frame (SceneRenderer::OnUpdate); the grass generator thins and
        // lifts its blades through it (GrassRenderer::PrepareVariety, System::UnpackGrassFieldLens) and the blades'
        // raster takes its thin-geometry floor from it (CameraUB::GrassLens.y, GrassBladeHull.glslh). The ground
        // under grass never reads it: its cover is the same at every distance (GRASS-DOME). 0 for every other view
        // (a light view, a still preview frame).
        glm::vec4 GrassLens{ 0.0f };
        // The rectangle of its target the view's geometry rasterises into (x, y its origin, z, w its size; target
        // pixels): a scene view's whole render target, (0, 0, Split.Render) (SceneViewState::BeginFrame); a
        // surface cache card its atlas rectangle (MeshRenderer card capture). The G-buffer cells take their clip
        // position from the pixel through it (CameraUB::PixelToNdc, ShaderProtocols::MakePixelToNdc). 0 for a view
        // that draws no G-buffer cell (a light view, a still preview frame).
        glm::vec4 RasterRect{ 0.0f };
        // SCENE VIEWS: the view's dithered LOD transition (SceneViewState's Geometry::TemporalLODState): the two
        // eye samples every LOD of the view is selected from and how far the fade between them has come. The
        // GPU cull selects with it (Geometry::LODView::Temporal) and CameraUB::LodTransition carries the fade to
        // the dithered cells (Mesh/Surface/LODTransition.glslh). Inactive for every other view.
        Geometry::LODTemporalSamples TemporalLOD{};
        // EVERY VIEW of a scene: the gust fronts the foliage sway is scaled by (Graphic::PackWindGust,
        // Common/WindGust.glslh) at this gameplay step and the previous one, the ECS's (Render::WindGustCommand).
        // Written by the frame's owner with the grass lens (SceneRenderer::OnUpdate); a light view carries its
        // scene's (WriteLightCamera), so a plant's shadow sways with the plant. 0 = no gusts (a still preview).
        glm::vec4 WindGust{ 0.0f };
        glm::vec4 PrevWindGust{ 0.0f };
        // EVERY VIEW of a scene: the local (point) wind sources nearest the main camera (Graphic::SelectLocalWind,
        // Common/LocalWind.glslh) at this step and the previous one, written with the gusts by the same owner; a
        // light view carries its scene's current ones as both (WriteLightCamera). Empty = no local wind.
        LocalWindSources LocalWind;
        LocalWindSources PrevLocalWind;
        // THE SCENE VIEW: the directional air at this gameplay step (cm/s, world XZ, the ECS's
        // ECS::WindGustAir::VelocityXZ) and the speed (cm/s) LocalWind's units stand for
        // (LocalWindSelection::ReferenceSpeed): what the particle simulation turns the scene's air back into a
        // velocity with (ParticleRenderer's SceneWind block, VFX_SceneWind). 0 = still air / no local sources.
        glm::vec2 WindVelocityXZ{ 0.0f };
        float     LocalWindReferenceSpeed = 0.0f;

        // The machine's parallax steps (ViewInputs::Parallax). A light view carries its scene view's
        // (Graphic::WriteLightCamera): the casters march the same relief the view does, or the shadow of a brick
        // wall would be the shadow of a different wall.
        ParallaxQuality Parallax;
        // The main directional light TOWARD the sun, normalized; zero when the scene has none. The relief's
        // self-shadow traces toward it in the G-buffer and forward passes.
        glm::vec3 SunDirection{ 0.0f };

        // Time of this frame and of the view's previous frame, seconds. Readers: foliage/grass wind evaluated at
        // both times for the previous vertex position; particles integrate their previous position over Delta.
        double TimeSeconds     = 0.0;
        double PrevTimeSeconds = 0.0;
        float  DeltaSeconds    = 0.0f; // TimeSeconds - PrevTimeSeconds; 0 on a reset

        // UE View.PreExposure: the scale every HDR write into the scene colour is multiplied by, so radiance is
        // stored in (roughly) exposed units and a 100 000 lx sun's highlights stay inside RGBA16F (65504). Readers
        // of the scene colour divide it back out (auto-exposure histogram, SceneComposite); a history written
        // last frame was stored at PrevPreExposure and is rescaled by PreExposure / PrevPreExposure.
        // The value comes from ScenePreExposure() — the ONE place it is decided — and is a power of two, so the
        // rescale is exactly 1 while it is kept and an exact 2^k on a switch.
        float PreExposure     = 1.0f; // a power of two
        float PrevPreExposure = 1.0f; // the view's previous frame's PreExposure; == PreExposure on a reset

        // None: the history textures and every Prev* above belong to the previous frame of this view. Otherwise
        // the temporal pass writes the current frame with no history blend (UE: bCameraCut).
        HistoryResetReason HistoryReset = HistoryResetReason::FirstFrame;

        [[nodiscard]] bool HistoryValid() const
        {
            return HistoryReset == HistoryResetReason::None;
        }

        // UE View.ClipToPrevClip: this frame's UNJITTERED clip space to the previous frame's. The one source of
        // the camera's motion of a pixel nothing wrote velocity for (the far plane when no sky draws), which
        // Common/Velocity.glslh DesertCameraVelocityAtInfinity derives from it: motion blur's Flatten
        // (MotionBlurParams) and DLSS's Streamline constants
        // (DLSSUpscaler, sl::Constants::clipToPrevClip) take it from here.
        [[nodiscard]] glm::mat4 ClipToPrevClip() const
        {
            return PrevViewProjection * InvViewProjection;
        }
    };

    // PURE. The rest cycle of @p frame (RestCycle above): the view's temporal cycle when the view draws no jitter
    // (TemporalMethod::None), none otherwise. The ONE decision of who integrates a stochastic signal at rest; no
    // system compares the method or the jitter itself.
    [[nodiscard]] constexpr RestCycle RestCycleOf( const ViewFrame& frame )
    {
        if ( frame.Method != TemporalMethod::None || frame.NoiseCycleLength == 0 )
            return {};
        return { .Length = frame.NoiseCycleLength,
                 .Phase  = static_cast<uint32_t>( frame.NoiseIndex % frame.NoiseCycleLength ) };
    }

    // PURE. The frame of a camera that is NOT a SceneViewState view — a shadow cascade's light camera, an editor
    // preview drawing one overlay with no temporal history: no jitter (the jittered matrices are the unjittered
    // ones), no previous frame (every Prev* equals the current value, HistoryReset FirstFrame), MaterialMipBias 0.
    // It exists so the camera block has ONE writer (ShaderProtocols::MakeCameraUB) whatever drives the camera.
    [[nodiscard]] ViewFrame MakeStillViewFrame( const glm::mat4& view, const glm::mat4& projection,
                                                const glm::vec3& cameraPosition, double timeSeconds );
} // namespace Desert::Graphic
