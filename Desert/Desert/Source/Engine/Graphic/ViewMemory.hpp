#pragma once

#include <Common/Settings/Scalability.hpp>
#include <Engine/Core/Formats/ImageFormat.hpp>
#include <Engine/Core/TextTemplate.hpp>
#include <Engine/Graphic/ShadowCascades.hpp>
#include <Engine/Graphic/PostProcessing/BloomConvolutionRules.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>

#include <algorithm>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <Common/Json/Detail/RflBridge.hpp>

namespace Desert::Graphic
{
    /**
     * @brief WHAT ONE VIEW (one SceneRenderer) HOLDS ON THE DEVICE — its profile and its render-target census.
     *
     * WHY A PROFILE. A SceneRenderer is built for two different jobs: a viewport of a level, and a preview
     * (asset thumbnail, the Details material ball, a UI element hosting a world). Before this, the only
     * per-view budget was the shadow quality; volumetric clouds, SSR and GI were gated by SCENE settings
     * read every frame, so a preview whose scene enabled clouds paid the cloud trace/history targets like a
     * level viewport. The profile is asked at CONSTRUCTION — the same reason ShadowQuality is (see
     * kNoShadowQuality): allocations happen in Init/Ensure*, and a per-scene flag toggled later is read by
     * nothing that allocates.
     *
     * WHY A CENSUS. A log line said "~245 bytes a pixel" and nothing could say WHICH targets made it up.
     * ViewTargetCensus lists every view-scaled and fixed per-view allocation by name, format and extent,
     * so the number has rows and a future format change (RGBA32F -> 16F) moves a pinned total in a test.
     * Every row cites the file that creates the target; a row whose format disagrees with its creator is
     * the defect this table exists to catch, so change them together.
     */
    struct ViewProfile
    {
        ShadowQuality Shadows;
        bool          VolumetricClouds       = true;
        bool          ScreenSpaceReflections = true;
        bool          GlobalIllumination     = true;
        // The shadow budget follows the machine's Shadows quality level (Scalability) instead of staying
        // `Shadows`. Only a level's viewport does: a preview or a thumbnail keeps its own small budget at
        // every level, because what it shows is one asset, not the world the level is about.
        bool ShadowsFollowQuality = false;
        // The view renders the scene's reflection captures (ReflectionCaptures/ReflectionCaptureRenderer.hpp): a
        // level's viewport does; a preview, a thumbnail and a capture's own face views read none.
        bool ReflectionCaptures = false;
        // The view IS a capture's face view: it draws the game scene only - no extension passes (the editor's
        // grid, gizmos and UI are not part of what a reflection shows).
        bool SceneCapture = false;
        // Reflections.DownsampleFactor (Scalability) of the view's SSR trace: its pixels per side per traced texel
        // (SSRRenderer::Prepare). SceneRenderer::BeginScene keeps it at the machine's Reflections level; 2 = the
        // High column (half resolution).
        uint32_t ReflectionDownsampleFactor = 2;
        // The view's bloom is the convolution (the volume's BloomMethod Convolution AND the view's post-process
        // names a kernel, BloomRenderer::PrepareConvolution): its two spectra are then held.
        // SceneRenderer::BeginScene keeps it; false (Gaussian, the chain alone) until then and in every constant
        // profile.
        bool BloomConvolution = false;
        // The view keeps a rest cycle (View/ViewFrame.hpp RestCycleOf active: no temporal method), so the
        // integrators with a history of their own hold its images beside that history (ScreenSpaceDenoiser's
        // CycleSum + CycleRange). SceneRenderer keeps it from the view frame; false in every constant profile.
        bool RestCycleHistories = false;

        bool operator==( const ViewProfile& ) const = default;
    };

    // A viewport of a level: every feature may be switched on by the scene, and its shadow budget is the
    // Shadows quality level's (kSceneShadowQuality until QualityState has published one — it is the High row).
    inline constexpr ViewProfile kSceneViewProfile{ kSceneShadowQuality, true, true, true, true, true };

    // A live preview (Details ball, mesh preview, UI render texture): one 1024 cascade, no SSR and no traced GI.
    // Clouds stay ON: a cloud material's preview IS its clouds (RT1b: with them off, all 53 cloud-material
    // thumbnails rendered an empty sky), and the cloud targets are only built when the preview scene has
    // clouds, so a preview without them pays nothing for the flag.
    inline constexpr ViewProfile kPreviewViewProfile{ kPreviewShadowQuality, true, false, false };

    // A one-shot capture (asset thumbnails, photogrammetry preview): the preview profile without the sun.
    inline constexpr ViewProfile kThumbnailViewProfile{ kNoShadowQuality, true, false, false };
    // A reflection capture's face view: the preview's one 1024 cascade (a 128-texel face shows no finer shadow),
    // its clouds, no SSR and no RSM-GI (UE captures without screen-space effects), no captures of its own.
    inline constexpr ViewProfile kReflectionCaptureViewProfile{
         kPreviewShadowQuality, true, false, false, false, false, true };

    // THE SHADOW BUDGET OF A QUALITY RESOLUTION — the Shadows rows of the Scalability table, in the units
    // ShadowQuality holds them (centimetres for the distance, like the table). `sunRayTraced` = the view's Shadows
    // method resolves to HardwareTraced: the sun's cascades are then only the low-detail ones the blended
    // programs sample (Shadows.RayTracedTranslucencyCascades / .RayTracedTranslucencyMapSize); the local lights'
    // atlas keeps Shadows.MapSize either way. `sunDistanceField` = the view's sun reads a distance-field shadow
    // past its last cascade (UE DistanceFieldShadowing: the CSM covers only the near range, r.Shadow.
    // DistanceFieldShadowDistance takes the rest): the cascades then end at min(Shadows.Distance,
    // Shadows.DistanceFieldCascadeDistance), the same cascade count and map size spent on the nearer range.
    [[nodiscard]] inline ShadowQuality ShadowQualityOf( const Common::Scalability::ResolvedQuality& quality,
                                                        const bool sunRayTraced, const bool sunDistanceField )
    {
        using Common::Scalability::Parameter;
        const auto  mapSize     = quality.As<uint32_t>( Parameter::ShadowMapSize );
        const float csmDistance = quality.As<float>( Parameter::ShadowDistance );
        const float dfDistance  = quality.As<float>( Parameter::ShadowDistanceFieldCascadeDistance );
        float       maxDistance = csmDistance;
        if ( sunDistanceField && dfDistance < csmDistance )
            maxDistance = dfDistance;
        return ShadowQuality{ sunRayTraced ? quality.As<uint32_t>( Parameter::ShadowRayTracedTranslucencyCascades )
                                           : quality.As<uint32_t>( Parameter::ShadowCascades ),
                              sunRayTraced ? quality.As<uint32_t>( Parameter::ShadowRayTracedTranslucencyMapSize )
                                           : mapSize,
                              maxDistance, mapSize, quality.As<float>( Parameter::ShadowFarDistance ) };
    }

    // THE RE-ALLOCATION RULE (UE re-creates its shadow depth targets when r.Shadow.* changes): the budget a
    // view must re-allocate its cascade maps to, or nullopt when what it holds is already right. A view whose
    // profile does not follow quality never re-allocates; a resolution QualityState never published
    // (Generation 0: a tool or test host that did not initialise it) is not a level, so the view keeps its own.
    // Pure, so the rule is tested without a device; SceneRenderer calls it when the quality generation moves.
    [[nodiscard]] inline std::optional<ShadowQuality>
    ShadowReallocation( const ViewProfile& profile, const Common::Scalability::ResolvedQuality& quality,
                        const bool sunRayTraced, const bool sunDistanceField = false )
    {
        if ( !profile.ShadowsFollowQuality || quality.Generation == 0 )
            return std::nullopt;
        const ShadowQuality wanted = ShadowQualityOf( quality, sunRayTraced, sunDistanceField );
        if ( wanted == profile.Shadows )
            return std::nullopt;
        return wanted;
    }

    /**
     * @brief THE EXTENT A VIEW BUILDS ITS TARGETS AT — its own surface's, never the window's.
     *
     * UE's FSceneViewFamily takes its size from the viewport it renders into. Ours read the WINDOW in
     * SceneRenderer::EnsureRendererResources, so every view — a 512 px thumbnail, the Details ball, the
     * main viewport before its panel was laid out — was first built at 4112x2578 on a large monitor
     * (2.1 GiB at 210.8 B/px) and shrank one frame later. The extent is a constructor argument so the
     * caller that owns the surface is the one that states it.
     */
    struct ViewExtent
    {
        uint32_t Width  = 0;
        uint32_t Height = 0;

        bool operator==( const ViewExtent& ) const = default;
    };

    // The largest side a render target may be asked for. This bound is not about LARGE sizes -- it is about
    // ABSURD ones, and they all arrive from the UI rather than from a programming error. ImGui hands out a
    // NEGATIVE float size for a panel that is mid-collapse, and `(uint32_t)-1.0f` is 4294967295; that number
    // reaches vmaCreateImage as an image extent, the allocation is refused with
    // VK_ERROR_INITIALIZATION_FAILED, and VK_CHECK_RESULT turns the refusal into a debugger break. 16384 is
    // what every desktop driver reports for maxImageDimension2D, so nothing legitimate is excluded.
    inline constexpr uint32_t kMaxViewExtentSide = 16384;

    /**
     * @brief Whether a requested view size is one render targets can actually be built at.
     *
     * A ZERO OR ABSURD SIZE MEANS "SKIP THIS RESIZE", NOT "BUILD A TARGET THAT SIZE". Every such size comes
     * from the window system or the UI, where it is a normal state and not a fault:
     *
     *   - a MINIMISED window reports 0x0 (GLFW's framebuffer size and the Vulkan surface extent both do);
     *   - a COLLAPSED dock panel reports 0 on ONE side only, which is why "width == 0 && height == 0" was
     *     the wrong test -- it let 0x720 and 1280x0 through;
     *   - a panel being dragged shut reports a negative float, which becomes a huge uint32_t on the cast.
     *
     * All three used to reach the allocator, where a 0-pixel or 4-billion-pixel image is refused and the
     * refusal breaks into the debugger. The size is the wrong thing to build from, so the caller skips it
     * and keeps the targets it has until a usable size arrives.
     */
    [[nodiscard]] constexpr bool IsUsableViewExtent( const uint32_t width, const uint32_t height ) noexcept
    {
        return width != 0 && height != 0 && width <= kMaxViewExtentSide && height <= kMaxViewExtentSide;
    }

    [[nodiscard]] constexpr bool IsUsableViewExtent( const ViewExtent& extent ) noexcept
    {
        return IsUsableViewExtent( extent.Width, extent.Height );
    }

    // What a surface reports when it has no size of its own and the swapchain's extent is what decides
    // (VkSurfaceCapabilitiesKHR::currentExtent, 0xFFFFFFFF on both sides).
    inline constexpr uint32_t kSurfaceExtentUndefined = 0xFFFFFFFFu;

    /**
     * @brief The extent a swapchain must be built at, or an UNUSABLE extent when the surface has no drawable
     * area and the rebuild has to be skipped.
     *
     * The surface decides, not the caller: this is why a resize to the window's last known size still ends up
     * 0x0 on a minimised window. VulkanSwapChain::CreateSwapChain overwrites the requested size with
     * `surfCaps.currentExtent` whenever the surface states one, so the ONLY question worth asking before a
     * rebuild is what the surface says right now. Answering it here, as a rule over two extents, is what lets
     * "minimised" be tested without a device.
     *
     * Returns the requested size only in the one case where the surface genuinely defers to it
     * (currentExtent == 0xFFFFFFFF on both sides, which Wayland reports).
     */
    [[nodiscard]] constexpr ViewExtent ResolveSurfaceExtent( const ViewExtent& reported,
                                                             const ViewExtent& requested ) noexcept
    {
        if ( reported.Width == kSurfaceExtentUndefined && reported.Height == kSurfaceExtentUndefined )
            return requested;
        return reported;
    }

    /**
     * @brief THE FRAME LOOP'S DRAWABLE-AREA GATE: whether this frame runs at all, and whether the answer
     *        is worth a line in the log.
     *
     * A MINIMISED WINDOW HAS NO IMAGE TO ACQUIRE, so a frame started now cannot finish: the acquire fails,
     * and the submit that follows it waits on a semaphore the acquire never signalled --
     * VUID-vkQueueSubmit-pWaitSemaphores-03238 -- and then presents whatever image index was left over.
     * Refusing the swapchain REBUILD (VulkanSwapChain::Rebuild) was only half of it; the frame itself has
     * to stand down, which is a decision the run loop makes before it acquires anything.
     *
     * THE STATE IS HERE, AND NOT A `bool` IN THE LOOP, BECAUSE OF THE LOG. "No drawable area" is true for
     * every frame of a minimise that lasts thirty seconds, and a line per frame is how the previous
     * behaviour buried its own cause: 72 identical errors in one live run, one per frame, for three
     * minimises. Announcing the TRANSITIONS makes it two lines per minimise, and makes "once per minimise"
     * a thing a test can hold this to rather than a thing a reader has to trust.
     *
     * No window and no device in the question: it takes the answer as a bool, so the transition machine is
     * testable on its own. What produces that bool is IsUsableViewExtent above, applied by each platform
     * window to the framebuffer size the window system reports (WindowsWindow and MacOSWindow, both in
     * HasDrawableArea) — the same predicate the swapchain refuses a rebuild on, so the loop and the
     * swapchain cannot disagree about what "minimised" means.
     */
    class DrawableAreaGate
    {
    public:
        struct Decision
        {
            /// The caller acquires nothing, records nothing, submits nothing and presents nothing.
            bool SkipFrame = false;
            /// This is the FIRST skipped frame of this minimise — say so once, here.
            bool AnnounceStop = false;
            /// The area came back and this frame runs — say so once, here.
            bool AnnounceResume = false;
        };

        [[nodiscard]] Decision Observe( const bool drawable ) noexcept
        {
            Decision decision;
            decision.SkipFrame      = !drawable;
            decision.AnnounceStop   = !drawable && !m_Skipping;
            decision.AnnounceResume = drawable && m_Skipping;
            m_Skipping              = !drawable;
            return decision;
        }

        /// Whether the loop is currently standing down. For a caller that has to answer the question
        /// without making a decision out of it.
        [[nodiscard]] bool IsSkipping() const noexcept
        {
            return m_Skipping;
        }

    private:
        bool m_Skipping = false;
    };

    // A view whose surface has no size yet: an editor viewport panel is sized by ImGui on its first frame,
    // after Scene::Init has built the renderer. Built at this and resized on that first frame, instead of
    // deferring the build: Init also rebinds the scene into the render graph over the systems the build
    // constructs, and every scene system and panel between Init and the first frame reaches those systems,
    // so "not built yet" would become a state all of them had to handle. 64 keeps every derived target
    // non-empty with room to spare (the smallest divisor in the census is 1/4 and
    // bloom's 6-level chain starts at 32 px) for 0.99 MiB of view-scaled targets.
    inline constexpr ViewExtent kUnsizedViewExtent{ 64, 64 };

    struct ViewTarget
    {
        std::string_view           Name;
        std::string_view           CreatedAt; // file that allocates it
        Core::Formats::ImageFormat Format;
        uint32_t                   Width          = 0;
        uint32_t                   Height         = 0;
        uint32_t                   Mips           = 1;
        uint32_t                   Count          = 1; // identical images (ping-pong pairs, cascades)
        bool                       ScalesWithView = true;

        [[nodiscard]] uint64_t Bytes() const
        {
            // One 2D image per level, asked of the format table rather than multiplied here, so a row whose
            // format is ever a block format is rounded to whole blocks like every other censused size.
            uint64_t total = 0;
            uint32_t w     = Width;
            uint32_t h     = Height;
            for ( uint32_t mip = 0; mip < Mips; ++mip )
            {
                total += Core::Formats::CalculateImageSize( w, h, Format );
                w = std::max( 1u, w / 2 );
                h = std::max( 1u, h / 2 );
            }
            return total * Count;
        }
    };

    namespace ViewMemoryDetail
    {
        [[nodiscard]] inline std::string_view FormatName( const Core::Formats::ImageFormat format )
        {
            using Core::Formats::ImageFormat;
            switch ( format )
            {
                case ImageFormat::RGBA8F:
                    return "RGBA8";
                case ImageFormat::RGBA16F:
                    return "RGBA16F";
                case ImageFormat::RGBA32F:
                    return "RGBA32F";
                case ImageFormat::R32F:
                    return "R32F";
                case ImageFormat::RG16F:
                    return "RG16F";
                case ImageFormat::R32_UINT:
                    return "R32UI";
                case ImageFormat::DEPTH24STENCIL8:
                    return "D24S8";
                case ImageFormat::DEPTH32F:
                    return "D32F";
                default:
                    return "other";
            }
        }

        [[nodiscard]] inline uint32_t Div( const uint32_t extent, const uint32_t divisor )
        {
            return std::max( 1u, extent / divisor );
        }

        [[nodiscard]] inline uint32_t MipCount( uint32_t w, uint32_t h )
        {
            uint32_t levels = 1;
            while ( w > 1 || h > 1 )
            {
                w = std::max( 1u, w / 2 );
                h = std::max( 1u, h / 2 );
                ++levels;
            }
            return levels;
        }
    } // namespace ViewMemoryDetail

    /// Every target a view holds at @p width x @p height once each feature its profile allows has run once,
    /// single-sampled. Debug-view-only targets (overdraw) and UI-requested ones (backdrop blur) are left
    /// out: they are not what a view costs by being open.
    [[nodiscard]] inline std::vector<ViewTarget> ViewTargetCensus( const ViewProfile& profile,
                                                                   const uint32_t width, const uint32_t height )
    {
        namespace F = ViewTargetFormats;
        using ViewMemoryDetail::Div;
        using ViewMemoryDetail::MipCount;

        std::vector<ViewTarget> rows;
        const auto              add = [&]( const ViewTarget& row ) { rows.push_back( row ); };

        // SceneRenderer::EnsureRendererResources.
        add( { "SceneTarget.Color", "SceneRenderer.cpp", F::kSceneColor, width, height } );
        add( { "SceneTarget.Depth", "SceneRenderer.cpp", F::kSceneDepth, width, height } );
        add( { "GBufferA.AlbedoMetallic", "SceneRenderer.cpp", F::kGBufferA, width, height } );
        add( { "GBufferB.NormalRoughness", "SceneRenderer.cpp", F::kGBufferB, width, height } );
        add( { "GBuffer.ShadingWord", "SceneRenderer.cpp", F::kGBufferShadingWord, width, height } );
        add( { "GBuffer.Emissive", "SceneRenderer.cpp", F::kGBufferEmissive, width, height } );
        add( { "GBuffer.Depth", "SceneRenderer.cpp", F::kGBufferDepth, width, height } );
        // Graph transients still cost their pooled memory while the view is open (like SMAA / Bloom below).
        add( { "SceneColorCopy", "SceneRendererFrameDeferred.cpp", F::kSceneColorCopy, width, height } );
        add( { "SSAO", "SceneRendererFrameDeferred.cpp", F::kSSAO, width, height } );
        // TAA1: the per-view velocity transient every depth-writing view pass writes (View/SceneViewState.hpp).
        add( { "Velocity", "SceneRenderer.cpp", F::kVelocity, width, height } );

        // Post stack, all built in Init.
        add( { "SilhouetteMask", "MeshRenderer.cpp", F::kSilhouetteMask, width, height } );
        // Graph transients of a frame that outlines a selection (editor); the pool keeps them while the view is open.
        add( { "JFA.Seed+Output", "SceneRendererFramePostFX.cpp", F::kJFASeed, width, height, 1, 3 } );
        add( { "Tonemap", "TonemapRenderer.cpp", F::kTonemap, width, height } );
        add( { "FXAA", "FXAARenderer.cpp", F::kFXAA, width, height } );
        add( { "SMAA.Edges+Weights", "SMAARenderer.cpp", F::kSMAAEdges, width, height, 1, 2 } );
        add( { "SMAA.Blend", "SMAARenderer.cpp", F::kSMAABlend, width, height } );
        {
            const uint32_t bw = Div( width, 2 );
            const uint32_t bh = Div( height, 2 );
            // The setup (half the view) is the convolution's input and result; the Gaussian (UE BM_SOG) adds its
            // five downsampled stages and a horizontal and a vertical blur target per stage, one texture each
            // (SceneRenderer::AddFrameBloom) - sized as a six-level chain, the most PostProcess.BloomQuality
            // keeps.
            const uint32_t stages = std::min( 6u /* BloomGaussian::kStageCount */, MipCount( bw, bh ) );
            add( { "Bloom.Setup+Stages", "SceneRendererFramePostFX.cpp", F::kBloom, bw, bh,
                   profile.BloomConvolution ? 1u : stages } );
            if ( !profile.BloomConvolution )
                add( { "Bloom.Blur.H+V", "SceneRendererFramePostFX.cpp", F::kBloom, bw, bh, stages, 2 } );
            if ( profile.BloomConvolution )
            {
                // BloomRenderer: the frame's spectrum (a graph transient, pooled while the view is open) and the
                // kernel's (kept between frames), both (2 N.x) x N.y at the plan's FFT size - the same function
                // the allocation asks (BloomConvolutionRules.hpp), so a 1080p view reads 2 x 32 MiB here and
                // there.
                const BloomFFTSize fft = BloomConvolutionFFTSize( bw, bh );
                add( { "Bloom.Spectrum", "BloomRenderer.cpp", F::kBloomSpectrum, 2 * fft.Width, fft.Height } );
                add( { "Bloom.KernelSpectrum", "BloomRenderer.cpp", F::kBloomSpectrum, 2 * fft.Width,
                       fft.Height } );
            }
        }
        add( { "LightShaft.PingPong", "LightShaftRenderer.cpp", F::kLightShaft, Div( width, 2 ), Div( height, 2 ),
               1, 2 } );
        {
            const uint32_t sw = Div( width, 2 );
            const uint32_t sh = Div( height, 2 );
            add( { "LensFlare.Source", "LensFlareRenderer.cpp", F::kLensFlare, sw, sh,
                   std::min( 5u /* LensFlareRenderer::kMaxSourceMips */, MipCount( sw, sh ) ) } );
            add( { "LensFlare.Feature", "LensFlareRenderer.cpp", F::kLensFlare, Div( width, 4 ),
                   Div( height, 4 ) } );
        }
        add( { "HeightFog", "HeightFogRenderer.cpp", F::kHeightFog, width, height } );

        if ( profile.VolumetricClouds )
        {
            // VolumetricCloudRenderer::EnsureTraceTargets: trace pair at a quarter, history pairs at half.
            add( { "Clouds.Trace+Guide", "VolumetricCloudRenderer.cpp", F::kCloudTrace, Div( width, 4 ),
                   Div( height, 4 ), 1, 2 } );
            add( { "Clouds.History+Guide x2", "VolumetricCloudRenderer.cpp", F::kCloudTrace, Div( width, 2 ),
                   Div( height, 2 ), 1, 4 } );
        }
        if ( profile.ScreenSpaceReflections )
        {
            const uint32_t factor = profile.ReflectionDownsampleFactor;
            add( { "SSR.Trace", "SSRRenderer.hpp", F::kSSRTrace, Div( width, factor ), Div( height, factor ) } );
            add( { "SSR.TraceRay", "SSRRenderer.hpp", F::kSSRTraceRay, Div( width, factor ),
                   Div( height, factor ) } );
            // ScreenSpaceDenoiser::DenoiseReflections: reconstruction + output (transients), the
            // history pair (accumulation + sample count, two slots).
            add( { "SSD.Reflections.Signal+Output", "ScreenSpaceDenoiser.hpp", F::kDenoiserSignal, width, height,
                   1, 2 } );
            add( { "SSD.Reflections.History x2", "ScreenSpaceDenoiser.hpp", F::kDenoiserSignal, width, height, 1,
                   2 } );
            add( { "SSD.Reflections.History.Count x2", "ScreenSpaceDenoiser.hpp", F::kDenoiserSampleCount, width,
                   height, 1, 2 } );
            // The rest cycle's sum and ranges beside the history, two slots (ScreenSpaceDenoiser kCycleSumFormat /
            // kCycleRangeFormat, both the signal's format), only in a view without a temporal method.
            if ( profile.RestCycleHistories )
                add( { "SSD.Reflections.Cycle (sum, range) x2", "ScreenSpaceDenoiser.hpp", F::kDenoiserSignal,
                       width, height, 1, 4 } );
        }
        if ( profile.GlobalIllumination )
        {
            // The traced GI's final gather (SoftwareTraced: the screen probes' integrate, graph transients, and
            // the view's temporal history set, two slots - SceneViewState ScreenProbeGatherHistory; ProbeVolume's
            // irradiance field gather writes graph transients of the same size and format instead).
            add( { "ScreenProbes.Diffuse+Specular+Backface", "ScreenProbeGather.cpp", F::kGIFinalGather, width,
                   height, 1, 3 } );
            add( { "ScreenProbes.History (diffuse, specular, backface) x2", "SceneViewState.cpp",
                   F::kGIFinalGather, width, height, 1, 6 } );
            add( { "ScreenProbes.HistoryGuide x2", "SceneViewState.cpp", F::kGIFinalGatherGuide, width, height, 1,
                   2 } );
            // The short-range AO's own history (half the G-buffer's extent, rounded up), two slots.
            add( { "ScreenProbes.ShortRangeAO x2", "SceneViewState.cpp", F::kGIShortRangeAO, Div( width, 2 ),
                   Div( height, 2 ), 1, 2 } );
        }
        if ( profile.Shadows.CascadeCount != 0 )
        {
            // MeshRenderer::SetupShadowPass — see ShadowAttachmentBytes.
            const uint32_t s = profile.Shadows.ShadowMapSize;
            const uint32_t n = profile.Shadows.CascadeCount;
            ViewTarget     depth{ "ShadowCascades.Depth", "MeshRenderer.cpp", F::kShadowDepth, s, s, 1, n };
            ViewTarget     cache{ "ShadowCascades.StaticCache", "MeshRenderer.cpp", F::kShadowDepth, s, s, 1, n };
            depth.ScalesWithView = cache.ScalesWithView = false;
            add( depth );
            add( cache );
        }
        return rows;
    }

    struct ViewMemoryTotals
    {
        uint64_t               ViewScaledBytes = 0;
        uint64_t               FixedBytes      = 0;
        [[nodiscard]] uint64_t Total() const
        {
            return ViewScaledBytes + FixedBytes;
        }
    };

    [[nodiscard]] inline ViewMemoryTotals SumViewTargets( const std::vector<ViewTarget>& rows )
    {
        ViewMemoryTotals totals;
        for ( const auto& row : rows )
            ( row.ScalesWithView ? totals.ViewScaledBytes : totals.FixedBytes ) += row.Bytes();
        return totals;
    }

    /// Bytes a pixel of the view costs, counting only view-scaled targets.
    [[nodiscard]] inline double ViewBytesPerPixel( const ViewProfile& profile, const uint32_t width,
                                                   const uint32_t height )
    {
        const auto totals = SumViewTargets( ViewTargetCensus( profile, width, height ) );
        return static_cast<double>( totals.ViewScaledBytes ) / ( static_cast<double>( width ) * height );
    }

    /// The FORECAST as a table, largest first — what the ViewMemory suite prints. The renderer logs the view's
    /// MEASURED ledger rows instead (FormatViewLedgerMemory, RT-LEDGER-3); this forecast only admits a new view.
    [[nodiscard]] inline std::string FormatViewTargetCensus( std::vector<ViewTarget> rows, const uint32_t width,
                                                             const uint32_t height )
    {
        std::sort( rows.begin(), rows.end(),
                   []( const ViewTarget& a, const ViewTarget& b ) { return a.Bytes() > b.Bytes(); } );
        const auto mib = []( const uint64_t bytes ) { return static_cast<double>( bytes ) / ( 1024.0 * 1024.0 ); };
        Common::Json::Value::Array lines;
        for ( const auto& row : rows )
        {
            lines.emplace_back( std::format( "  {:<26} {:<8} {:5}x{:<5} x{} mips{} {:9.2f} MiB  {}", row.Name,
                                             ViewMemoryDetail::FormatName( row.Format ), row.Width, row.Height,
                                             row.Count, row.Mips, mib( row.Bytes() ), row.CreatedAt ) );
        }
        const auto totals = SumViewTargets( rows );
        Common::Json::ObjectBuilder model;
        model.Set( "width", width )
             .Set( "height", height )
             .Set( "rows", Common::Json::Value( std::move( lines ) ) )
             .Set( "total",
                   std::format( "  total {:.2f} MiB = {:.2f} MiB view-scaled ({:.1f} B/px) + {:.2f} MiB fixed",
                                mib( totals.Total() ), mib( totals.ViewScaledBytes ),
                                static_cast<double>( totals.ViewScaledBytes ) /
                                     ( static_cast<double>( width ) * height ),
                                mib( totals.FixedBytes ) ) );
        static const Desert::Core::TextTemplate kCensus(
             "ViewTargetCensus", "view {{ width }}x{{ height }}\n{% for line in rows %}{{ line }}\n{% endfor %}"
                                 "{{ total }}\n" );
        return kCensus.RenderOrLog( Common::Json::Value( model.Build() ) );
    }
} // namespace Desert::Graphic
