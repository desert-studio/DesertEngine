#include <Engine/Graphic/SceneRenderState.hpp>
#include <Engine/Graphic/ShaderProtocols/Camera.hpp>
#include <Engine/Graphic/Systems/Scene/SceneFXSystem.hpp>
#include <Engine/Core/Scene.hpp>
#include <Engine/Graphic/Systems/Scene/PostProcessing/LocalExposureRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/PostProcessing/CombineLUTsRenderer.hpp>
#include <Engine/Core/RenderTask.hpp>
#include <Engine/Graphic/SceneRendererBetweenRecordings.hpp>
#include <Engine/Graphic/Systems/RayTracing/EmissiveLightsRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/MeshRenderer.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Engine/Graphic/Materials/MaterialInstance.hpp>
#include <Engine/Graphic/Render/StaticSceneSnapshot.hpp>
#include <Engine/Graphic/Render/InstancedSceneSnapshot.hpp>
#include <Engine/Graphic/VirtualGeometry/VirtualGeometryClusterView.hpp>
#include <Engine/Graphic/VirtualGeometry/VirtualGeometryRenderer.hpp>
#include <Engine/Graphic/PostProcessing/LocalExposureRules.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Graphic/TextureStreamingDemand.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/Deferred/SceneDepthResolveRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/Deferred/GraphColorResolveRenderer.hpp>
#include <Common/Core/DevInstruments.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Core/Projection.hpp>
#include <Engine/Graphic/MemoryReadout.hpp>
#include <Engine/Assets/SyncLoadLedger.hpp>
#include <Engine/Graphic/SceneRendererImpl.hpp>
#include <Engine/Graphic/RDG/GpuStat.hpp>
#include <Engine/Graphic/LocalShadows.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/PixelPack.hpp>
#include <Engine/Graphic/DisplayOutput.hpp>
#include <Engine/Graphic/SceneRendererFrame.hpp>
#include <Engine/Graphic/GraphImageImporter.hpp>
#include <Engine/Graphic/ImageFactory.hpp>
#include <Engine/Graphic/ViewSettings.hpp>
#include <Engine/Graphic/VisibilityCulling.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>
#include <Engine/Graphic/RenderConfig.hpp>
#include <Engine/Core/EngineContext.hpp>

#include <Engine/Graphic/ViewBudgetGate.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <Common/Core/Algorithms/ScopeExit.hpp>
#include <Common/Core/Memory/FrameArena.hpp>

#include <Common/Core/Profiler.hpp>


#include <algorithm>
#include <bit>
#include <functional>
#include <initializer_list>
#include <memory>
#include <array>
#include <optional>
#include <atomic>
#include <chrono>
#include <format>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Engine/Graphic/ReflectionCaptures/ReflectionCaptureRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/Debug/DebugDrawRenderer.hpp>
#include <Engine/Graphic/PostProcessing/AutoExposureRules.hpp>
#include <Engine/Graphic/WorldParameterTable.hpp>
#include <Engine/Graphic/Materials/SceneResources.hpp>

#include <cstring>
#include <Engine/Core/ShaderCompiler/ShaderGraphBindings.hpp>
#include <Engine/Runtime/Services/Image/ImageService.hpp>
#include <Engine/Runtime/Services/Lights/IesProfileService.hpp>
#include <Engine/Runtime/Services/Lights/RectLightLtcService.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>
#include <Engine/Core/WorldTime.hpp>
#include <Common/Json/Detail/RflBridge.hpp>

namespace Desert::Graphic
{
    void SceneRendererImpl::Init()
    {
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        // Init runs on the first scene AND on every scene after it — see the header for the two lifetimes
        // this splits into and the rule that separates them. The timings are logged because the cost of
        // this call is what Г11 was about and a claim about it should be readable from any run's log
        // rather than re-measured.
        const auto started = std::chrono::steady_clock::now();

        const bool built = EnsureRendererResources();

        const auto resourcesDone = std::chrono::steady_clock::now();

        RebindScene();

        const auto done = std::chrono::steady_clock::now();

        const auto ms = []( auto from, auto to )
        { return std::chrono::duration<float, std::milli>( to - from ).count(); };

        // The pipeline number is the SHARED CACHE's size and not this renderer's pipeline count — most
        // systems still build their own with GraphicsPipeline::Create rather than asking the cache, so the
        // total is several times larger. Printed anyway, and named accurately, because it is the one
        // pipeline number that can be read without a graphics debugger and it moves when the cache is
        // wrongly dropped.
        if ( built )
        {
            // The build is staged (AdvanceRendererBuild), so "built in" is the stages' sum wherever they ran
            // and "of it here" is what THIS call still had to do; the worst stage is the frame an owner that
            // advances one stage per tick actually pays.
            LOG_INFO( "[SceneRenderer] View '{}' built in {:.1f} ms over {} stages ({:.1f} ms of it here; worst "
                      "stage '{}' {:.1f} ms; {} systems, {} cached pipelines) and bound its first scene in "
                      "{:.1f} ms.",
                      m_ViewResources.GetName(), m_RendererBuildMs, m_RendererBuildStage,
                      ms( started, resourcesDone ), m_RendererBuildWorstStage, m_RendererBuildWorstMs,
                      m_RenderSystemOrder.size(), m_PipelineCache.Size(), ms( resourcesDone, done ) );
        }
        else
        {
            LOG_INFO( "[SceneRenderer] View '{}' rebound to a new scene in {:.1f} ms ({} systems and "
                      "{} cached pipelines kept).",
                      m_ViewResources.GetName(), ms( started, done ), m_RenderSystemOrder.size(),
                      m_PipelineCache.Size() );
        }

        // THE LEDGER, ONCE PER SCENE LOAD, IN THE LOG. Scene load is the moment the population changes and
        // the only moment anybody has ever wanted this number: "the editor keeps growing" is a claim about
        // successive loads, and until now the only instrument for it was the process's RSS, which mixes
        // device memory, the asset layer's CPU copies and the allocator's own slack. A line per load makes
        // the growth attributable to an owner instead of merely visible. See Graphic/ResourceLedger.hpp.
        // THE FOUR READOUTS BELOW ARE THE INSTRUMENT; the ledgers they read are not all of them (see
        // Common/Core/DevInstruments.hpp: ResourceLedger is the OWNERSHIP mechanism and stays). What a
        // shipping build drops is the reporting — four multi-line strings built and formatted at every
        // scene load for a reader who is not there.
#if DESERT_DEV_INSTRUMENTS
        if ( built && m_TargetFramebuffer )
        {
            const uint32_t viewW = m_TargetFramebuffer->GetFramebufferWidth();
            const uint32_t viewH = m_TargetFramebuffer->GetFramebufferHeight();
            // MEASURED: the view's ledger rows and its scene's, not the ViewTargetCensus forecast (RT-LEDGER-3).
            LOG_INFO( "[ViewMemory] view '{}' {}x{} ledger: {}", m_ViewResources.GetName(), viewW, viewH,
                      FormatViewLedgerMemory( TakeLedgerMemory() ) );
        }
        LOG_INFO( "[Resources] {}", ResourceLedger::Report() );

        // THE OTHER TWO NUMBERS, BESIDE IT, AT THE SAME MOMENT — because the line above was measured
        // BLIND to the thing that grows. Between the control scene and a 50 179-entity world the ledger
        // total moved 677 829 bytes (0.15 %) while the process grew 315 MB, and nothing in the log said
        // so. Printed here rather than somewhere new for the reason this site was chosen in the first
        // place: scene load is the moment the population changes, and three numbers taken at different
        // moments cannot be subtracted from each other.
        LOG_INFO( "[Memory] {}", MemoryReadout::Take().Report() );
        LOG_INFO( "[Memory] {}", MemoryWatch::Report() );
        // AND WHAT LOADING THIS SCENE COST IN BLOCKING READS, split by phase. A scene switch during play
        // is the case this line was written for: the boot's total is expected and large, and an in-frame
        // count that is not zero after it names a hitch.
        LOG_INFO( "[SyncLoad] {}", Assets::SyncLoadLedger::Report() );
#endif
    }

    void SceneRendererImpl::ApplySceneSampleCount( const uint32_t samples )
    {
        if ( !m_TargetFramebuffer || m_TargetFramebuffer->GetSpecification().Samples == samples )
            return;

        // THE ANTI-ALIASING METHOD CHANGED THE SAMPLE COUNT: the same path as a resize. The frames in flight
        // finish, the scene target is recreated at the new count, and the two MSAA-only helpers (DepthExpand,
        // SceneDepthResolve) rebuild for it. Pipelines are not rebuilt: each binds its variant for the open
        // render pass's count (VulkanPipeline::GetVkPipelineFor, resolved against the open pass).
        const uint32_t before = m_TargetFramebuffer->GetSpecification().Samples;
        Renderer::GetInstance().WaitDeviceIdle();
        if ( const auto set = m_TargetFramebuffer->SetSamples( samples ); !set )
        {
            LOG_ERROR( "[SceneRenderer] the scene target was not recreated at {}x: {}", samples, set.GetError() );
            return;
        }
        if ( const auto& expand = m_Systems.DepthExpand )
            if ( const auto init = expand->Initialize(); !init )
                LOG_ERROR( "[SceneRenderer] DepthExpand unavailable at {}x: {}", samples, init.GetError() );
        if ( const auto& resolve = m_Systems.SceneDepthResolve )
            if ( const auto init = resolve->Initialize(); !init )
                LOG_ERROR( "[SceneRenderer] SceneDepthResolve unavailable at {}x: {}", samples, init.GetError() );
        LOG_INFO( "[SceneRenderer] scene samples {}x -> {}x (anti-aliasing method)", before, samples );
    }

    bool SceneRendererImpl::EnsureRendererResources()
    {
        if ( m_RendererResourcesBuilt )
            return false;

        // Whatever an owner already advanced ahead of time (AdvanceRendererBuild) is not rebuilt; the rest
        // is built here, in this call.
        while ( !AdvanceRendererBuild() )
        {
        }
        m_RendererResourcesBuilt = true;
        return true;
    }

    bool SceneRendererImpl::AdvanceRendererBuild()
    {
        if ( m_RendererBuildDone )
            return true;

        const auto  started = std::chrono::steady_clock::now();
        const char* stage   = BuildRendererStage( m_RendererBuildStage );
        if ( stage == nullptr )
        {
            m_RendererBuildDone = true;
            return true;
        }
        const float ms =
             std::chrono::duration<float, std::milli>( std::chrono::steady_clock::now() - started ).count();
        m_RendererBuildMs += ms;
        if ( ms >= m_RendererBuildWorstMs )
        {
            m_RendererBuildWorstMs    = ms;
            m_RendererBuildWorstStage = stage;
        }
        ++m_RendererBuildStage;
        return false;
    }

    const char* SceneRendererImpl::BuildRendererStage( std::size_t stage )
    {
        // EVERYTHING BUILT BELOW BELONGS TO THIS RENDERER, and one scope says so for all of it. This
        // function and the twenty render systems it constructs create roughly a hundred and twenty device
        // objects — framebuffers, LUT images, pipelines and the materials the passes own — across twenty
        // files, and none of them is rebuildable from a file. Claiming them individually would mean
        // editing twenty files to answer one question, and the twenty-first system would be attributed by
        // nobody. See Engine/Graphic/ResourceLedger.hpp.
        //
        // A texture or mesh lazily built INSIDE this window is still the asset's: the services claim
        // theirs explicitly after the build, and an explicit claim overrides the ambient one.
        // AND TO THIS VIEW (RT-LEDGER-3): the rows carry the view's instance, and the view's budget
        // (HeldBytes) is those rows measured, not the ViewTargetCensus forecast of them.
        const ResourceAttributionScope owned = OpenViewLedgerScope();

        // ONE STAGE PER CALL, in the order the systems depend on each other: the post chain is wired to
        // framebuffers the earlier stages made, so a later stage reads its predecessors from m_Systems.
        switch ( stage )
        {
            case 0:
            {
                // The surface's size, never the window's: see ViewExtent.
                const uint32_t width  = m_ViewExtent.Width;
                const uint32_t height = m_ViewExtent.Height;
                // The render set starts at the output extent; the first frame's split resizes it
                // (ResizeRenderTargets).
                m_RenderExtent = m_ViewExtent;

                // Framebuffer. MSAA applies HERE only: every scene system renders into this target at N samples
                // and the render pass resolves to single-sample for the post stack. The count follows the
                // anti-aliasing method every frame (ApplySceneSampleCount, from BeginScene); this is the count it
                // starts at.
                //
                // ONE SAMPLE HERE, whatever the machine chose: MSAA applies only on the forward path (AA2,
                // Scalability::ResolveAntiAliasingForPath) and no scene — so no path — is known until the first
                // BeginScene, which raises the count for a forward scene under MSAA. Starting at 1 means a
                // deferred scene never allocates a multisampled target it cannot use.
                FramebufferSpecification fbSpec;
                fbSpec.DebugName = "Composite framebuffer";
                fbSpec.Samples   = 1;
                fbSpec.Attachments.Attachments.emplace_back( ViewTargetFormats::kSceneColor );
                // DEPTH32F, AND THE FLOAT IS THE POINT. Reversed-Z (Core/Projection.hpp) works by lining the
                // 1/z curve up against the float exponent so the two cancel; on a UNORM24 attachment, which
                // quantizes uniformly in NDC, reversing the range just relabels the same 2^24 levels and buys
                // literally nothing. This was DEPTH24STENCIL8, and no pass in the engine enables a stencil test,
                // so the packed stencil byte was paying for nothing either.
                fbSpec.Attachments.Attachments.emplace_back( ViewTargetFormats::kSceneDepth );

                m_TargetFramebuffer = Graphic::Framebuffer::Create( fbSpec );
                m_TargetFramebuffer->Resize( width, height );

                // Deferred G-buffer (populated only when SceneSettings::RenderPath == Deferred; allocated always
                // so the toggle is live). GBufferA = Albedo.rgb + Metallic.a (RGBA8F); GBufferB = Normal.rgb +
                // Roughness.a (kGBufferB); slot 2 = the shading word (R32_UINT, ShadingModelContract.glslh). World
                // position is not stored: readers rebuild it from the depth attachment
                // (Common/ReconstructPosition.glslh); shared depth.
                FramebufferSpecification gbufferSpec;
                gbufferSpec.DebugName = "GBuffer";
                gbufferSpec.Attachments.Attachments.emplace_back(
                     ViewTargetFormats::kGBufferA ); // GBufferA Albedo+Metallic
                gbufferSpec.Attachments.Attachments.emplace_back(
                     ViewTargetFormats::kGBufferB ); // GBufferB Normal+Roughness
                gbufferSpec.Attachments.Attachments.emplace_back(
                     ViewTargetFormats::kGBufferShadingWord ); // shading word (uint)
                gbufferSpec.Attachments.Attachments.emplace_back(
                     ViewTargetFormats::kGBufferEmissive ); // GBufferEmissive (HDR self-illum)
                // DEPTH32F for the same reason as the forward target above — and it is this attachment the
                // height fog reads back as a texture, so its precision is the precision of every distance it
                // reconstructs.
                gbufferSpec.Attachments.Attachments.emplace_back( ViewTargetFormats::kGBufferDepth );
                // The colours are storage images too: "Grass: Coverage Merge" blends the grass into them in place.
                for ( FramebufferAttachment& colour : gbufferSpec.Attachments.Attachments )
                    colour.Storage = colour.Format != ViewTargetFormats::kGBufferDepth;
                m_GBuffer = Graphic::Framebuffer::Create( gbufferSpec );
                m_GBuffer->Resize( width, height );

                // NOTE: SSR resources are deliberately NOT created here — see EnsureSSRResources(). Every
                // PreviewViewport (asset thumbnails, the Details mesh preview) builds its OWN SceneRenderer, so
                // anything allocated in this constructor is paid for once PER PREVIEW, and a preview never turns
                // SSR on. They are allocated on first actual use instead (the traced GI's caches likewise, in
                // AddFrameTracedGI).

                // Scene systems render into the shared target framebuffer; post-process systems form an
                // explicit chain (Mesh silhouette mask -> Jump Flood outline -> Tonemap).
                RegisterSystem<System::SkyboxRenderer>( m_Systems.Skybox, this, m_TargetFramebuffer );
                RegisterSystem<System::MeshRenderer>( m_Systems.Mesh, this, m_TargetFramebuffer );
                RegisterSystem<System::JumpFloodOutlineRenderer>( m_Systems.JumpFlood, this, m_TargetFramebuffer );
                return "Targets";
            }
            case 1:
            {
                // NAMED AND SURVIVED, NOT VERIFIED. `DESERT_VERIFY( false )` stood at each of the nine sites
                // below, so a render system that refused to initialise took the whole process with it — and
                // after Г22 that became REACHABLE for the first time: a typo in StaticMeshLit.shader now
                // produces an honest refusal from MeshRenderer::Initialize, which this line then turned into a
                // crash. The engine already has the rule for this one rung lower — VulkanRendererAPI::
                // BindGraphicsPipeline skips every draw through a pipeline that was not built — so a system
                // that could not initialise means its passes draw nothing, not that the editor vanishes.
                if ( !m_Systems.Skybox->Initialize() )
                    LOG_ERROR( "[SceneRenderer] the skybox system did not initialise; the sky will not draw." );
                return "Skybox";
            }
            case 2:
            {
                const auto& meshSystem = m_Systems.Mesh;
                if ( !meshSystem->Initialize() )
                    LOG_ERROR( "[SceneRenderer] the mesh system did not initialise; meshes will not draw." );
                return "Mesh";
            }
            case 3:
            {
                const auto& meshSystem = m_Systems.Mesh;
                // GPU terrain (tessellated patch grid; opaque geometry, depth-tested with the meshes).
                RegisterSystem<System::TerrainRenderer>( m_Systems.Terrain, this, m_TargetFramebuffer );
                const auto& terrainSystem = m_Systems.Terrain;
                if ( const auto init = terrainSystem->Initialize(); !init )
                {
                    LOG_ERROR( "[SceneRenderer] the terrain system did not initialise; terrain will not draw: {}",
                               init.GetError() );
                }
                // The terrain casts into the sun's cascades from inside the mesh renderer's cascade passes, which
                // own and clear those targets (IShadowCaster says why it is not a pass of its own).
                else if ( const auto caster =
                               terrainSystem->CreateShadowPipeline( meshSystem->GetCascadeFramebuffer() );
                          !caster )
                {
                    LOG_ERROR( "[SceneRenderer] the terrain will not cast shadows: {}", caster.GetError() );
                }
                else
                {
                    meshSystem->AddShadowCaster( terrainSystem );
                }

                // The landscape grass (GRASS-GPU): generated per view before the cascades, drawn by the mesh
                // renderer's instanced cells (GrassRenderer::AddFrame).
                RegisterSystem<System::GrassRenderer>( m_Systems.Grass, this, m_TargetFramebuffer );
                if ( const auto init = m_Systems.Grass->Initialize(); !init )
                {
                    LOG_ERROR( "[SceneRenderer] the grass system did not initialise; landscape grass will not "
                               "grow: {}",
                               init.GetError() );
                }
                // Its visibility buffer (GRASS-VIS): without it the view refuses the grass visibility buffer path
                // (Core::GrassRasterPath) by this error.
                if ( const auto init = m_GrassVisibility.Initialize(); !init )
                {
                    LOG_ERROR( "[SceneRenderer] no grass visibility buffer; the grass keeps the G-buffer path: {}",
                               init.GetError() );
                }

                // The water surface (WATER-W6): drawn by its own deferred node (AddFrameWater), after the scene
                // copy.
                // The Water module's pass (SingleLayerWaterPass.hpp); none registered = no water in this
                // executable.
                if ( const System::SingleLayerWaterPassFactory make = System::SingleLayerWaterPassFactorySlot() )
                {
                    std::shared_ptr<System::ISingleLayerWaterPass> created = make( this, m_TargetFramebuffer );
                    TrackRenderSystem( m_Systems.Water.get(), created.get() );
                    m_Systems.Water = std::move( created );
                }
                if ( !m_Systems.Water )
                {
                    LOG_INFO( "[SceneRenderer] no Water module: the scene has no water pass" );
                }
                else if ( const auto init = m_Systems.Water->Initialize(); !init )
                {
                    LOG_ERROR( "[SceneRenderer] the water system did not initialise; water will not draw: {}",
                               init.GetError() );
                }
                return "Terrain";
            }
            case 4:
            {
                const auto& meshSystem      = m_Systems.Mesh;
                const auto& jumpFloodSystem = m_Systems.JumpFlood;
                if ( !jumpFloodSystem->Initialize() )
                    LOG_ERROR(
                         "[SceneRenderer] the outline system did not initialise; selection outlines are off." );

                // Feed the silhouette mask (produced by the mesh system) into the Jump Flood outline.
                jumpFloodSystem->SetMaskFramebuffer( meshSystem->GetSilhouetteMaskFramebuffer() );
                return "JumpFlood";
            }
            case 5:
            {
                // The tonemap reads the frame's post input, or the outline's transient output when something is
                // outlined (AddFrameJumpFlood); its own image is sized from the scene target here.
                RegisterSystem<System::TonemapRenderer>( m_Systems.Tonemap, this, m_TargetFramebuffer );
                const auto& tonemapSystem = m_Systems.Tonemap;
                if ( !tonemapSystem->Initialize() )
                    LOG_ERROR(
                         "[SceneRenderer] the tonemap system did not initialise; the viewport stays black." );
                // The grade table the tonemap samples (UE CombineLUTs), baked each frame from the view's grade.
                RegisterSystem<System::CombineLUTsRenderer>( m_Systems.CombineLUTs, this, m_TargetFramebuffer );
                const auto& combineLUTs = m_Systems.CombineLUTs;
                if ( const auto lut = combineLUTs->Initialize(); !lut )
                    LOG_ERROR( "[SceneRenderer] the colour-grading table did not initialise: {}", lut.GetError() );
                return "Tonemap";
            }
            case 6:
            {
                // Backdrop blur: a blurred snapshot of the scene colour the UI canvas samples for "glass" panels.
                // Runs before the UI extension point (whose passes write into this same target, so it cannot
                // sample it directly).
                RegisterSystem<System::BackdropBlurRenderer>( m_Systems.BackdropBlur, this, m_TargetFramebuffer );
                if ( const auto& backdropSystem = m_Systems.BackdropBlur; !backdropSystem->Initialize() )
                {
                    LOG_WARN( "Backdrop blur unavailable — UI glass panels will draw as flat tint" );
                }
                return "BackdropBlur";
            }
            case 7:
            {
                // Bloom reads the HDR scene color and produces UE's six-Gaussian (or convolution) glow the tonemap
                // adds in.
                RegisterSystem<System::BloomRenderer>( m_Systems.Bloom, this, m_TargetFramebuffer );
                const auto& bloomSystem = m_Systems.Bloom;
                if ( !bloomSystem->Initialize() )
                    LOG_ERROR(
                         "[SceneRenderer] the bloom system did not initialise; the scene renders without glow." );
                return "Bloom";
            }
            case 8:
            {
                // Light shafts: the atmosphere sun's screen-space streaks, masked and radially blurred from the
                // HDR scene colour; tonemap adds them in the way it adds bloom. Non-fatal: a sky without streaks
                // must never take a scene down.
                RegisterSystem<System::LightShaftRenderer>( m_Systems.LightShaft, this, m_TargetFramebuffer );
                const auto& lightShaftSystem = m_Systems.LightShaft;
                if ( !lightShaftSystem->Initialize() )
                    LOG_WARN( "[SceneRenderer] Light shaft system unavailable." );
                return "LightShaft";
            }
            case 9:
            {
                // Lens flare: the camera's own response to the sun disc — ghosts, halo and streak gathered from
                // the same HDR scene colour, added in by the tonemap the way bloom is. Non-fatal, like the shafts.
                RegisterSystem<System::LensFlareRenderer>( m_Systems.LensFlare, this, m_TargetFramebuffer );
                const auto& lensFlareSystem = m_Systems.LensFlare;
                if ( const auto flareInit = lensFlareSystem->Initialize(); !flareInit )
                    LOG_WARN( "[SceneRenderer] Lens flare system unavailable: {}", flareInit.GetError() );
                return "LensFlare";
            }
            case 10:
            {
                // SSAO (fullscreen G-buffer -> AO factor). Its target is a per-frame graph transient
                // (AddFrameSSAO); the deferred Composite reads it. Deferred only. Non-fatal.
                RegisterSystem<System::SSAORenderer>( m_Systems.SSAO, this, m_TargetFramebuffer );
                if ( !m_Systems.SSAO->Initialize() )
                    LOG_WARN( "[SceneRenderer] SSAO system unavailable." );
                return "SSAO";
            }
            case 11:
            {
                // The G-buffer depth into a multisampled scene depth (Deferred: DepthExpand); nothing is built at
                // MSAA 1.
                RegisterSystem<System::DepthExpandRenderer>( m_Systems.DepthExpand, this, m_TargetFramebuffer );
                if ( const auto expandInit = m_Systems.DepthExpand->Initialize(); !expandInit )
                    LOG_ERROR( "[SceneRenderer] DepthExpand unavailable (deferred depth at MSAA): {}",
                               expandInit.GetError() );
                return "DepthExpand";
            }
            case 12:
            {
                // The multisampled scene depth into the 1x depth compute passes sample (Scene: DepthResolve); MSAA
                // > 1 only.
                RegisterSystem<System::SceneDepthResolveRenderer>( m_Systems.SceneDepthResolve, this,
                                                                   m_TargetFramebuffer );
                if ( const auto resolveInit = m_Systems.SceneDepthResolve->Initialize(); !resolveInit )
                    LOG_ERROR( "[SceneRenderer] SceneDepthResolve unavailable (fog and clouds at MSAA): {}",
                               resolveInit.GetError() );
                return "SceneDepthResolve";
            }
            case 13:
            {
                // The sample-0 shader resolve of the scene target's SampleZero graph colours (the view's velocity
                // at MSAA).
                RegisterSystem<System::GraphColorResolveRenderer>( m_Systems.GraphColorResolve, this,
                                                                   m_TargetFramebuffer );
                if ( const auto colorResolveInit = m_Systems.GraphColorResolve->Initialize(); !colorResolveInit )
                    LOG_ERROR(
                         "[SceneRenderer] GraphColorResolve unavailable (velocity at MSAA reads zero motion): {}",
                         colorResolveInit.GetError() );
                return "GraphColorResolve";
            }
            case 14:
            {
                RegisterSystem<System::CopyRenderer>( m_Systems.SceneColorCopy, this, m_TargetFramebuffer );
                if ( !m_Systems.SceneColorCopy->Initialize() )
                    LOG_WARN( "[SceneRenderer] Scene-color copy system unavailable (glass refraction off)." );

                RegisterSystem<System::VelocityViewRenderer>( m_Systems.VelocityView, this, m_TargetFramebuffer );
                if ( const auto velocityViewInit = m_Systems.VelocityView->Initialize(); !velocityViewInit )
                    LOG_ERROR( "[SceneRenderer] Velocity view mode unavailable: {}", velocityViewInit.GetError() );
                return "SceneColorCopy";
            }
            case 15:
            {
                RegisterSystem<System::VelocityViewRenderer>( m_Systems.VelocityView, this, m_TargetFramebuffer );
                if ( const auto velocityViewInit = m_Systems.VelocityView->Initialize(); !velocityViewInit )
                    LOG_ERROR( "[SceneRenderer] Velocity view mode unavailable: {}", velocityViewInit.GetError() );
                RegisterSystem<System::IndirectViewRenderer>( m_Systems.IndirectView, this, m_TargetFramebuffer );
                if ( const auto indirectViewInit = m_Systems.IndirectView->Initialize(); !indirectViewInit )
                    LOG_ERROR( "[SceneRenderer] Indirect view mode unavailable: {}", indirectViewInit.GetError() );
                return "VelocityView";
            }
            case 16:
            {
                // Atmosphere and fog: aerial perspective on opaque with exponential height fog over it — one
                // compute evaluation of the opaque depth and its apply, once the opaque scene is complete and
                // before every translucent draw, which fogs itself from the parameter block this system publishes.
                // Non-fatal: neither must ever take a scene down.
                RegisterSystem<System::HeightFogRenderer>( m_Systems.HeightFog, this, m_TargetFramebuffer );
                if ( const auto fogInit = m_Systems.HeightFog->Initialize(); !fogInit )
                    LOG_WARN( "[SceneRenderer] Height fog system unavailable: {}", fogInit.GetError() );
                // The volumetric fog (froxel grid) the height fog composes; non-fatal like it.
                RegisterSystem<System::VolumetricFogRenderer>( m_Systems.VolumetricFog, this,
                                                               m_TargetFramebuffer );
                if ( const auto volumeInit = m_Systems.VolumetricFog->Initialize(); !volumeInit )
                    LOG_WARN( "[SceneRenderer] Volumetric fog system unavailable: {}", volumeInit.GetError() );
                // The heterogeneous volumes (smoke, steam, fire); non-fatal like the fog.
                RegisterSystem<System::HeterogeneousVolumeRenderer>( m_Systems.HeterogeneousVolume, this,
                                                                     m_TargetFramebuffer );
                if ( const auto smokeInit = m_Systems.HeterogeneousVolume->Initialize(); !smokeInit )
                    LOG_WARN( "[SceneRenderer] Heterogeneous volume system unavailable: {}", smokeInit.GetError() );
                // The translucency lighting volume the lit particles read; non-fatal like the fog.
                RegisterSystem<System::TranslucencyLightingVolumeRenderer>( m_Systems.TranslucencyLightingVolume,
                                                                            this, m_TargetFramebuffer );
                if ( const auto tlvInit = m_Systems.TranslucencyLightingVolume->Initialize(); !tlvInit )
                    LOG_WARN( "[SceneRenderer] Translucency lighting volume unavailable: {}",
                              tlvInit.GetError() );
                return "HeightFog";
            }
            case 17:
            {
                // Volumetric clouds: a march through a spherical shell, issued outside the graph
                // (VolumetricCloudRenderer::DeclareFrameNodes) with one composite pass in the translucency, above
                // the fog and below the particles by the order of AddFrameTranslucency's calls. Non-fatal: a
                // missing sky must never take a scene down.
                RegisterSystem<System::VolumetricCloudRenderer>( m_Systems.VolumetricCloud, this,
                                                                 m_TargetFramebuffer );
                if ( const auto cloudInit = m_Systems.VolumetricCloud->Initialize(); !cloudInit )
                    LOG_WARN( "[SceneRenderer] Volumetric cloud system unavailable: {}", cloudInit.GetError() );
                // The falling rain (weather, beside the clouds): one translucent pass after the particles. Non-fatal.
                RegisterSystem<System::RainStreakRenderer>( m_Systems.RainStreaks, this, m_TargetFramebuffer );
                if ( const auto rainInit = m_Systems.RainStreaks->Initialize(); !rainInit )
                    LOG_WARN( "[SceneRenderer] Rain streaks unavailable: {}", rainInit.GetError() );
                return "VolumetricCloud";
            }
            case 18:
            {
                // GPU particles: compute-simulated sprites drawn by AddFrameTranslucency. Non-fatal.
                // The VFX module's FX system (SceneFXSystem.hpp); none registered = no particles in this
                // executable.
                if ( const System::SceneFXSystemFactory make = System::SceneFXSystemFactorySlot() )
                {
                    std::shared_ptr<System::ISceneFXSystem> created = make( this, m_TargetFramebuffer );
                    TrackRenderSystem( m_Systems.Particle.get(), created.get() );
                    m_Systems.Particle = std::move( created );
                }
                if ( !m_Systems.Particle )
                {
                    LOG_INFO( "[SceneRenderer] no VFX module: the scene has no particle system" );
                }
                else if ( const auto init = m_Systems.Particle->Initialize(); !init )
                {
                    LOG_WARN( "[SceneRenderer] Particle system unavailable: {}", init.GetError() );
                }
                return "Particle";
            }
            case 19:
            {
                // Deferred lighting (fullscreen G-buffer shade + debug view). Runs in the manual chain, only when
                // RenderPath == Deferred. Non-fatal if it fails to init (deferred path is simply unavailable).
                RegisterSystem<System::DeferredLightingRenderer>( m_Systems.DeferredLighting, this,
                                                                  m_TargetFramebuffer );
                // A program only some Shadows methods need failing refuses those methods by name
                // (DeferredLightingRenderer::Refusals, read by every ResolveRenderMethods), not the whole path.
                const auto& deferred = m_Systems.DeferredLighting;
                if ( const auto deferredInit = deferred->Initialize(); !deferredInit )
                    LOG_WARN( "[SceneRenderer] Deferred lighting system unavailable: {}",
                              deferredInit.GetError() );
                RefuseShadowPrograms( deferred->Refusals() );
                // The screen-space subsurface scatter (SSS-PROFILE): without it the profile materials shade unsplit.
                RegisterSystem<System::SubsurfaceRenderer>( m_Systems.Subsurface, this, m_TargetFramebuffer );
                if ( const auto subsurfaceInit = m_Systems.Subsurface->Initialize(); !subsurfaceInit )
                    LOG_ERROR( "[SceneRenderer] Subsurface scattering unavailable: {}", subsurfaceInit.GetError() );
                return "DeferredLighting";
            }
            case 20:
            {
                const auto& tonemapSystem = m_Systems.Tonemap;
                // Auto-exposure measures the HDR scene luminance into a 1x1 buffer that tonemap reads.
                RegisterSystem<System::AutoExposureRenderer>( m_Systems.AutoExposure, this, m_TargetFramebuffer );
                const auto& autoExposureSystem = m_Systems.AutoExposure;
                if ( !autoExposureSystem->Initialize() )
                    LOG_ERROR(
                         "[SceneRenderer] auto-exposure did not initialise; exposure stays at its default." );
                tonemapSystem->SetAutoExposureImage( autoExposureSystem->GetAdaptedLuminanceImage() );
                // Local exposure (UE Bilateral): grid + blurred log luminance the tonemap and the bloom read.
                RegisterSystem<System::LocalExposureRenderer>( m_Systems.LocalExposure, this,
                                                               m_TargetFramebuffer );
                if ( const auto le = m_Systems.LocalExposure->Initialize(); !le )
                    LOG_ERROR( "[SceneRenderer] local exposure did not initialise: {}", le.GetError() );
                return "AutoExposure";
            }
            case 21:
            {
                // FXAA filters the HDR scene colour at the render extent before any upscale (GRASS-COVERAGE D9,
                // AddFrameTemporal): its input and output are graph textures, so it has no target framebuffer.
                // It only runs when the machine's post AA is FXAA.
                RegisterSystem<System::FXAARenderer>( m_Systems.FXAA, this, std::shared_ptr<Framebuffer>{} );
                if ( !m_Systems.FXAA->Initialize() )
                    LOG_ERROR( "[SceneRenderer] FXAA did not initialise; every frame under it names the refusal "
                               "(AddFrameTemporal)." );
                return "FXAA";
            }
            case 22:
            {
                // SMAA filters the same scene colour, as FXAA does. Runs only when the machine's post AA is SMAA.
                RegisterSystem<System::SMAARenderer>( m_Systems.SMAA, this, std::shared_ptr<Framebuffer>{} );
                if ( !m_Systems.SMAA->Initialize() )
                    LOG_ERROR( "[SceneRenderer] SMAA did not initialise; every frame under it names the refusal "
                               "(AddFrameTemporal)." );

                return "SMAA";
            }
            default:
                return nullptr;
        }
    }

    void SceneRendererImpl::RebindScene()
    {
        // Everything below releases render-system state (OnSceneReplaced), and a render system owns pipelines and
        // descriptor pools the last submitted frame may still be executing against. Same rule, same reason, as the
        // five sites that destroy a whole SceneRenderer (Desert/Tests/Engine/TeardownOrder).
        //
        // Paid on EVERY scene load even when there is nothing to release. That is deliberate: the caller has
        // just cleared the entity registry and is about to destroy the RenderRegistry, so the frame that
        // was in flight when the load was requested is referencing objects on their way out either way.
        Renderer::GetInstance().WaitDeviceIdle();

        // Tell the engine systems — which are the renderer's and stay — that the world
        // they have been accumulating over is gone. Most of them do nothing with it; the ones that do are a
        // temporal history and a per-entity GPU cache, and IRenderSystem::OnSceneReplaced says why those two
        // are the only kinds that can exist here.
        //
        // Walked in registration order (m_RenderSystemOrder), which holds every registered system and never a
        // null.
        for ( IRenderSystem* const system : m_RenderSystemOrder )
            system->OnSceneReplaced();
    }

    void SceneRendererImpl::CheckWriteBetweenRecordings( const std::string_view site ) const
    {
#if defined( DESERT_CONFIG_DEBUG )
        if ( ::Desert::Engine::RenderTask::OnRenderThread() ||
             !m_RecordingOnTask.load( std::memory_order_acquire ) )
            return;
        static std::mutex                      warnedMutex;
        static std::unordered_set<std::string> warned;
        const std::scoped_lock                 lock( warnedMutex );
        if ( warned.emplace( site ).second )
        {
            LOG_ERROR(
                 "[RenderTask] view '{}': '{}' written on another thread while the view records on the render "
                 "task (a torn frame). Defer it (RenderTask::AfterJoin, as SceneRenderer's setters do) or "
                 "make it before the views (OnPreUpdate).",
                 m_ViewResources.GetName(), site );
        }
#else
        (void)site;
#endif
    }

    void SceneRendererImpl::ReleaseWorldResources()
    {
        // What is released below is what this view's job reads (RenderTask::JoinOnGameThread: a fence for a
        // mutation of what a job reads; between frames nothing is in flight and it returns at once).
        ::Desert::Engine::RenderTask::Get().JoinOnGameThread();
        const ActiveViewScope          viewScope( m_ViewResources );
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        // A lent distance field is its lender's (a reflection capture's), released with it; the view's surface
        // cache is its scene's (Graphic::SceneRenderState::GetSurfaceCache), released with the scene's world.
        const UnreadRelease released = ReleaseUnreadNow( [this] {
            m_RadianceCache.reset();
            m_ScreenProbeGather.reset();
            m_IrradianceFieldGather.reset();
            m_GlobalDistanceFieldView.reset();
            m_OwnGlobalDistanceField.reset();
            if ( const auto& it = m_Systems.Terrain )
                it->ReleaseWorldCaches(); } );
        ResetTemporalHistory();
        TrimAndLogRelease( "the old world's view resources (radiance cache, probe gathers, global distance field, "
                           "terrain materials, landscape virtual texture)", released );
    }

    namespace
    {
        // The quality's texture bias in mips (Textures.MipBias): what the samplers add (ViewInputs::
        // TextureMipBias) and the streamed size leaves out (TextureStreamingDemand::BiasedPixels).
        float TextureMipBiasOf( const Common::Scalability::ResolvedQuality& quality )
        {
            return 0.01f * static_cast<float>(
                                quality.As<int>( Common::Scalability::Parameter::TextureMipBias ) );
        }

        // A view's name: what kind of surface it is and a serial that is never reused, so two log lines
        // about "preview #4" are about the same window and a reopened preview is visibly a new view.
        std::string NameView( const ViewProfile& profile )
        {
            static std::atomic<uint32_t> serial{ 0 };
            const uint32_t               number = ++serial;
            const char*                  kind   = "scene view";
            if ( profile == kPreviewViewProfile )
                kind = "preview";
            else if ( profile == kThumbnailViewProfile )
                kind = "thumbnail";
            return std::format( "{} #{}", kind, number );
        }

        // Every live renderer, so the view budget can name what each holds. Guarded: views are built and
        // destroyed from panels and from the UI producer, not only from one loop.
        std::mutex& LiveRenderersMutex()
        {
            static std::mutex mutex;
            return mutex;
        }
        std::vector<const SceneRendererImpl*>& LiveRenderers()
        {
            static std::vector<const SceneRendererImpl*> live;
            return live;
        }
    } // namespace

    std::string FormatViewLedgerMemory( const ViewLedgerMemory& memory )
    {
        constexpr double kMiB = 1024.0 * 1024.0;
        return std::format( "{} {} rows {:.2f} MiB (the view's budget); {} {} rows {:.2f} MiB (scene-shared, the "
                            "scene's own budget entry)",
                            ResourceOwnerInstanceName( memory.View.Instance ), memory.View.Live,
                            static_cast<double>( memory.View.Bytes ) / kMiB,
                            ResourceOwnerInstanceName( memory.Scene.Instance ), memory.Scene.Live,
                            static_cast<double>( memory.Scene.Bytes ) / kMiB );
    }

    uint64_t SceneRendererImpl::HeldBytes() const
    {
        // READ FROM THE ROWS (RT-LEDGER-3), and only from them: every entry point that can allocate opens the
        // view's ledger scope, so the targets, the history, the per-view copies and the RT rows all carry the
        // view's instance. The ledger is the one statement of those bytes; the budget, the [ViewMemory] lines,
        // the overlay and the [Resources] census cannot disagree. The scene cache's rows carry the scene's
        // instance and are its own entry (SceneHoldings), never here — nor are a capture face view's, which
        // accounts under its scene's instance (LedgerView::Borrowed).
        if ( m_LedgerView.Borrowed )
            return 0;
        return ResourceLedger::TakeFor( m_LedgerView.Instance ).Bytes;
    }

    ViewLedgerMemory SceneRendererImpl::TakeLedgerMemory() const
    {
        return ViewLedgerMemory{ .View  = ResourceLedger::TakeFor( m_LedgerView.Instance ),
                                 .Scene = ResourceLedger::TakeFor( m_SceneLedgerInstance ) };
    }

    std::vector<Engine::ViewBudget::HeldView> SceneRenderer::SceneHoldings()
    {
        std::vector<Engine::ViewBudget::HeldView> held;
        for ( const ResourceInstanceCensus& scene : ResourceLedger::TakeInstances( ResourceInstanceKind::Scene ) )
            held.push_back(
                 { std::format( "{} (shared by its views)", ResourceOwnerInstanceName( scene.Instance ) ),
                   scene.Bytes } );
        return held;
    }

    SceneRendererImpl::LedgerView::~LedgerView()
    {
        // A view accounting under its scene's instance has no rows of its own to check: the scene's rows are
        // held by the scene and outlive this view by design.
        if ( Borrowed )
            return;
        // Every member that held a row of this view has been destroyed by now (this one is declared first).
        // THE RETIRE QUEUE IS FLUSHED FIRST (UE: FlushPendingDeletes at viewport teardown). A member's destructor
        // may hand its wrapper to the frame-retire queue instead of dropping it: ~Texture2D unregisters its image
        // and ImageService retires it after the frames in flight, so the UI's white Image2D (a row of this view,
        // Render2D::Init) outlived the view by those frames and was reported here as a leak (FIELD_Barn, every
        // close). ~SceneRenderer joined the render task, so no worker reads a pointer a service answered; the
        // device handles inside still wait for their frames (RendererContext::ReleaseRetiredAtViewClose).
        if ( const auto ctx = EngineContext::GetInstance().GetRendererContext() )
            ctx->ReleaseRetiredAtViewClose();
        const ResourceInstanceCensus left = ResourceLedger::TakeFor( Instance );
        if ( left.Live == 0 )
        {
            LOG_INFO( "[Resources] {} closed: 0 ledger rows left.", ResourceOwnerInstanceName( Instance ) );
        }
        else
        {
            LOG_ERROR( "[Resources] {} closed but {} ledger rows ({} bytes) still carry it: a view member's "
                       "device object outlived the view.",
                       ResourceOwnerInstanceName( Instance ), left.Live, left.Bytes );
            // Each by name (where its creator recorded one), kind, claiming owner and size: these find its holder.
            for ( const ResourceRowSummary& row : ResourceLedger::RowsOf( Instance ) )
                LOG_ERROR( "[Resources]   row #{}: {} '{}' claimed by {}, {}", row.Id,
                           ResourceKindName( row.Kind ),
                           row.Name.empty() ? std::string_view( "unnamed" ) : std::string_view( row.Name ),
                           ResourceOwnerName( row.Owner ),
                           row.BytesKnown ? std::format( "{} bytes", row.Bytes ) : std::string( "size unknown" ) );
        }
        // The read above (and every per-frame budget read) answers from the ledger's running per-instance
        // totals. A view's close is where they are proven against a full walk of the rows: a disagreement is
        // a bookkeeping defect in ResourceLedger, and the budget has been reading wrong numbers since.
        if ( const std::string disagreement = ResourceLedger::CheckInstanceTotals(); !disagreement.empty() )
        {
            LOG_ERROR(
                 "[Resources] CheckInstanceTotals at {} close: the running totals disagree with the rows:\n{}",
                 ResourceOwnerInstanceName( Instance ), disagreement );
        }
    }

    std::vector<Engine::ViewBudget::HeldView> SceneRenderer::LiveHoldings()
    {
        const std::scoped_lock                    lock( LiveRenderersMutex() );
        std::vector<Engine::ViewBudget::HeldView> held;
        held.reserve( LiveRenderers().size() );
        for ( const SceneRendererImpl* renderer : LiveRenderers() )
        {
            // A capture face view's rows are its scene's entry (SceneHoldings): listing it here would count them
            // twice, or list a view at 0 bytes that no viewer opened.
            if ( renderer->m_LedgerView.Borrowed )
                continue;
            held.push_back( { renderer->m_ViewResources.GetName(), renderer->HeldBytes() } );
        }
        return held;
    }

    uint64_t SceneRenderer::LiveHeldBytes()
    {
        const std::scoped_lock lock( LiveRenderersMutex() );
        uint64_t               held = 0;
        // The same entries as LiveHoldings: a capture face view (Borrowed) holds 0 of its own (HeldBytes).
        for ( const SceneRendererImpl* renderer : LiveRenderers() )
            held += renderer->HeldBytes();
        return held;
    }

    uint64_t SceneRenderer::SceneHeldBytes()
    {
        uint64_t held = 0;
        for ( const ResourceInstanceCensus& scene : ResourceLedger::TakeInstances( ResourceInstanceKind::Scene ) )
            held += scene.Bytes;
        return held;
    }

    std::string SceneRenderer::DescribeLiveViews()
    {
        const uint64_t held   = LiveHeldBytes();
        const uint64_t shared = SceneHeldBytes();
        return std::format( "{} live, {:.1f} MiB; scenes {:.1f} MiB shared", ViewResourceRegistry::LiveCount(),
                            static_cast<double>( held ) / ( 1024.0 * 1024.0 ),
                            static_cast<double>( shared ) / ( 1024.0 * 1024.0 ) );
    }

    std::unique_ptr<SceneRenderer> SceneRenderer::Create( const ViewExtent& extent, const ViewProfile& profile,
                                                          ResourceOwnerInstance accountUnder )
    {
        return std::make_unique<SceneRendererImpl>( extent, profile, accountUnder );
    }

    SceneRendererImpl::SceneRendererImpl( const ViewExtent& extent, const ViewProfile& profile,
                                          const ResourceOwnerInstance accountUnder )
         : m_LedgerView( accountUnder ), m_ViewResources( NameView( profile ) ), m_ViewProfile( profile ),
           m_ViewExtent( extent ), m_RenderExtent( extent ),
           m_EmissiveLights( std::make_unique<RayTracing::EmissiveLightsRenderer>() ),
           m_EmissiveList( std::make_unique<RayTracing::EmissiveTriangleListCache>() ),
           m_SceneEmissiveLights( std::make_unique<RayTracing::EmissiveLightsRenderer>() ),
           m_SceneEmissiveList( std::make_unique<RayTracing::EmissiveTriangleListCache>() )
    {
        // Every device object this view makes, here and in each entry point that can allocate (Init, the staged
        // build, the three frame phases, Resize, the Ensure* builders), is opened under the view's ledger
        // instance: the view's budget is those rows (HeldBytes), measured, not a forecast (RT-LEDGER-3).
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        {
            const std::scoped_lock lock( LiveRenderersMutex() );
            LiveRenderers().push_back( this );
        }

        // A level's viewport is BUILT at the machine's Shadows level, so a Low machine never allocates the High
        // maps only to re-allocate them on the first frame. Later level changes: BeginScene.
        // Built for the cascaded sun: the Shadows method is resolved by the first BeginScene; the first frame that
        // draws a ray-traced sun re-budgets to the low-detail cascades (OnUpdate, RebudgetShadowsFor). The
        // distance-field sun's key is the scene's request (PostProcessSettings::DistanceFieldShadows), unknown
        // here: its first frame moves only the cascades' distance, which re-allocates nothing
        // (MeshRenderer::RebudgetShadows).
        if ( const auto budget = ShadowReallocation( m_ViewProfile, m_Quality, /*sunRayTraced*/ false ) )
            m_ViewProfile.Shadows = *budget;
        m_ShadowBudgetGeneration = m_Quality.Generation;

        // Logged on BOTH edges with the resulting count and bytes: a surface that never destroys its view
        // produces no error at all, only a budget that fills up some minutes later, so the numbers are
        // printed rather than left for a reader to derive. There is no ceiling on the count — each view
        // owns its own copies, and the only limit is the byte budget the editor checks before opening one.
        LOG_INFO( "[SceneRenderer] Created view '{}' ({}).", m_ViewResources.GetName(), DescribeLiveViews() );
    }

    SceneRendererImpl::EmissiveLightCounters SceneRendererImpl::GetEmissiveLightCounters() const
    {
        return { .GatherFullRebuilds = m_RayTracingScene.GetSceneGatherCount(),
                 .GatherMoves        = m_RayTracingScene.GetSceneGatherMoveCount(),
                 .ListFullRebuilds   = m_EmissiveList->GetBuildCount(),
                 .ListMoves          = m_EmissiveList->GetMoveCount(),
                 .GpuFullRebuilds    = m_EmissiveLights->GetStaticRebuildCount(),
                 .GpuMoves           = m_EmissiveLights->GetStaticMoveCount(),
                 .GpuMovesRetried    = m_EmissiveLights->GetStaticMoveRetryCount(),
                 .TlasFullBuilds     = m_RayTracingScene.GetTlasFullBuildCount(),
                 .TlasUpdates        = m_RayTracingScene.GetTlasUpdateCount(),
                 .TlasMovedRows      = m_RayTracingScene.GetTlasMovedRowCount() };
    }

    SceneRendererImpl::~SceneRendererImpl()
    {
        // A job of this view may still be recording on the render task.
        ::Desert::Engine::RenderTask::Get().Join();
        {
            const std::scoped_lock lock( LiveRenderersMutex() );
            std::erase( LiveRenderers(), this );
        }
        // Logged while this view's resources are still registered, so the count includes it.
        LOG_INFO( "[SceneRenderer] Destroying view '{}' ({} before release).", m_ViewResources.GetName(),
                  DescribeLiveViews() );
    }

    float SceneRendererImpl::GetWorldParameterScalar( std::string_view name ) const
    {
        for ( const auto& value : m_WorldParameterValues )
            if ( value.Type == Assets::Serialization::WorldParameterType::Scalar && value.Name == name )
                return value.Value.x;
        return 0.0f;
    }

    Common::BoolResultStr SceneRendererImpl::UploadWorldParameters( const Desert::Core::Scene& scene )
    {
        // A Texture parameter's slot carries its texture's bindless image and sampler (x, y as uint bits) and w =
        // 1 once the texture is resident; until then the slot is zero and the surface reads no such texture.
        std::vector<Desert::Core::WorldParameterValue> values( scene.GetWorldParameters().Values().begin(),
                                                               scene.GetWorldParameters().Values().end() );
        const auto* camera = GetMainCamera();
        for ( size_t index = 0; index < values.size(); ++index )
        {
            auto& value = values[index];
            if ( value.Type != Assets::Serialization::WorldParameterType::Texture )
                continue;
            value.Value = glm::vec4( 0.0f );
            // A world texture is laid over everything the view sees, the ground at the eye included, so it is
            // asked for at full size (as a camera inside a draw's sphere asks for all). No draw notes it otherwise:
            // without this the streamer keeps only its smallest mips.
            if ( camera != nullptr && GetViewExtent().Height > 0 )
            {
                const Geometry::LODView view{ camera->GetPosition(), camera->GetProjectionMatrix() };
                TextureStreamingDemand::Get().NoteAsset(
                     value.Texture,
                     TextureStreamingDemand::BiasedPixels(
                          TextureStreamingDemand::ScreenPixels( camera->GetPosition(), 1.0f, view,
                                                                GetViewExtent().Height ),
                          TextureMipBiasOf( m_Quality ) ) );
            }
            const Texture2D* texture = Runtime::ResourceRegistry::GetTextureService()->Get( value.Texture );
            // The bindless slot lives on the texture's image (as Texture2DProperty::GetBindlessSlot reads it).
            const auto* image = texture != nullptr && texture->GetImageHandle().IsValid()
                                     ? dynamic_cast<const Image2D*>( Runtime::GetImageService()->Resolve(
                                            texture->GetImageHandle() ) )
                                     : nullptr;
            if ( image != nullptr && image->GetBindlessSlot().IsValid() )
                value.Value = glm::vec4(
                     glm::uintBitsToFloat( image->GetBindlessSlot().Index ),
                     glm::uintBitsToFloat( BindlessSamplerFor( Core::Formats::SamplerState{} ).Index ), 0.0f, 1.0f );
            const bool was = index < m_WorldParameterValues.size() && m_WorldParameterValues[index].Name == value.Name &&
                             m_WorldParameterValues[index].Value.w > 0.5f;
            if ( was != ( value.Value.w > 0.5f ) )
                LOG_INFO( "[WorldParameters] '{}' {} ({})", value.Name, was ? "lost its texture" : "has its texture",
                          texture == nullptr ? "no texture loaded"
                          : image == nullptr ? "the texture has no image"
                                             : std::format( "bindless slot {}", image->GetBindlessSlot().Index ) );
        }
        m_WorldParameterValues = values;
        const WorldParameterTable table = BuildWorldParameterTable( values );
        std::vector<std::byte>    bytes( sizeof( table.Header ) +
                                         table.Slots.size() * sizeof( GpuWorldParameterSlot ) );
        std::memcpy( bytes.data(), &table.Header, sizeof( table.Header ) );
        std::memcpy( bytes.data() + sizeof( table.Header ), table.Slots.data(),
                     table.Slots.size() * sizeof( GpuWorldParameterSlot ) );
        if ( !m_WorldParameters )
            m_WorldParameters = ShaderResources::StorageBuffer::Create( SceneResources::kWorldParametersName,
                                                                        static_cast<uint32_t>( bytes.size() ),
                                                                        Core::kWorldParametersBinding );
        if ( !m_WorldParameters )
            return Common::MakeError( "the view's WorldParameters buffer could not be created" );
        if ( const auto wrote = m_WorldParameters->SetData( bytes.data(), static_cast<uint32_t>( bytes.size() ) );
             !wrote )
            return Common::MakeFormattedError( "the view's WorldParameters ({} bytes) could not be uploaded: {}",
                                               bytes.size(), wrote.GetError() );
        m_WorldParameterBytes = std::move( bytes );
        return BOOLSUCCESS;
    }

    NO_DISCARD Common::BoolResultStr SceneRendererImpl::BeginScene( const Desert::Core::Scene& scene,
                                                                    Core::Camera*              camera )
    {
        // ONE BRACKET AT A TIME (see Scene::OnUpdate's view loop): a view still recording on the render task
        // closes before this one opens. THE VIEWS ONLY, NOT THE QUEUE (CPU-GT-OVERLAP; UE: the game thread opens
        // the next view family while the rendering thread still submits the last): what this bracket shares with
        // a job in flight - this renderer's per-frame members, the extension passes' gathered state, the material
        // render copies PublishPending writes - is a view job's. The previous frame's interface draw, census,
        // submit and present, this frame's begin and the surface cache's frame statement read none of it, and
        // they record under this bracket's game-thread half instead of the render thread waiting for it.
        ::Desert::Engine::RenderTask::Get().JoinViews();
        // THE MATERIAL HAND-OFF for every view, the ones no Scene::OnUpdate opens too (a preview, a capture): a
        // parameter written while the previous view recorded reaches the render copies before this one reads.
        ::Desert::Graphic::MaterialInstance::PublishPending();

        // This view is where per-frame writes go until the phase returns — set FIRST, before anything writes
        // a per-frame resource; the frame context gets them back on every exit, so nothing written after the
        // last view of a frame lands in this view's copies.
        const ActiveViewScope viewScope( m_ViewResources );
        const ResourceAttributionScope ledger = OpenViewLedgerScope();

        // The LOD preview lease (SetLODPreview) lapses unless the tool renewed it since the last frame.
        if ( m_LODPreview.FramesLeft > 0 )
            --m_LODPreview.FramesLeft;

        // HANDED IN, NOT READ OFF THE SCENE. This used to be `scene.GetMainCamera()`, which is the same
        // answer for every renderer of that scene — so a second view of one world rendered from the
        // first view's camera, and "several viewports" could only ever mean "several worlds". The scene
        // holds a LIST of views now and each one carries its own camera; the view says which.
        //
        // FROZEN HERE (UE: FViewInfo copies the view matrices out of the game thread's FSceneView). The rest of
        // the frame records on the render task while the interface may move the live camera (the viewport's
        // lens setters, CameraPilot); every reader of this view's camera reads this copy, with the live
        // camera's source id, so its history stays its own.
        if ( camera != nullptr )
            m_FrozenCamera.Freeze( *camera );
        m_SceneInfo.ActiveCamera = camera != nullptr ? &m_FrozenCamera : nullptr;
        // The world this frame draws and its clock (its generation keys CameraIdentity; TimeSeconds, OnUpdate).
        m_SceneGeneration  = scene.GetGeneration();
        m_SceneTimeSeconds = scene.GetWorldTime().GetGameTimeSeconds();
        // The world's parameters, snapshotted once for every pass of this view's frame (per-frame state).
        if ( const auto uploaded = UploadWorldParameters( scene ); !uploaded )
            return uploaded;
        // THE HLOD WARMUP'S ASKS (WP-HLOD-WARMUP; UE UWorldPartitionHLODRuntimeSubsystem::OnBeginRenderViews):
        // what the world is about to show, measured at this view's lens as a draw is, so its mips stream first.
        if ( camera != nullptr && GetViewExtent().Height > 0 )
            TextureStreamingDemand::Get().NoteWarmups(
                 &scene, Geometry::LODView{ camera->GetPosition(), camera->GetProjectionMatrix() },
                 GetViewExtent().Height, TextureMipBiasOf( m_Quality ) );

        const auto& skyboxSystem = m_Systems.Skybox.get();

        skyboxSystem->PrepareCamera( m_SceneInfo.ActiveCamera );
        // The scene's one sky light: this view reads it, and captures it when it is the frame's first view.
        skyboxSystem->SetSceneSkyLight( RenderStateOf( scene ).GetSkyLight() );
        // ...and the scene's atmosphere LUTs, recorded by that same first view, read by this one and the capture.
        skyboxSystem->SetSceneAtmosphere( RenderStateOf( scene ).GetAtmosphere() );

        // Grid & other authoring aids hide while the game runs - not while it is simulated (UE: Simulate In
        // Editor keeps the editor's viewport and its overlays).
        m_ScenePlaying = scene.IsPlaying() && !scene.IsSimulating();
        // The scene's extension passes, for AddExtensionPoint while OnUpdate builds this frame.
        m_FrameExtensions = &scene.GetExtensionPasses();
        // WHAT THE EXTENSION PASSES DRAW IS READ HERE, ON THE GAME THREAD (UE: ISceneViewExtension::SetupView).
        // The rest of this view's frame records on the render task while the interface edits the registry and
        // talks to the OS, so a pass collects from the world now and its Declare/Execute read only that. The
        // same views AddExtensionPoint adds the passes to: not a reflection capture's face, not a view without
        // its scene target. The Join at the top of this bracket is what lets a pass keep one view's gathered
        // state: the previous view's nodes are done with it.
        if ( !m_ViewProfile.SceneCapture && m_TargetFramebuffer )
        {
            ExtensionPassGatherContext gather;
            gather.Camera       = GetMainCamera();
            gather.Renderer     = this;
            gather.ScenePlaying = IsScenePlaying();
            gather.OutputExtent = glm::uvec2{ m_ViewExtent.Width, m_ViewExtent.Height };
            for ( const ExtensionPass& extension : m_FrameExtensions->All() )
            {
                if ( extension.Gather )
                    extension.Gather( gather );
            }
        }
#if DESERT_DEV_INSTRUMENTS
        // The scene's debug lines and strings, for this frame's DebugDraw passes.
        if ( !m_DebugDraw )
            m_DebugDraw = std::make_unique<DebugDrawRenderer>( *this );
        m_DebugDraw->SetWorld( &scene.GetDebugDraw() );
#endif
        // The scene's reflection captures, published into this frame's graph (SceneViewInputs).
        m_FrameReflectionCaptures = &RenderStateOf( scene ).GetReflectionCaptures();
        // The scene's ray-tracing geometry (skin cache, BLAS variants), shared by this frame's views.
        m_FrameRayTracingCache = &RenderStateOf( scene ).GetRayTracingCache();
        // The scene's GPU scene (primitives, instances, palettes), synced and read by this frame's views.
        m_FrameGpuScene = &RenderStateOf( scene ).GetGpuScene();
        m_SceneLedgerInstance  = scene.GetLedgerInstance();
        // The scene's local-light shadow cache, which this view's lights draw into and read (UpdateLocalShadows).
        m_FrameLocalShadows = &RenderStateOf( scene ).GetLocalShadows();
        // The scene's mesh distance fields, which this view's global distance field composites from.
        m_FrameDistanceFields = &RenderStateOf( scene ).GetDistanceFields();
        // The scene's deformation contacts this view's field has not taken, copied by value here (the game thread,
        // after the scene's Join): the job applies the copy while the next tick submits to the log. A reflection
        // capture's face keeps no field (AddFrameDeformationField), so it copies nothing.
        if ( !m_ViewProfile.SceneCapture )
            m_DeformationField.CaptureContacts( scene.GetDeformation() );
        m_FrameDeformationCaptured = true;
        // The scene's surface cache, which every view of the scene reads and the frame's first view updates.
        m_FrameSurfaceCache = &RenderStateOf( scene ).GetSurfaceCache();

        const auto& sceneSettings = scene.GetSettings();

        // THE ONE POINT THIS VIEW'S GRADE AND SHADOW POLICY ARE READ FROM (SET1) — UE's
        // FFinalPostProcessSettings. The PostProcessVolume entities are blended at this camera's position and
        // the directional light's shadow fields are taken from the light the scene shades with; everything
        // below reads `post` and `shadows`, and no system reads a volume or the light's shadow fields itself.
        const std::optional<glm::vec3> viewPosition =
             camera != nullptr ? std::optional<glm::vec3>( camera->GetPosition() ) : std::nullopt;
        const FinalViewSettings          viewSettings = ResolveViewSettings( scene.GetRegistry(), viewPosition );
        const Core::PostProcessSettings& post         = viewSettings.Post;
        const ViewShadowSettings&        shadows      = viewSettings.Shadows;
        // Selection-outline appearance is NOT read from the scene: it's an editor-only viewport aid pushed
        // each frame via SetOutlineSettings (from EditorPreferences). Runtime builds never push -> the
        // JumpFlood system keeps its defaults, and MeshRenderer::HasOutline() gates whether it draws.
        //
        // The DEBUG VIEW (m_DebugView) is pushed the same way and read here rather than from the scene, for
        // the same reason and on the same terms — SetDebugView, from EditorPreferences, every frame.

        // THE FIVE QUALITY VALUES COME FROM HERE, NOT FROM THE SCENE (К3). They describe what this
        // MACHINE can afford, so they are pushed in per view (SetQuality) exactly as the debug view and
        // the outline are, and a scene file cannot state them at all. Named as one local because they are
        // one answer arriving from one place — and because a census that asks "does anything read this
        // setting" has to be able to SEE the read (Desert/Tests/Engine/ConfigOwnership).
        const Common::Scalability::ResolvedQuality& quality = m_Quality;
        using Common::Scalability::Parameter;

        // TWO FORWARD-ONLY DEBUG VIEWS, and they force the path for the same reason.
        //
        // Wireframe has no deferred variant: the G-buffer pipeline has no wireframe polygon mode, which is
        // why turning it on in the default Deferred path did nothing at all.
        //
        // LightingDebug is the per-light attribution view, and it is a BRANCH IN THE Lit MESH SHADERS
        // (DebugParams.y, StaticMeshLit / StaticMeshLit_Instanced / StandardSurface's Vertex_Skinned cell). The deferred
        // lighting pass writes `DebugParams = vec4(0)` unconditionally — MaterialDeferredLighting's
        // UploadShadow — so the flag reaches no shader on that path. Forty-six of this repository's
        // forty-nine scenes state Deferred and the struct's default is Deferred, so WITHOUT this line the
        // View Mode entry К7 added would be a control that does nothing in almost every scene: the §1.3
        // dead setting, reintroduced by the fix for one.
        m_RenderPath = ( m_DebugView.WireframeMode || m_DebugView.LightingDebug ) ? Core::RenderPath::Forward
                                                                                  : sceneSettings.RenderingPath;
        // The deferred path draws the meshes into the G-buffer: a mesh renderer without its (Static x GBuffer)
        // pipeline (MeshRenderer::SetupGBufferPass named why) cannot, so the view is forward - its meshes then get
        // the forward depth prepass their base pass tests against, never a forward draw on a deferred frame.
        if ( m_RenderPath == Core::RenderPath::Deferred )
        {
            const auto* mesh = m_Systems.Mesh.get();
            if ( mesh != nullptr && !mesh->DrawsGBuffer() )
            {
                m_RenderPath = Core::RenderPath::Forward;
                if ( !m_DeferredWithoutGBufferLogged )
                    LOG_ERROR( "[SceneRenderer] the scene states the Deferred path but the mesh renderer has no "
                               "G-buffer pipeline: this view renders Forward" );
                m_DeferredWithoutGBufferLogged = true;
            }
        }

        // THE ANTI-ALIASING THIS FRAME RUNS (AA2), read from the settings layer's resolution of the
        // machine's choice for the SCENE'S path — not m_RenderPath: a debug view that forces forward must
        // not reallocate the scene target at another sample count, and the Scalability panel reports
        // against the same scene path. Under MSAA in a deferred scene this is FXAA at one sample, so no
        // multisampled target, no DepthExpand/SceneDepthResolve resources and no multisampled pipeline
        // variant is ever built there. The sample count is already one the device offers (Resolve walks the
        // catalog's MSAACounts down and reports it), so nothing is clamped here.
        const Common::Scalability::PathAntiAliasing aa = Common::Scalability::ResolveAntiAliasingForPath(
             quality, Core::RenderPathSupportsMSAA( sceneSettings.RenderingPath ) );
        m_AAMode = aa.PostProcess;
        // What the frame renders, handed to SceneViewState::BeginFrame as resolved: TAA stays TAA (its
        // PostProcess is None, so no FXAA/SMAA runs after it and the tonemap output is the final image).
        m_RenderedAntiAliasing = aa;
        ApplySceneSampleCount( static_cast<uint32_t>( aa.Samples ) );
        m_EnableSSAO = post.EnableSSAO;
        // The grass visibility buffer (FPS-GRASS-VISBUF): what the view's volume asks for (Core::GrassRasterPath),
        // and for a volume that leaves it to Scalability (the default) the level's Foliage.GrassVisibilityBuffer.
        // It runs only on a device with 64-bit storage-buffer atomics in the fragment stage. Asked for without
        // them it is refused by name once and the grass keeps the G-buffer path (masked depth prepass + GBuffer) -
        // never a silent fallback. The path the view settles on is logged each time it changes.
        {
            const bool supported =
                 EngineContext::GetInstance().GetCapabilities().SupportsVisibilityBuffer64;
            bool wanted = post.GrassRaster == Core::GrassRasterPath::VisibilityBuffer;
            if ( post.GrassRaster == Core::GrassRasterPath::Scalability )
                wanted = quality.As<int>( Parameter::FoliageGrassVisibilityBuffer ) != 0;
            m_GrassVisibilityBuffer = wanted && supported;
            if ( wanted && !supported && !m_GrassVisibilityRefusal )
            {
                m_GrassVisibilityRefusal = true;
                LOG_ERROR(
                     "[SceneRenderer] the grass visibility buffer refused: the device has no shaderInt64 + "
                     "shaderBufferInt64Atomics + fragmentStoresAndAtomics; grass draws through the G-buffer." );
            }
            const uint8_t chosen = m_GrassVisibilityBuffer ? uint8_t{ 2 } : uint8_t{ 1 };
            if ( chosen != m_GrassRasterLogged )
            {
                m_GrassRasterLogged = chosen;
                std::string_view by = "Foliage.GrassVisibilityBuffer";
                if ( post.GrassRaster != Core::GrassRasterPath::Scalability )
                    by = "the volume's GrassRaster";
                if ( m_GrassVisibilityBuffer )
                {
                    LOG_INFO( "[SceneRenderer] grass path: visibility buffer (raster once + tiled resolve), by {}",
                              by );
                }
                else
                {
                    LOG_INFO( "[SceneRenderer] grass path: masked depth prepass + G-buffer, by {}", by );
                }
            }
        }
        // The cloud layer's cost ceiling, refreshed here with every other cost-versus-quality choice
        // rather than read from a global at the point of use: several SceneRenderers are live at once
        // (Docs/RENDERER_FRAME_STATE.md) and a preview pane may be given a cheaper tier than the viewport.
        m_CloudQuality        = CloudQualityOf( quality );
        m_CloudFootprintSteps = quality.As<int>( Parameter::CloudFootprintSteps ) != 0;
        m_CloudLightLocalSamples = quality.As<int>( Parameter::CloudLightLocalSamples );
        if ( m_Systems.Water )
            m_Systems.Water->SetCausticsEnabled( quality.As<int>( Parameter::EffectsWaterCaustics ) != 0 );
        // THE ONE RESOLUTION of the view's render methods (Graphic/RenderMethods.hpp): request x machine ceiling x
        // A shader recompiled since the standing program refusals were made: every refused method is resolved and
        // asked for again this frame (a fixed program draws, one still broken is refused again without a new
        // line).
        RetryRefusedProgramsAfterRecompile();
        // The captures' programs serve every Reflections method that reads the captures: built here, before the
        // resolution, so one that did not build refuses those methods from this frame on (by its name).
        if ( !m_FrameReflectionCaptures->EnsurePipelines() )
            RefuseProgramMethods( kCaptureReflectionMethods, m_FrameReflectionCaptures->FailedProgram(),
                                  "the reflection captures' compute program did not build" );
        // device x render path x the programs the view's renderers built, each lowered axis logged once.
        // m_RenderPath (set above, a debug view may force forward) is what the frame graph branches on, so a
        // method that needs the G-buffer is lowered exactly when the deferred block will not run - under forward,
        // ray-traced sun shadows resolve to CascadedMaps and the cascades are drawn for the forward meshes that
        // read them (UE's forward renderer does the same).
        m_RenderMethods =
             ResolveRenderMethods( post, quality, Common::Scalability::QualityState::Catalog(),
                                   m_RenderPath == Core::RenderPath::Deferred && m_GBuffer, m_ProgramRefusals );
        m_GIPipeline    = GlobalIllumination::PipelineFor( m_RenderMethods.GlobalIllumination.Effective, quality,
                                                           Common::Scalability::QualityState::Catalog() );
        // The tier's final gather on that pipeline: ReSTIR only where its tracer is (ReSTIRGatherRuns: the
        // hardware one) and while its programs are not refused (m_ProgramRefusals.FinalGather); otherwise the
        // screen probes gather, and the methods row says why.
        {
            const auto finalGather = static_cast<Common::Scalability::ScreenProbeGatherMethod>(
                 quality.As<int>( Parameter::ScreenProbeGatherMethod ) );
            ResolveFinalGather( m_RenderMethods, finalGather, m_GIPipeline.Traced && m_GIPipeline.ScreenProbes,
                                GlobalIllumination::ReSTIRGatherRuns( finalGather, m_GIPipeline ),
                                m_ProgramRefusals );
            m_ReSTIRGather = ReSTIRGathers( m_RenderMethods );
        }
        ReportRenderMethods( m_RenderMethods );
        ReleaseUnread();
        // A PATH-TRACED VIEW renders its own anti-aliasing: each path starts at a random point of its pixel and
        // the accumulation averages them (UE RenderPathTracing bypasses TAA/TSR the same way). No temporal method,
        // no FXAA/SMAA after it, no jitter; the view resolution is native (OnUpdate). The sample count stays the
        // scene path's one: PathTraced needs the G-buffer, and the deferred path is never multisampled. Except
        // under PathTracing.Denoiser RR (System::PathTracer::KeepsDenoisingUpscaler): the view runs DLSS Ray
        // Reconstruction whatever AntiAliasing.Method asks - the denoiser is the path tracer's setting, as UE's
        // r.PathTracing.Denoiser is - the paths go to it raw through the jittered pixel centres, and it is the
        // anti-aliasing.
        if ( PathTraced( m_RenderMethods ) && System::PathTracer::KeepsDenoisingUpscaler( quality ) &&
             !m_DebugView.WireframeMode )
        {
            m_RenderedAntiAliasing.Method      = Common::Scalability::AntiAliasingMethod::DLSSRayReconstruction;
            m_RenderedAntiAliasing.PostProcess = Common::Scalability::AntiAliasingMethod::None;
            m_RenderedAntiAliasing.Reason      = "PathTracing.Denoiser RR: Ray Reconstruction denoises the paths";
            m_AAMode                           = Common::Scalability::AntiAliasingMethod::None;
        }
        else if ( PathTraced( m_RenderMethods ) )
        {
            m_RenderedAntiAliasing.Method      = Common::Scalability::AntiAliasingMethod::None;
            m_RenderedAntiAliasing.PostProcess = Common::Scalability::AntiAliasingMethod::None;
            m_RenderedAntiAliasing.Reason      = "the path tracer averages its own sub-pixel paths";
            m_AAMode                           = Common::Scalability::AntiAliasingMethod::None;
        }
        // THE WIREFRAME VIEW RENDERS NO ANTI-ALIASING (UE EngineShowFlagOverride: "Disable AA in full wireframe
        // mode", AntiAliasing off for VMI_Wireframe). Its image is one-pixel lines over the background: a temporal
        // method's neighbourhood clip cannot tell a stale line from a current one beside it, so the history of a
        // mesh replaced in place (an Undo of a sculpt stroke: same entity, same transform, zero velocity) kept the
        // old dense lines for dozens of frames, and the jitter only made every line shimmer. No temporal method,
        // no FXAA/SMAA, no jitter, native resolution (OnUpdate), as for the path tracer above.
        else if ( m_DebugView.WireframeMode )
        {
            m_RenderedAntiAliasing.Method      = Common::Scalability::AntiAliasingMethod::None;
            m_RenderedAntiAliasing.PostProcess = Common::Scalability::AntiAliasingMethod::None;
            m_RenderedAntiAliasing.Reason      = "the wireframe view draws one-pixel lines, unfiltered";
            m_AAMode                           = Common::Scalability::AntiAliasingMethod::None;
        }
        m_SubsurfaceScattering = post.SubsurfaceScattering;
        m_SubsurfaceScale      = post.SubsurfaceScale;
        m_SSRIntensity   = post.SSRIntensity;
        m_SSRMaxDistance = post.SSRMaxDistance;
        m_SSRMaxSteps    = quality.As<int>( Parameter::ReflectionMaxSteps );
        m_SSRRaysPerPixel      = quality.As<int>( Parameter::ReflectionRaysPerPixel );
        // Tenths of a pixel (Scalability.cpp row) -> pixels per edge.
        m_VirtualGeometryMaxPixelsPerEdge =
             static_cast<float>( quality.As<int>( Parameter::ViewDistanceVirtualGeometryMaxPixelsPerEdge ) ) /
             10.0f;
        m_VirtualGeometrySoftwareRaster = quality.As<int>( Parameter::VirtualGeometrySoftwareRaster ) != 0;
        m_DisplacementDicingRate = quality.As<int>( Parameter::DisplacementDicingRate );
        m_DisplacementPoolMiB    = static_cast<uint32_t>( quality.As<int>( Parameter::DisplacementPoolMiB ) );
        m_SSAOSamples    = quality.As<int>( Parameter::AmbientOcclusionSamples );
        m_ScreenProbeAdaptivePercent = quality.As<uint32_t>( Parameter::ScreenProbeAdaptiveAllocation );
        m_ScreenProbeShortRangeAO    = quality.As<int>( Parameter::ScreenProbeShortRangeAO ) != 0;
        m_ScreenProbeSparseStableRays = quality.As<int>( Parameter::ScreenProbeSparseStableRays ) != 0;
        m_ScreenProbeTemporalMaxFrames =
             static_cast<float>( quality.As<int>( Parameter::ScreenProbeTemporalMaxFrames ) );
        // Percent (Scalability.cpp row) -> the 0..1 amount the temporal filter blends with.
        m_ScreenProbeTemporalMaxFastUpdate =
             static_cast<float>( quality.As<int>( Parameter::ScreenProbeTemporalFastUpdatePercent ) ) / 100.0f;
        m_ScreenProbeSpatialFilter = quality.As<int>( Parameter::ScreenProbeSpatialFilter ) != 0;
        m_SurfaceCacheAsyncRadiosity = quality.As<int>( Parameter::SurfaceCacheAsyncRadiosity ) != 0;
        m_ScreenProbeDownsample      = quality.As<uint32_t>( Parameter::ScreenProbeDownsample );
        m_ScreenProbeTracedTexels    = quality.As<uint32_t>( Parameter::ScreenProbeTracedTexels );
        m_SSGISettings.RaysPerPixel  = quality.As<uint32_t>( Parameter::GlobalIlluminationScreenSpaceRays );
        m_SSGISettings.Iterations    = quality.As<uint32_t>( Parameter::GlobalIlluminationScreenSpaceSteps );
        m_SSGISettings.DenoiserRadius =
             quality.As<uint32_t>( Parameter::GlobalIlluminationScreenSpaceDenoiserRadius );
        m_ContactShadowSteps                  = quality.As<int>( Parameter::ShadowContactSteps );
        m_ParallaxQuality = ParallaxQuality{ .MinSteps    = quality.As<int>( Parameter::ShadingParallaxMinSteps ),
                                             .MaxSteps    = quality.As<int>( Parameter::ShadingParallaxMaxSteps ),
                                             .ShadowSteps = quality.As<int>( Parameter::ShadingParallaxShadowSteps ) };
        m_RayTracedShadowSamples =
             static_cast<uint32_t>( quality.As<int>( Parameter::ShadowRayTracedSamplesPerPixel ) );
        m_RayTracingScene.SetTlasUpdatesBeforeRebuild(
             quality.As<uint32_t>( Parameter::GlobalIlluminationTlasUpdatesBeforeRebuild ) );
        {
            const int lodError     = quality.As<int>( Parameter::GlobalIlluminationRayTracingLodError );
            const int windDistance = quality.As<int>( Parameter::GlobalIlluminationFoliageWindDistance );
            m_RayTracingScene.SetFoliageSettings( RayTracing::RayTracingFoliageSettings{
                 .LodErrorPerCm = static_cast<float>( lodError ) / 10000.0f,
                 .RefitBudget   = quality.As<uint32_t>( Parameter::GlobalIlluminationFoliageWindRefitBudget ),
                 .WindDistance  = static_cast<float>( windDistance ) } );
        }
        m_ShadowFilter = SceneResources::ShadowFilterSettings{
             .BlockerSearchTaps = quality.As<int>( Parameter::ShadowBlockerSearchTaps ),
             .FilterTaps        = quality.As<int>( Parameter::ShadowFilterTaps ),
             .LocalScreenTraceIterations = quality.As<int>( Parameter::ShadowLocalScreenTraceIterations ) };
        if ( const auto& mesh = m_Systems.Mesh )
        {
            mesh->SetRainOcclusionQuality( RainOcclusionQuality{
                 .MapSize         = quality.As<uint32_t>( Parameter::ShadowRainOcclusionMapSize ),
                 .Extent          = static_cast<float>( quality.As<int>( Parameter::ShadowRainOcclusionExtent ) ),
                 .RefreshFraction = 0.01f * static_cast<float>( quality.As<int>(
                                                 Parameter::ShadowRainOcclusionRefreshPercent ) ) } );
        }
        {
            // One Foliage quality for the grass generator and the view's lens made of it (GrassFieldLens); the
            // ground under grass does not read it (GRASS-DOME).
            const System::GrassQuality grassQuality{
                 .DensityScale =
                      0.01f * static_cast<float>( quality.As<int>( Parameter::FoliageGrassDensityScalePercent ) ),
                 .CullDistanceScale = 0.01f * static_cast<float>( quality.As<int>(
                                                   Parameter::FoliageGrassCullDistanceScalePercent ) ),
                 .LodScreenPixels =
                      static_cast<float>( quality.As<int>( Parameter::FoliageGrassLodScreenPixels ) ),
                 .MeshLodDistanceScale = 0.01f * static_cast<float>( quality.As<int>(
                                                      Parameter::FoliageGrassMeshLodDistanceScalePercent ) ),
                 .BladeSegmentPixels =
                      static_cast<float>( quality.As<int>( Parameter::FoliageGrassBladeSegmentPixels ) ),
                 .BladeCardHull  = quality.As<int>( Parameter::FoliageGrassBladeCardHull ) != 0,
                 .CoverageSamples = quality.As<uint32_t>( Parameter::FoliageGrassCoverageSamples ),
                 .TextureMipBias  = TextureMipBiasOf( quality ) };
            if ( const auto& grass = m_Systems.Grass )
                grass->SetQuality( grassQuality );
            // The scene view's frame carries the lens made of it (ViewFrame::GrassLens, OnUpdate).
            m_GrassQuality = grassQuality;
        }
        m_ShadowDenoiserRadius = quality.As<uint32_t>( Parameter::ShadowRayTracedDenoiserRadius );
        m_VirtualShadowQuality = System::VirtualShadowMapQuality{
             .MaxPhysicalPages =
                  static_cast<uint32_t>( quality.As<int>( Parameter::ShadowVirtualMaxPhysicalPages ) ),
             .ResolutionLodBias =
                  0.1f * static_cast<float>( quality.As<int>( Parameter::ShadowVirtualResolutionLodBias ) ),
             .SmrtRayCount = static_cast<uint32_t>( quality.As<int>( Parameter::ShadowVirtualSMRTRayCount ) ),
             .SmrtSamplesPerRay =
                  static_cast<uint32_t>( quality.As<int>( Parameter::ShadowVirtualSMRTSamplesPerRay ) ),
             .SmrtSamplesPerRayLocal =
                  static_cast<uint32_t>( quality.As<int>( Parameter::ShadowVirtualSMRTSamplesPerRayLocal ) ) };
        m_MegaLightsQuality = System::MegaLightsQuality{
             .SamplesPerPixel  = quality.As<uint32_t>( Parameter::ShadowMegaLightsSamplesPerPixel ),
             .DenoiserRadius   = quality.As<uint32_t>( Parameter::ShadowMegaLightsDenoiserRadius ),
             .DownsampleFactor = quality.As<uint32_t>( Parameter::ShadowMegaLightsDownsampleFactor ) };
        m_MegaLightsVolumeQuality = System::MegaLightsVolumeQuality{
             .TilePixels = quality.As<uint32_t>( Parameter::ShadowMegaLightsVolumeTilePixels ),
             .Slices     = quality.As<uint32_t>( Parameter::ShadowMegaLightsVolumeSlices ),
             .Samples    = quality.As<uint32_t>( Parameter::ShadowMegaLightsVolumeSamples ),
             .MaxHistory = quality.As<uint32_t>( Parameter::ShadowMegaLightsVolumeMaxHistory ) };
        m_ReflectionDenoiserRadius            = quality.As<uint32_t>( Parameter::ReflectionDenoiserRadius );
        // The view's memory census sizes the SSR trace from the profile, so the profile holds the factor.
        m_ViewProfile.ReflectionDownsampleFactor = quality.As<uint32_t>( Parameter::ReflectionDownsampleFactor );
        m_PathTracingSettings                    = System::PathTracer::Settings{
                                .SamplesPerPixel  = quality.As<uint32_t>( Parameter::PathTracingSamplesPerPixel ),
                                .PathsPerFrame    = quality.As<uint32_t>( Parameter::PathTracingPathsPerFrame ),
                                .MaxBounces       = quality.As<uint32_t>( Parameter::PathTracingMaxBounces ),
                                .MaxPathIntensity = quality.As<float>( Parameter::PathTracingMaxPathIntensity ),
                                .Denoiser =
                  quality.As<Common::Scalability::PathTracingDenoiserMethod>( Parameter::PathTracingDenoiser ),
                                .AntiFirefly   = quality.As<bool>( Parameter::PathTracingDenoiserAntiFirefly ),
                                .RadianceCache = quality.As<Common::Scalability::PathTracingRadianceCacheMethod>(
                  Parameter::PathTracingRadianceCache ),
                                .LightSampling = static_cast<System::PathTracer::LightSamplingMethod>(
                  quality.As<uint32_t>( Parameter::PathTracingLightSampling ) ) };
        m_SunSourceAngleDegrees = shadows.SourceAngleDegrees;
        m_SunCastsShadows       = shadows.Enabled;
        m_SunContactShadowLength              = shadows.Enabled ? shadows.ContactShadowLength : 0.0f;
        m_SunContactShadowLengthInWorldSpace  = shadows.ContactShadowLengthInWorldSpace;
        m_SunContactShadowCastingIntensity    = shadows.ContactShadowCastingIntensity;
        m_SunContactShadowNonCastingIntensity = shadows.ContactShadowNonCastingIntensity;
        m_LightGridQuality =
             LightGridQuality{ .TilePixels       = quality.As<uint32_t>( Parameter::LightGridPixelSize ),
                               .Slices           = quality.As<uint32_t>( Parameter::LightGridSlices ),
                               .MaxLightsPerCell = quality.As<uint32_t>( Parameter::LightGridMaxLightsPerCell ) };
        // The volumetric fog's ceiling and grid (Scalability Effects.VolumetricFog*), handed to its system each
        // BeginScene like the knobs above.
        if ( const auto& it = m_Systems.VolumetricFog )
            it->SetQuality(
                 VolumetricFogQuality{ .Enabled    = quality.As<uint32_t>( Parameter::VolumetricFog ) != 0,
                                       .GridPixels = quality.As<uint32_t>( Parameter::VolumetricFogGridPixelSize ),
                                       .GridSizeZ  = quality.As<uint32_t>( Parameter::VolumetricFogGridSizeZ ) } );
        // The translucency lighting volume's cells per cascade edge (Effects.TranslucencyLightingVolumeDim).
        if ( const auto& it = m_Systems.TranslucencyLightingVolume )
            it->SetQuality( TranslucencyLightingVolumeQuality{
                 .Dim = quality.As<uint32_t>( Parameter::TranslucencyLightingVolumeDim ) } );
        m_RadianceCacheInputs =
             RadianceCache::MakeRadianceCacheInputs( quality, m_RenderMethods.GlobalIllumination.Effective );

        // THE SHADOW BUDGET is not taken here: OnUpdate takes it at the head of the frame, before the cascades are
        // fitted (RebudgetShadowsFor), from the m_RenderMethods resolved above.

        // GPU particles: snapshot the scene's emitters (CPU) here; the compute sim is dispatched in OnUpdate
        // before the render graph, and the billboard pass draws in AddFrameTranslucency.
        // A reflection capture's face view neither draws nor simulates them (AddFrameParticlesSimulate).
        // VFX-11 / VFX-LIGHT (UE FFXSystemInterface): this view's report to the scene's next scalability decision,
        // the frame's emitters, and the scene's particle lights joining this view's local lights - the same light
        // grid, composite and forward paths as a PointLightComponent's, casting no shadow.
        if ( !m_ViewProfile.SceneCapture && m_Systems.Particle )
            for ( const ShaderProtocols::PointLightPayload& light :
                  m_Systems.Particle->PrepareView( scene, GetMainCamera(), quality ) )
                AddPointLight( light, LocalLightShadowSettings{ .CastShadows = false },
                               System::LightFunctionProxy{} );

        // The rest of what reads time in a frame reads the SCENE'S clock (Core::WorldTime), handed over
        // here: the material Time uniform and the eye adaptation step.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast): the key names this exact type
        m_Systems.Mesh->SetWorldTimeSeconds( static_cast<float>( scene.GetWorldTime().GetGameTimeSeconds() ) );
        m_Systems.Mesh->SetParallaxQuality( m_ParallaxQuality );
        // THE LOCAL WIND SOURCES this frame's views and light cameras carry: the step's point sources nearest the
        // main camera (Graphic::SelectLocalWind), each matched by its entity to the previous frame's pick for its
        // previous position. No camera: none (a light camera has nothing to measure from).
        {
            const LocalWindSelection previous = m_LocalWindSelection;
            if ( const auto* cam = GetMainCamera() )
                SelectLocalWind( m_LocalWindCandidates, cam->GetPosition(),
                                 glm::length( m_DirectionalWindVelocityXZ ),
                                 previous, m_LocalWindSelection, m_LocalWind, m_PrevLocalWind );
            else
            {
                m_LocalWindSelection = LocalWindSelection{};
                m_LocalWind          = LocalWindSources{};
                m_PrevLocalWind      = LocalWindSources{};
            }
        }
        m_Systems.Mesh->SetSceneWind( SceneWind{ m_WindGust, m_LocalWind } );
        m_Systems.AutoExposure->SetDeltaSeconds( scene.GetWorldTime().GetDeltaSeconds() );

        // The manual exposure as the scale the composite multiplies by (UE Manual metering, EV100).
        // UE's Exposure Compensation applies to the manual exposure too (2^AutoExposureBias).
        const float manualExposure =
             ManualExposureScale( post.ManualExposureEV100 ) * std::exp2( post.AutoExposureBias );
        m_Systems.Tonemap->SetParams( manualExposure );
        // ScenePreExposure's source (UE FViewInfo::UpdatePreExposure): the exposure this view tonemaps with as the
        // CPU knows it — manual: the scale above; auto: middle grey / the adapted luminance (over 2^compensation,
        // AEAverage.shader) read back FramesInFlight
        // frames ago (0 until the first copy is written). A capture view keeps 0 -> 1.0: its output is stored
        // absolute.
        m_LastExposure = 0.0f;
        // render.exposure (state render): what this view's exposure was, from the same read-back.
        const AutoExposureWindow meterWindow =
             MakeAutoExposureWindow( post.AutoExposureLowPercent, post.AutoExposureHighPercent );
        m_ExposureReadout = ExposureReadout{ .Auto          = post.AutoExposure,
                                             .AdaptedEV100  = post.ManualExposureEV100,
                                             .MeasuredEV100 = post.ManualExposureEV100,
                                             .Exposure      = manualExposure,
                                             .LowPercent    = meterWindow.LowPercent * 100.0f,
                                             .HighPercent   = meterWindow.HighPercent * 100.0f };
        if ( !m_ViewProfile.SceneCapture )
        {
            if ( !post.AutoExposure )
                m_LastExposure = manualExposure;
            else if ( auto* ae = m_Systems.AutoExposure.get() )
            {
                const float lum = ae->ReadBackAdaptedLuminance();
                m_LastExposure  = lum > 0.0f ? kExposureMiddleGrey / std::max( lum, 1e-4f ) : 0.0f;
                const float measured            = ae->GetLastMeasuredLuminance();
                m_ExposureReadout.AdaptedEV100  = lum > 0.0f ? LuminanceToEV100( lum ) : 0.0f;
                m_ExposureReadout.MeasuredEV100 = measured > 0.0f ? LuminanceToEV100( measured ) : 0.0f;
                m_ExposureReadout.Exposure      = m_LastExposure;
                LOG_TRACE( "[PreExposure] {}: read-back adapted luminance {} -> exposure {}",
                           m_ViewResources.GetName(), lum, m_LastExposure );
                // UE UpdatePreExposure x AverageLocalExposure (PostProcessEyeAdaptation.cpp:1559,1587): the
                // tonemap scales the scene term by local exposure, so the stored range follows it.
                m_LastAverageLocalExposure = ae->GetLastAverageLocalExposure();
            }
        }
        if ( !post.AutoExposure || m_ViewProfile.SceneCapture )
            m_LastAverageLocalExposure = 1.0f;
        {
            const LocalExposureParams localExposure = ResolveLocalExposure( post );
            const float               logMiddleGrey = LocalExposureLogMiddleGrey(
                 post.AutoExposureBias, localExposure.MiddleGreyBiasEV, !post.AutoExposure );
            if ( auto* le = m_Systems.LocalExposure.get() )
                le->SetParams( localExposure, logMiddleGrey, m_LastExposure > 0.0f ? m_LastExposure : manualExposure );
            if ( auto* ae = m_Systems.AutoExposure.get() )
                ae->SetLocalExposure( localExposure, logMiddleGrey );
        }
        // The physical sky's on-screen ceiling follows the LOWEST exposure this view can use — the manual scale,
        // or the meter clamped at Max EV100 — so a sky the exposure can show is never cut (SkyLuminanceCeiling).
        // The compensation moves it too: the bias and the curve's lowest point (AutoExposureRules.hpp).
        const float lowestCompensation =
             post.AutoExposureBias +
             LowestExposureCompensationCurveBias( post.AutoExposureCurveKeyCount, &post.AutoExposureCurveBias.x );
        const float lowestAutoExposure =
             LowestAutoExposureScale( post.AutoExposureMaxEV100 ) * std::exp2( lowestCompensation );
        const float lowestExposure = post.AutoExposure ? lowestAutoExposure : manualExposure;
        m_Systems.Skybox->SetSkyLuminanceCeiling( SkyLuminanceCeiling( lowestExposure ) );
        m_Systems.Tonemap->SetTonemapOperator( post.Tonemapper );
        if ( auto* combine = m_Systems.CombineLUTs.get() )
            combine->SetGrade( post );

        m_Systems.Skybox->SetBackdropVisible( m_DebugView.ShowSkyBackdrop && !m_DebugView.WireframeMode );
        m_Systems.Mesh->SetWireframe( m_DebugView.WireframeMode );
        // The ground in the wireframe view too (UE draws every primitive kind through its wireframe pass).
        if ( const auto& it = m_Systems.Terrain )
        {
            it->SetWireframe( m_DebugView.WireframeMode );
            it->SetGridErrorPixels(
                 0.01f * static_cast<float>( quality.As<int>( Parameter::ViewDistanceLandscapeGridErrorPercent ) ) );
        }
        m_Systems.Mesh->SetLODEnabled( quality.As<bool>( Parameter::MeshLOD ) );
        m_Systems.Mesh->SetLODDistanceScale(
             0.01f * static_cast<float>( quality.As<int>( Parameter::ViewDistanceLODDistanceScalePercent ) ) );
        m_Systems.Mesh->SetDrawDistanceScale(
             0.01f * static_cast<float>( quality.As<int>( Parameter::ViewDistanceDrawDistanceScalePercent ) ) );
        m_Systems.Mesh->SetSkinCacheEnabled( quality.As<bool>( Parameter::SkinCache ) );
        m_Systems.Mesh->SetShadowWindDistance(
             static_cast<float>( quality.As<int>( Parameter::ShadowWindAnimationDistance ) ) );
        m_Systems.Mesh->SetFoliageShadowLodBias( quality.As<int>( Parameter::ShadowFoliageLodBias ) );
        m_Systems.Mesh->SetShadows( shadows, static_cast<int>( m_DebugView.ShadowDebug ) );
        m_Systems.Mesh->SetDebugView( m_DebugView.ShowNormals, m_DebugView.ShowBoundingBoxes,
                                      m_DebugView.BoundingBoxColor, m_DebugView.BoundingBoxLineWidth,
                                      m_DebugView.LightingDebug );
        m_Systems.Mesh->SetCardPlacementView( m_DebugView.ShowCardPlacement );

        // The texture filter and anisotropy are NOT pushed from here: they are global sampler state, written once
        // per change by QualityBoot's QualityState listener, not by every view each frame.

        // THE LENS FLARE'S BRIGHT PASS IS AUTHORED IN THE EXPOSED IMAGE AND COMPARED IN THE RAW ONE.
        // SceneComposite computes `(scene + bloom + shafts + flare) * exposure`, and LensFlareBrightPass
        // thresholds the raw HDR upstream of it, so the authored number is divided by the manual exposure here
        // (auto-exposure: left in exposed units). Bloom does not take this route: BloomSetup compares UE's way,
        // the luminance brought to exposed space in the shader (manual exposure or middle grey / adapted
        // luminance, pre-exposure undone).
        const float exposureNormalisation = post.AutoExposure ? 1.0f : std::max( manualExposure, 1e-30f );

        // UE bloom (RENDER-BLOOM-UE): the volume's method, threshold, six Gaussian stages and convolution
        // intensity, and the tier's stage count (PostProcess.BloomQuality, UE r.BloomQuality). AddFrameBloom reads
        // them whole.
        {
            System::BloomFrameParams bloomFrame;
            bloomFrame.On         = BloomGaussian::BloomOn( post );
            bloomFrame.Method     = post.BloomMethod;
            bloomFrame.Threshold  = post.BloomThreshold;
            bloomFrame.StageCount = static_cast<uint32_t>(
                 std::clamp( m_Quality.As<int>( Common::Scalability::Parameter::BloomQuality ), 0,
                             static_cast<int>( BloomGaussian::kStageCount ) ) );
            bloomFrame.Stages               = BloomGaussian::Stages( post );
            bloomFrame.ConvolutionIntensity = post.BloomIntensity * post.BloomConvolutionIntensity;
            bloomFrame.AutoExposure         = post.AutoExposure;
            m_Systems.Bloom->SetFrameParams( bloomFrame );
        }
        m_Systems.Bloom->SetConvolutionKernel( post.BloomConvolutionKernel, post.BloomConvolutionScale );
        // The view's memory census lists the convolution's two spectra only for a view that runs it: the volume's
        // Convolution with a kernel named (a kernel still loading is a frame or two, not what the view holds).
        m_ViewProfile.BloomConvolution = BloomGaussian::BloomOn( post ) &&
                                         post.BloomMethod == Core::BloomMethod::Convolution &&
                                         static_cast<uint64_t>( post.BloomConvolutionKernel ) != 0;
        // UE BloomDirtMask / Intensity / Tint, applied by the composite to the bloom term.
        m_Systems.Tonemap->SetBloomDirtMask( post.BloomDirtMask, post.BloomDirtMaskIntensity,
                                             post.BloomDirtMaskTint );
        m_Systems.Tonemap->SetChromaticBloom( BloomGaussian::BloomOn( post ) ? post.LensDispersion : 0.0f );
        // The lens stage (LENS-POST): the resolved volume's values, applied by the composite.
        m_Systems.Tonemap->SetLens( { .FilmGrainIntensity             = post.FilmGrainIntensity,
                                      .FilmGrainTexelSize             = post.FilmGrainTexelSize,
                                      .ChromaticAberrationIntensity   = post.ChromaticAberrationIntensity,
                                      .ChromaticAberrationStartOffset = post.ChromaticAberrationStartOffset,
                                      .VignetteIntensity              = post.VignetteIntensity,
                                      .PaniniD                        = post.PaniniD,
                                      .PaniniS                        = post.PaniniS } );

        // Lens flare: the authored "Lens Flare" group, copied whole. Intensity and Tint are held out of
        // the pass's own params because the pass never applies them — the tonemap does, so that a flare
        // whose sun has left the screen fades through ONE number instead of two that could disagree.
        m_LensFlare.Enabled   = post.EnableLensFlare;
        m_LensFlare.Intensity = post.LensFlareIntensity;
        // Normalised for the reason given at the bloom threshold above, and by the same number: this pass
        // thresholds the same raw HDR image, so leaving one of the two in raw radiance would only move the
        // defect from one bright pass to the other.
        m_LensFlare.Threshold       = post.LensFlareThreshold / exposureNormalisation;
        m_LensFlare.GhostCount      = post.LensFlareGhostCount;
        m_LensFlare.GhostSpacing    = post.LensFlareGhostSpacing;
        m_LensFlare.GhostSizeNear   = post.LensFlareGhostSizeNear;
        m_LensFlare.GhostSizeFar    = post.LensFlareGhostSizeFar;
        m_LensFlare.GhostTintInner  = post.LensFlareGhostTintInner;
        m_LensFlare.GhostTintOuter  = post.LensFlareGhostTintOuter;
        m_LensFlare.HaloIntensity   = post.LensFlareHaloIntensity;
        m_LensFlare.HaloRadius      = post.LensFlareHaloRadius;
        m_LensFlare.StreakIntensity = post.LensFlareStreakIntensity;
        m_LensFlare.StreakLength    = post.LensFlareStreakLength;
        m_LensFlare.StreakAngle     = post.LensFlareStreakAngle;
        m_LensFlare.ChromaShift     = post.LensFlareChromaShift;
        m_LensFlareTint             = post.LensFlareTint;

        // Motion blur (MR2): the authored grade and the scalability tap count (PostProcess.MotionBlurQuality).
        m_MotionBlurSettings = MotionBlurSettings{ .Amount     = post.MotionBlurAmount,
                                                   .MaxPercent = post.MotionBlurMax,
                                                   .TargetFPS  = post.MotionBlurTargetFPS,
                                                   .Samples    = MotionBlurSamplesForQuality( m_Quality.As<int>(
                                                        Common::Scalability::Parameter::MotionBlurQuality ) ) };

        // Depth of field (MR3): the authored lens (UE DepthOfFieldFocalDistance / Fstop / SensorWidth; the focal
        // length follows from the frame's FOV) and the scalability ring count (PostProcess.DepthOfFieldQuality).
        m_DepthOfFieldSettings = DepthOfFieldSettings{
             .FocalDistanceCm = post.DepthOfFieldFocalDistance,
             .FStop           = post.DepthOfFieldFstop,
             .SensorWidthMm   = post.DepthOfFieldSensorWidth,
             .MaxBokehPercent = post.DepthOfFieldMaxBokehSize,
             .Rings =
                  DofRingsForQuality( m_Quality.As<int>( Common::Scalability::Parameter::DepthOfFieldQuality ) ) };

        m_Systems.AutoExposure->SetParams( { .SpeedUp     = post.AutoExposureSpeedUp,
                                             .SpeedDown   = post.AutoExposureSpeedDown,
                                             .MinLuma     = EV100ToLuminance( post.AutoExposureMinEV100 ),
                                             .MaxLuma     = EV100ToLuminance( post.AutoExposureMaxEV100 ),
                                             .LowPercent  = post.AutoExposureLowPercent,
                                             .HighPercent = post.AutoExposureHighPercent } );
        m_Systems.AutoExposure->SetCompensation( post.AutoExposureBias, post.AutoExposureCurveKeyCount,
                                                 post.AutoExposureCurveEV100, post.AutoExposureCurveBias );
        m_Systems.Tonemap->SetAutoExposure( post.AutoExposure );
        // The view's buffer visualization is drawn display-referred, whatever the view's exposure (GP1 p8).
        m_Systems.Tonemap->SetVisualizeBuffer( IsDisplayReferredView( m_DebugView.DeferredDebug ) );

        return BOOLSUCCESS;
    }

    // THE SHADOW BUDGET FOLLOWS THE SHADOWS LEVEL AND THE VIEW'S RESOLVED SUN PATH (UE re-creates its shadow depth
    // targets on r.Shadow.*, never per frame). Asked when the quality generation or the resolved sun path the
    // budget was taken for moved - a level change or a Shadows method that starts/stops being a screen mask - and
    // the maps are re-allocated only when the budget really differs (ShadowReallocation, ViewMemory.hpp). The
    // profile is updated with them so the view's memory census keeps describing what is allocated. The sun path is
    // part of the budget (ShadowQualityOf): a screen-mask sun keeps only the low-detail cascades. A frame whose
    // TLAS is not built draws those low-detail cascades for that frame (LowerShadowsForFrame) rather than
    // re-allocating the maps twice around it. Called at the head of OnUpdate only, before any shadow view of the
    // frame is planned.
    // The DF-shadow sun is a third key (ShadowQualityOf, SunDistanceFieldShadowBudget): its cascades end at
    // Shadows.DistanceFieldCascadeDistance.
    void SceneRendererImpl::RebudgetShadowsFor( const Common::Scalability::ResolvedQuality& quality,
                                                const bool sunRayTraced, const bool sunDistanceField )
    {
        if ( quality.Generation == m_ShadowBudgetGeneration && sunRayTraced == m_ShadowBudgetSunRayTraced &&
             sunDistanceField == m_ShadowBudgetSunDistanceField )
            return;
        m_ShadowBudgetGeneration       = quality.Generation;
        m_ShadowBudgetSunRayTraced     = sunRayTraced;
        m_ShadowBudgetSunDistanceField = sunDistanceField;
        const auto budget = ShadowReallocation( m_ViewProfile, quality, sunRayTraced, sunDistanceField );
        if ( !budget )
            return;
        m_ViewProfile.Shadows = *budget;
        if ( !m_Systems.Mesh->RebudgetShadows( *budget ) )
            LOG_ERROR( "[Shadows] view '{}': the shadow pass could not be set up at {} cascades of {} px; nothing "
                       "casts a shadow in this view.",
                       m_ViewResources.GetName(), budget->CascadeCount, budget->ShadowMapSize );
    }

    void SceneRendererImpl::OnUpdate( const UpdateInfo& sceneRenderInfo )
    {
        DESERT_PROFILE_SCOPE( "SceneRendererImpl::OnUpdate" );

        // The Debug write check's window opens (CheckWriteBetweenRecordings); EndScene closes it.
        if ( ::Desert::Engine::RenderTask::OnRenderThread() )
            m_RecordingOnTask.store( true, std::memory_order_release );

        // RE-OPENED HERE, and it is not belt-and-braces. Scene drives the views PHASE BY PHASE — every
        // view's BeginScene, then every view's OnUpdate — and each phase's scope is gone when it returns.
        // Without this line a second view writes its per-frame GPU state into the frame context instead of
        // its own copies, a torn picture with nothing in the log (Docs/RENDERER_FRAME_STATE.md).
        const ActiveViewScope viewScope( m_ViewResources );
        const ResourceAttributionScope ledger = OpenViewLedgerScope();

        const auto& skyboxSystem           = m_Systems.Skybox.get();
        m_DirectionLights        = sceneRenderInfo.DirLights;
        m_SunVolumetricScatteringIntensity = sceneRenderInfo.SunVolumetricScatteringIntensity;
        m_AtmosphereLight1       = sceneRenderInfo.AtmosphereLight1;

        // THE SUN THE ATMOSPHERE LETS THROUGH (UE's PrepareSunLightProxy). The light's authored colour
        // is its OUTER-SPACE illuminance in the physical model; what reaches the ground has crossed the
        // whole atmosphere, so it is multiplied by that path's transmittance — and a sunset reddens and
        // dims every lit surface by the same law that reddens the sky behind it, for free.
        //
        // The factor is decided in one place for both models (Graphic::SunLightFactorAtGround): zero for
        // a sun below the horizon in either model, and above it the atmosphere's transmittance in either
        // model while this sun opts in — so there is no branch here and no second behaviour to test.
        //
        // Index 0 is the atmosphere sun because the engine renders exactly one directional light and
        // Scene::OnUpdate says so with an error when a scene holds more. This runs AFTER the frame's
        // ProceduralSkyCommand (Scene::OnUpdate executes the command buffers before calling us), so the
        // transmittance is this frame's sun, not last frame's.
        if ( !m_DirectionLights.DirectionLights.empty() )
        {
            const glm::vec3 transmittance = skyboxSystem->GetAtmosphere().SunTransmittanceAtGround;

            glm::vec4& colorIntensity = m_DirectionLights.DirectionLights[0].ColorIntensity;
            colorIntensity.x *= transmittance.x;
            colorIntensity.y *= transmittance.y;
            colorIntensity.z *= transmittance.z;
        }
        // Atmosphere light 1 (the moon) by the same law, through its own direction's factor.
        if ( m_AtmosphereLight1 )
        {
            const glm::vec3 transmittance  = skyboxSystem->GetAtmosphere().Light1TransmittanceAtGround;
            glm::vec4&      colorIntensity = m_AtmosphereLight1->Light.ColorIntensity;
            colorIntensity.x *= transmittance.x;
            colorIntensity.y *= transmittance.y;
            colorIntensity.z *= transmittance.z;
        }

        // Decide whether the procedural sky's light is (re)captured this frame and allocate the capture, before
        // the render graph is built: its passes are recorded by AddFrameSkyLight at the head of the graph.
        {
            DESERT_PROFILE_PASS( "Sky: EnsureProceduralEnv" );
            // The sky block first, inside this view's scope: the capture and the graph below read it.
            skyboxSystem->UploadFrameSkyParams();
            skyboxSystem->EnsureProceduralEnvironment( sceneRenderInfo.RealTimestep.GetSeconds() );
        }

        // THE SHADOW BUDGET, AT THE FRAME BOUNDARY: taken before ANY shadow view of this frame is planned - the
        // cascades below, the rain occlusion's view, the local lights' views, the VSM pages - from the Shadows
        // method the view RESOLVED (BeginScene), not the per-frame TLAS fallback (LowerShadowsForFrame, later in
        // this function). A re-budget drains the device and re-makes the maps and the local rows
        // (MeshRenderer::RebudgetShadows); taken in the middle of the frame, it destroyed what that frame had
        // already planned and the frame recorded it (SHADOW-CINE-ABORT: Shadows Cinematic switched on live, the
        // rain occlusion's view drew through a null caster material and the editor aborted).
        RebudgetShadowsFor( m_Quality, SunShadowIsScreenMask(), SunDistanceFieldShadowBudget() );

        // This frame's shadow casters, gathered once from the mesh queues for every shadow view (each caster's
        // box, and its level on first use); the cascades, the rain occlusion view, the local lights' and the VSM
        // levels' keys and draws below read them (MeshRenderer::GatherShadowCasters).
        {
            DESERT_PROFILE_PASS( "Shadow: GatherCasters" );
            m_Systems.Mesh->GatherShadowCasters();
        }

        // Recompute CSM cascade matrices once per frame BEFORE the render graph records (a cascade pass computes
        // nothing: its Declare and record only read the matrices).
        {
            DESERT_PROFILE_PASS( "Shadow: UpdateCascades" );
            auto* meshes = m_Systems.Mesh.get();
            // The particles' Mesh rows submit their casters from the render graph, after this plan (VFX-09).
            const auto* particles = m_Systems.Particle.get();
            meshes->ExpectGpuInstancedCasters( !m_ViewProfile.SceneCapture && particles != nullptr &&
                                               particles->HasMeshRows() );
            meshes->UpdateCascades();
        }
        // The rain occlusion's box, and whether its map is redrawn this frame (the same boundary: its pass only
        // reads the matrix).
        {
            DESERT_PROFILE_PASS( "Weather: UpdateRainOcclusion" );
            m_Systems.Mesh->UpdateRainOcclusion();
        }

        // Morph targets blend before anything skins (UE: the morph update precedes the GPU skin passes): its own
        // small graph, ending with the morphed vertices in vertex-input state for every pass of the view graph.
        {
            DESERT_PROFILE_PASS( "Mesh: UpdateMorphTargets" );
            m_Systems.Mesh->UpdateMorphTargets();
        }

        // THE FRAME IS A GRAPH. Every GPU pass of this view from here on is one graph node (Raster, Compute or
        // Copy) that declares what it reads and writes; the graph orders them by those declarations and places
        // every barrier and layout transition. A pass this frame does not run is not added. The lambdas run inside
        // Execute, after the whole graph is built, so a value one pass hands a later one travels through `values`,
        // which outlives Execute; everything else they need is captured by value.
        // Every CPU stage of the graph's build and execution is a row of its own, so the body has no time that
        // no child scope accounts for.
        DESERT_PROFILE_PHASES( phases );
        DESERT_PROFILE_PHASE( phases, "SceneRenderer: Frame setup" );
        // The setup, by stage (TURN-CPU-SETUP-1): one row per stage inside "Frame setup", contiguous from here to
        // the plan, so the phase's own self is only the timer's; every stage below names what it costs.
        DESERT_PROFILE_PHASES( setupPhases );
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Graph + view resolution" );
        // CPU-FRAME-ARENA (UE: FRDGBuilder over FRDGAllocator): the view's ONE graph, kept across frames so its
        // record arrays and frame arena keep their capacity. It resets when this scope ends - after ExecuteGraph
        // and after every local declared below is gone, where the per-frame builder used to be destroyed.
        if ( m_Graph == nullptr )
            m_Graph = std::make_unique<RDG::Builder>( "SceneView" );
        RDG::Builder& graph = *m_Graph;
        SCOPE_EXIT
        {
            graph.Reset();
        };
        graph.SetPassCulling( !m_DebugView.DisablePassCulling );
        // RenderPipeline.AsyncCompute: the AsyncCompute passes below (the PreOpaque particle simulation chain,
        // SSAO, the light grids, the global distance field update and near-field cull, the radiance cache, the
        // screen probe / irradiance field gather) run on the compute queue, or on the graphics queue when the
        // setting or the device says no. The cloud shadow map and the PostOpaque particle chain (it reads the
        // resolved scene depth, AddFrameParticlesPostOpaque) are NOT among them: they are graphics-queue passes.
        graph.SetAsyncCompute( m_Quality.As<int>( Common::Scalability::Parameter::AsyncCompute ) != 0 );
        graph.SetParallelExecute( m_Quality.As<int>( Common::Scalability::Parameter::ParallelExecute ) != 0 );
        // RenderPipeline.HZBSinglePass (GPU-TERRAIN-HZB): up to four HZB mips per dispatch, or one (the A/B).
        if ( m_Systems.HZB )
            m_Systems.HZB->SetSinglePass( m_Quality.As<int>( Common::Scalability::Parameter::HZBSinglePass ) !=
                                          0 );
        // RenderPipeline.GrassCullAsync (GPU-HZB-SPD): the grass camera cull as an async segment, or graphics.
        if ( m_Systems.Grass )
        {
            const int cullAsync =
                 m_Quality.As<int>( Common::Scalability::Parameter::RenderPipelineGrassCullAsync );
            m_Systems.Grass->SetCullAsync( cullAsync != 0 );
        }
        // RenderPipeline.GpuCrashBreadcrumbs is NOT published from here (FPS-DEVLOST8): the backend's QualityState
        // listener (VulkanRendererAPI::Init) publishes it at resolve time, so the boot frames are marked too.
        // RenderPipeline.LandscapeDicePoolCache (GPU-TERRAIN-HZB): the kept dice pool, or a per-frame one.
        if ( m_Systems.Terrain )
        {
            const int diceCache = m_Quality.As<int>( Common::Scalability::Parameter::LandscapeDicePoolCache );
            m_Systems.Terrain->SetDicePoolCache( diceCache != 0 );
            // Textures.LandscapeVirtualTexture* (LANDSCAPE-RVT; UE r.VT.* under sg.TextureQuality).
            using Common::Scalability::Parameter;
            m_Systems.Terrain->SetVirtualTextureQuality( System::LandscapeVirtualTextureQuality{
                 .SizeLog2        = m_Quality.As<uint32_t>( Parameter::LandscapeVirtualTextureSizeLog2 ),
                 .PoolPages       = m_Quality.As<uint32_t>( Parameter::LandscapeVirtualTexturePoolPages ),
                 .UpdatesPerFrame = m_Quality.As<uint32_t>( Parameter::LandscapeVirtualTextureUpdatesPerFrame ) } );
        }
        // RenderPipeline.ParallelSetup (RENDER-PARALLEL-SETUP): the view's pure setup on Common::TaskGroup tasks;
        // the Editor's --parallel-setup overrides it for the session (RenderConfig::ParallelSetupOverride).
        const int  setupOverride = ::Desert::Graphic::RenderConfig::ParallelSetupOverride();
        const int  setupQuality  = m_Quality.As<int>( Common::Scalability::Parameter::ParallelSetup );
        const bool parallelSetup = ( setupOverride >= 0 ? setupOverride : setupQuality ) != 0;
        m_ParallelSetup          = parallelSetup; // ParallelSetup(): the passes' own setup tasks
        // FPS-RDG-PREPARE: the graph's record prerequisites prepared on task workers too (0 = the serial order).
        graph.SetParallelPrepare( parallelSetup );

        // THE ONE PER-FRAME VIEW (TAA1 step 3). Every pass below that needs a matrix, the camera position or a
        // previous-frame value reads `frame`; nothing reads the camera for them again. A refused frame builds no
        // graph: SceneViewState treats it as never having happened.
        ViewInputs inputs;
        if ( const auto* cam = GetMainCamera() )
        {
            inputs.View           = cam->GetViewMatrix();
            inputs.Projection     = cam->GetProjectionMatrix();
            inputs.CameraPosition = cam->GetPosition();
            inputs.NearPlane      = cam->GetNear();
            inputs.FarPlane       = cam->GetFar();
            inputs.CameraIdentity = MakeViewCameraIdentity( m_SceneGeneration, cam->GetSourceId() );
        }
        inputs.CameraCut                         = m_CameraCutPending;
        inputs.Output                            = m_ViewExtent;
        // THE ONE PER-VIEW RESOLUTION (ResolveViewResolution): the resolved RenderScalePercent and AA method,
        // the temporal method they select, clamped to a split the method's upscaler supports. Its refusal refuses
        // the frame by name; a clamp is said. The view's temporal upscaler is made for the resolved method here.
        using Common::Scalability::Parameter;
        // A path-traced view traces every output pixel (UE: the path tracer renders at 100 %, no upscaler): its
        // accumulation is the image, and an upscaler's history would only blur the converging estimate.
        int                settingPercent  = m_Quality.As<int>( Parameter::RenderScalePercent );
        std::optional<int> overridePercent = m_DebugView.ScreenPercentage;
        // An explicit Resolution.Percent (a scalability override, not the level's value) is a percent the user
        // asked for, as the viewport's is: ResolveViewResolution keeps it whatever the method (GRASS-COVERAGE D8,
        // a method with no history renders the LEVEL's percent at 100 %). The viewport's own wins over it.
        if ( !overridePercent && m_Quality.Overridden[static_cast<std::size_t>( Parameter::RenderScalePercent )] )
            overridePercent = settingPercent;
        // The wireframe view renders without anti-aliasing (BeginScene): no temporal method to reconstruct with. A
        // path-traced view under PathTracing.Denoiser RR keeps Ray Reconstruction and the render scale, at most
        // 100 %: the network takes no supersampled input (SupersampleRefusal), and a supersampled path-traced
        // frame would only trace pixels the network discards (System::PathTracer::KeepsDenoisingUpscaler).
        const bool pathTraced = PathTraced( m_RenderMethods );
        if ( ( pathTraced && !System::PathTracer::KeepsDenoisingUpscaler( m_Quality ) ) || m_DebugView.WireframeMode )
        {
            settingPercent  = 100;
            overridePercent = std::nullopt;
        }
        else if ( pathTraced )
        {
            settingPercent = std::min( settingPercent, 100 );
            if ( overridePercent )
                overridePercent = std::min( *overridePercent, 100 );
        }
        // A vendor method its runtime stopped offering (DLSS after an exception inside its evaluation) renders
        // with the engine's method instead, said once per reason; the frame never waits on a method that cannot
        // write its output.
        // Ray Reconstruction is refused also by the VIEW: it denoises traced lighting, so a view that traces none
        // (or renders the forward path, which has no G-buffer for its guides) runs DLSS Super Resolution instead.
        const VendorMethodFallback vendor = ReplaceUnavailableVendorMethods(
             m_RenderedAntiAliasing,
             [this]( const TemporalMethod method ) -> std::string
             {
                 if ( method == TemporalMethod::DLSSRR )
                     if ( std::string why = RayReconstructionRefusal(
                               m_RenderMethods.Reflections.Effective, m_RenderMethods.GlobalIllumination.Effective,
                               m_RenderMethods.Shadows.Effective, m_GBuffer != nullptr );
                          !why.empty() )
                         return why;
                 return TemporalMethodUnavailable( method );
             } );
        if ( vendor.Why != m_VendorFallbackSaid )
        {
            if ( !vendor.Why.empty() )
                LOG_ERROR( "[SceneRenderer] {}: {}; the view renders with the engine's temporal method instead",
                           m_ViewResources.GetName(), vendor.Why );
            m_VendorFallbackSaid = vendor.Why;
        }
        m_RenderedAntiAliasing                           = vendor.AntiAliasing;
        const Common::ResultStr<ViewResolution> resolved =
             ResolveViewResolution( m_ViewExtent, settingPercent, overridePercent, m_RenderedAntiAliasing,
                                    [this]( const TemporalMethod method ) -> const ITemporalUpscaler*
                                    {
                                        EnsureTemporalUpscaler( method );
                                        return m_TemporalUpscaler.get();
                                    } );
        if ( !resolved )
        {
            LOG_ERROR( "[SceneRenderer] {}: the view's resolution is refused, frame not drawn: {}",
                       m_ViewResources.GetName(), resolved.GetError() );
            return;
        }
        if ( !resolved.GetValue().Clamped.empty() )
            LOG_WARN( "[SceneRenderer] {}: {}", m_ViewResources.GetName(), resolved.GetValue().Clamped );
        inputs.RenderScalePercent                = resolved.GetValue().Split.RenderScalePercent;
        inputs.AntiAliasing                      = m_RenderedAntiAliasing;
        inputs.Upscaler                          = resolved.GetValue().Upscaler; // the view's, not the setting's
        inputs.Scalability                       = &m_Quality;
        inputs.TextureMipBias                    = TextureMipBiasOf( m_Quality );
        inputs.TimeSeconds                       = m_SceneTimeSeconds;
        inputs.Parallax                          = m_ParallaxQuality;
        inputs.Determinism                       = m_FrameDeterminism; // BeginFrame decides NoiseIndex from it
        // Index 0 is the scene's one directional light (see the atmosphere sun above); its Direction is the way the
        // light travels, the relief's self-shadow traces the other way.
        inputs.SunDirection = m_DirectionLights.DirectionLights.empty()
                                   ? glm::vec3( 0.0f )
                                   : glm::normalize( -glm::vec3( m_DirectionLights.DirectionLights[0].Direction ) );
        m_LastRenderScalePercent                 = inputs.RenderScalePercent;
        inputs.LastExposure                      = m_LastExposure * m_LastAverageLocalExposure;
        DESERT_PROFILE_PHASE( setupPhases, "Setup: View BeginFrame" );
        const Common::ResultStr<ViewFrame> begun = m_ViewState.BeginFrame( inputs, m_TemporalUpscaler.get() );
        if ( !begun )
        {
            LOG_ERROR( "[SceneRenderer] {}: the view refused this frame: {}", m_ViewResources.GetName(),
                       begun.GetError() );
            return;
        }
        m_CameraCutPending = false;
        // THE VIEW'S GRASS FIELD LENS (ViewFrame::GrassLens): the Foliage quality through this frame's camera and
        // render extent, written once here: the grass generator reads it from this frame (GrassRenderer::
        // PrepareVariety) and the view block (CameraUB) carries it to the blades' thin-geometry floor.
        ViewFrame viewFrame = begun.GetValue();
        viewFrame.GrassLens =
             System::PackGrassFieldLens( System::MakeGrassFieldLens( m_GrassQuality, viewFrame ) );
        // The gust fronts the foliage sways by (ViewFrame::WindGust), the ECS's this step and the step before.
        viewFrame.WindGust     = m_WindGust;
        viewFrame.PrevWindGust = m_PrevWindGust;
        viewFrame.LocalWind     = m_LocalWind;
        viewFrame.PrevLocalWind = m_PrevLocalWind;
        // The directional air and the local sources' reference speed (cm/s): the particle wind (VFX_SceneWind).
        viewFrame.WindVelocityXZ          = m_DirectionalWindVelocityXZ;
        viewFrame.LocalWindReferenceSpeed = m_LocalWindSelection.ReferenceSpeed;
        const ViewFrame& frame = viewFrame;
        // The scale this frame's scene colour is stored at: the readers that undo it (ViewFrame::PreExposure).
        // A view without the post chain (a capture face) has neither system.
        if ( auto* tonemap = m_Systems.Tonemap.get() )
            tonemap->SetPreExposure( frame.PreExposure );
        if ( auto* autoExp = m_Systems.AutoExposure.get() )
            autoExp->SetPreExposure( frame.PreExposure );
        if ( auto* le = m_Systems.LocalExposure.get() )
            le->SetPreExposure( frame.PreExposure );
        if ( auto* bloom = m_Systems.Bloom.get() )
            bloom->SetPreExposure( frame.PreExposure );
        if ( auto* shafts = m_Systems.LightShaft.get() )
            shafts->SetPreExposure( frame.PreExposure );
        // The view's dithered LOD transition for the cascades' casters (WriteLightCamera): they clip the fade the
        // view clips with.
        if ( auto* mesh = m_Systems.Mesh.get() )
            mesh->SetViewTemporalLOD( frame.TemporalLOD );
        // THE RENDER SET AT THE FRAME'S SPLIT (ViewTargetSet::Render): a scale change resizes the scene's targets
        // here, before any node reads them; the output set stays at m_ViewExtent (Resize).
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Resize render targets" );
        ResizeRenderTargets( frame.Split.Render );
        // GetViewFrame() answers `frame` from here until OnUpdate returns, by every path (the destructor clears
        // it), so a writer can never read a finished frame's view.
        struct CurrentViewFrameScope
        {
            const ViewFrame*& Slot;
            ~CurrentViewFrameScope()
            {
                Slot = nullptr;
            }
        };
        m_CurrentViewFrame = &frame;
        const CurrentViewFrameScope currentViewFrameScope{ m_CurrentViewFrame };

        // The water's frame, once, before its node records: its material, waves and camera here; the quadtree walk
        // from the main camera on a setup task below (PrepareTiles), the upload after the join (FinishPrepare).
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Water + terrain frame" );
        {
            DESERT_PROFILE_PASS( "Water: PrepareFrame" );
            if ( m_Systems.Water )
                m_Systems.Water->PrepareFrame();
            if ( m_Systems.Mesh )
                m_Systems.Mesh->SetShoreFoam( m_Systems.Water ? m_Systems.Water->GetShoreFoamUniforms()
                                                              : ShoreFoamUniforms{} );
        }

        // The terrain's frame data, once, before any of its three passes records (the cascades in
        // DepthPrePass, the forward pass in Geometry, the G-buffer fill after the graph). INSIDE the view's
        // frame and handed it: the terrain's velocity rows read this frame's ViewProjection and the previous
        // one, which exist only once BeginFrame accepted the frame (before it, GetViewFrame() is nullptr — the
        // terrain read it there and a scene with landscape tiles faulted on a null ViewFrame).
        {
            DESERT_PROFILE_PASS( "Terrain: PrepareFrame" );
            // type
            // NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast)
            // The shadowed point/spot lights' draws and the scene's lit-material state follow UpdateLocalShadows
            // below (PrepareLocalShadowViews, ApplySceneFrame): the lights' views do not exist yet here.
            m_Systems.Terrain->PrepareFrame();
            // NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
        }
        // FPS-ARCH-SETUP2 (UE task-based view setup): the terrain's tile rows - LODs, instance rows, dice jobs,
        // camera and virtual-shadow draws - as a High setup task, joined below before the first reader
        // (AddDicePoolPass). Nothing between here and the join calls the terrain; the TaskGroup joins on every
        // early return of this frame (its destructor) before `frame` goes.
        Common::TaskGroup prepareTasks( parallelSetup );
        {
            auto* const            terrain  = m_Systems.Terrain.get();
            const ViewFrame* const prepared = &frame;
            prepareTasks.Launch(
                 "Terrain: Prepare tile rows",
                 Common::InlineJob( [terrain, prepared]() noexcept { terrain->PrepareTileRows( *prepared ); } ) );
        }
        // FPS-ARCH-SETUP3: the water's quadtree walk - every zone's tiles as rows and draws - on its own setup
        // task beside the terrain's (they share no state), joined at the same point; its material, WaterInfo
        // ground and upload follow the join (FinishPrepare). Nothing between here and the join reads the water.
        {
            if ( auto* const water = m_Systems.Water.get() )
                prepareTasks.Launch( "Water: Prepare tiles",
                                     Common::InlineJob( [water]() noexcept { water->PrepareTiles(); } ) );
        }
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Temporal history images" );
        if ( const Common::BoolResultStr physical =
                  m_ViewState.History().AllocatePhysical( DeviceImageFactory{}, RendererGraphImageImporter{} );
             !physical )
        {
            LOG_ERROR( "[SceneRenderer] {}: the view's temporal history has no images: {}",
                       m_ViewResources.GetName(), physical.GetError() );
            return;
        }
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Frame textures" );
        FrameTextures textures( graph );
        // FPS-GRASS-PLAN (UE FSceneRenderer setup tasks): the landscape grass's CPU plan - every variety's
        // capacities, pool ranges, records, visibility rows and params - on a setup task from here, as soon as the
        // camera cull's occlusion is known (it needs the frame textures: the G-buffer depth's size for the HZB),
        // joined at "Setup: Grass" where CommitFrame makes its buffers and adds its passes. A face view grows
        // none. Nothing between here and the join calls the grass; the TaskGroup joins on every early return.
        // GPU-CULL (UE: every HISM, the grass's included, is occlusion-culled per view whatever draws it): on the
        // deferred path the generation keeps the instances last frame's furthest HZB hides out of the CAMERA's
        // list (the cascades and the TLAS draw every one; phase 2 re-tests them after this frame's HZB,
        // AddFrameGrassPostOcclusion, and draws the found ones through the visibility buffer or their cells),
        // with the grass visibility buffer or without it - so it is this graph's first reader of that HZB
        // (FramePrevHzb, reset here for the frame).
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Grass plan" );
        m_FramePrevHzb               = {};
        const bool        growsGrass = !m_ViewProfile.SceneCapture;
        Common::TaskGroup grassTasks( parallelSetup );
        if ( growsGrass )
        {
            System::GrassOcclusion occlusion{ .Neutral = textures.GraphRefs().System.Black };
            if ( m_RenderPath == Core::RenderPath::Deferred )
            {
                if ( const std::optional<glm::uvec2> hzbSize = FrameHzbSize( graph, textures ) )
                {
                    occlusion.Hzb                = FramePrevHzb( graph, frame, hzbSize->x, hzbSize->y );
                    occlusion.PrevViewProjection = frame.PrevViewProjection;
                    occlusion.Extent             = glm::uvec3(
                         *hzbSize, static_cast<uint32_t>( std::bit_width( std::max( hzbSize->x, hzbSize->y ) ) ) );
                }
            }
            // DEFORM-GRASS-3, GRASS-RASTER-COST: where the field this frame's AddFrameDeformationField brings
            // (about the same unjittered camera position) holds a press - the box of what its contacts wrote, not
            // its whole 82 m window: the camera cull widens a blade's sphere to its laid-flat reach only inside
            // it. No capture this frame, a reflection capture's face (no field of its own,
            // AddFrameDeformationField), or nothing pressed: none, every blade keeps its upright sphere - and the
            // TLAS traces no pressed blade BLAS (RT-PRESS-LAZY, GrassRenderer::HoldsPress).
            m_Systems.Grass->SetTrampleWindow( m_FrameDeformationCaptured && !m_ViewProfile.SceneCapture
                                                    ? m_DeformationField.TrampledBox( frame.CameraPosition )
                                                    : System::GrassRenderer::NoTrampleWindow() );
            // NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast): the keys name these exact types
            m_Systems.Grass->PrepareFrame( frame, *m_Systems.Mesh.get(), ViewRayTracingSceneRequired(), occlusion,
                                           parallelSetup );
            // NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
            auto* const grass = m_Systems.Grass.get();
            grassTasks.Launch( "Grass: Plan frame",
                               Common::InlineJob( [grass]() noexcept { grass->PlanFrame(); } ) );
        }
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Sky light" );
        AddFrameSkyLight( graph, textures );
        // The cloud layer's shadow map BEFORE the per-view sky LUTs: they march the sun term through it (UE
        // VolumetricCloud "Shadow On Atmosphere" - the aerial perspective and the Sky-View LUT darken under a
        // cloud), as do the lit passes and the froxels after them. It reads no depth, G-buffer or LUT; the
        // frame's refusals below it are error returns that drop the whole graph.
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Cloud shadow map" );
        AddFrameCloudShadowMap( graph, textures );
        // The per-view sky LUTs (Sky-View, aerial perspective) right after the cached pair they sample, ahead of
        // every reader (UE RenderSkyAtmosphereLookUpTables, before the base pass): the sky behind the scene, the
        // clouds wherever they are added, the fog, the translucency - all read this frame's LUTs.
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Sky atmosphere LUTs" );
        AddFrameSkyAtmosphereLuts( graph, textures );
        m_FrameCloudsTraced = false;
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Scene view textures" );
        ImportSceneViewTextures( graph, textures );
        // The reflection captures, before any lit node reads them (SceneViewInputs).
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Reflection captures" );
        if ( m_FrameReflectionCaptures )
        {
            const RDG::GpuStatScope gpuStat( RDG::GpuStat::Reflections );
            m_FrameReflectionCaptures->AddPasses( graph, textures, ReadsReflectionCaptures() );
        }
        // The landscape's dice pool (its displaced sub-vertices, evaluated once), before any node that draws the
        // terrain declares its blocks: the cascades, the forward base pass, the G-buffer fill, the virtual
        // shadows.
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Join terrain + water tasks" );
        prepareTasks.Join();
        m_Systems.Terrain->FinishPrepare();
        if ( m_Systems.Water )
            m_Systems.Water->FinishPrepare();
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Landscape dice pool" );
        {
            const RDG::GpuStatScope gpuStat( RDG::GpuStat::Landscape );
            auto* terrain = m_Systems.Terrain.get();
            if ( const Common::BoolResultStr pooled = terrain->AddDicePoolPass( graph, textures ); !pooled )
                LOG_ERROR( "[SceneRenderer] {}: {}", m_ViewResources.GetName(), pooled.GetError() );
        }
        // The view's velocity: one transient of this graph at the RENDER EXTENT (frame.Split.Render: the scene
        // target and the G-buffer are resized to it by ResizeRenderTargets), a colour slot of the scene target
        // (SceneTargetLayout, slot kSceneTargetVelocitySlot) and of the G-buffer (GBufferLayout, slot
        // kGBufferVelocitySlot) — never of a light view (cascades) or a debug target. Created before any node
        // is added; its first writer (ClearMainFramebuffer, the first node on both paths) clears it to no motion.
        // A target at another extent than the view's is refused by name: the frame is not drawn.
        DESERT_PROFILE_PHASE( setupPhases, "Setup: View transients" );
        if ( m_TargetFramebuffer )
        {
            const FramebufferSpecification& target = m_TargetFramebuffer->GetSpecification();
            std::string mismatch = ViewTargetExtentMismatch( frame.Split.Render.Width, frame.Split.Render.Height,
                                                             "scene target", target.Width, target.Height );
            if ( mismatch.empty() && m_GBuffer )
                mismatch = ViewTargetExtentMismatch( frame.Split.Render.Width, frame.Split.Render.Height,
                                                     "G-buffer", m_GBuffer->GetSpecification().Width,
                                                     m_GBuffer->GetSpecification().Height );
            if ( !mismatch.empty() )
            {
                LOG_ERROR( "[SceneRenderer] view '{}' frame refused: {}", m_ViewResources.GetName(), mismatch );
                return;
            }
            const ViewVelocity velocity = CreateViewVelocity(
                 graph, RDG::Extent3D{ frame.Split.Render.Width, frame.Split.Render.Height, 1 }, target.Samples );
            textures.Transients.Velocity = velocity.Resolved;
            textures.AddGraphColor( m_TargetFramebuffer, VelocityColor( velocity, target.Samples ) );
            textures.AddGraphColor( m_GBuffer, VelocityColor( velocity, 1 ) );
            // After the velocity on the scene target (kSceneTargetResponsiveAASlot); the G-buffer has no such slot.
            const ViewVelocity responsive = CreateViewResponsiveAA(
                 graph, RDG::Extent3D{ frame.Split.Render.Width, frame.Split.Render.Height, 1 }, target.Samples );
            textures.Transients.ResponsiveAA = responsive.Resolved;
            textures.AddGraphColor( m_TargetFramebuffer, ResponsiveAAColor( responsive, target.Samples ) );
            // After them on both targets (kSceneTargetThinGeometryCoverageSlot / kGBufferThinGeometryCoverageSlot).
            const ViewVelocity coverage = CreateViewThinGeometryCoverage(
                 graph, RDG::Extent3D{ frame.Split.Render.Width, frame.Split.Render.Height, 1 }, target.Samples );
            textures.Transients.ThinGeometryCoverage = coverage.Resolved;
            textures.AddGraphColor( m_TargetFramebuffer, ThinGeometryCoverageColor( coverage, target.Samples ) );
            textures.AddGraphColor( m_GBuffer, ThinGeometryCoverageColor( coverage, 1 ) );
        }
        const auto values = std::make_shared<FrameValues>();

        // The landscape grass of this view, before every node that draws it (the cascades, the geometry) and
        // before the view's TLAS, whose GPU-written grass rows read its transforms and drawn counts
        // (RayTracingGpuInstanceSource). A face view grows none, as it simulates no particles. Before the GPU
        // scene's sync too: AddFrame submits the grass sections (MeshRenderer::SubmitGpuInstanced), and
        // SyncGpuScene registers the material rows of exactly the sections queued by then — a section queued
        // after it has no row in the scene material table and is refused at draw. The plan ran on its setup task
        // since "Setup: Grass plan" (FPS-GRASS-PLAN): joined here, committed into this graph.
        // FPS-GRASS-SETUP-FUSE: before the grass's CommitFrame too - its camera cull writes the blades' setup
        // records from it.
        // DEFORM-RT-TRAMPLE (UE: one deformation evaluation shared by the raster and the ray-tracing geometry):
        // the deformation field before the TLAS, whose grass rows read it (RayTracingGpuInstances.shader), as well
        // as before any mesh pass - the grass blades of the view, its cascades and its virtual shadow read it
        // (MeshRenderer::SetFrameDeformationField). Where its contacts write is taken first: the update consumes
        // them, and the cascade cache plan below reads it.
        m_FramePendingFootprints = m_FrameDeformationCaptured && !m_ViewProfile.SceneCapture
                                        ? m_DeformationField.PendingFootprints()
                                        : std::vector<glm::vec4>{};
        AddFrameDeformationField( graph, textures, frame );
        DESERT_PROFILE_PHASE( setupPhases, "Setup: Grass" );
        grassTasks.Join();
        // TERRAIN-DICE-CULL: the diced camera rows' ring cells by the camera's frustum and last frame's HZB (the
        // grass plan registered it above: FramePrevHzb hands the same ref), before any node drawing the
        // terrain. FPS-TERRAIN-PREPASS-WAIT: declared BEFORE the grass commit, so it is the FIRST pass of the
        // async run it shares with the grass cull chain ("Grass: Camera Cull Tiles" ..). Its consumer, the
        // terrain depth prepass, comes before any grass consumer, so CutRunsAtConsumers cuts the run right after
        // it: the prepass joins on the cull alone, not on the 7-pass chain the cull used to end (FIELD_Barn: 0.35
        // ms graphics wait before "Deferred: Terrain Depth Prepass"); the grass passes follow on the compute
        // queue and join at their own consumers (UE: the landscape's view cull issued first on async compute).
        {
            // RenderPipeline.LandscapeDiceCullAsync (FPS-TERRAIN-LOD): the cull as an async segment - its first
            // reader is the terrain's first raster (the depth prepass), past the grass commit and the landscape's
            // virtual texture pages declared below, so the graph's join lands after work the cull overlaps.
            const int diceCullAsync =
                 m_Quality.As<int>( Common::Scalability::Parameter::RenderPipelineLandscapeDiceCullAsync );
            System::TerrainRenderer::DiceOcclusion occlusion{ .Neutral = textures.GraphRefs().System.Black,
                                                              .Async   = diceCullAsync != 0 };
            if ( m_RenderPath == Core::RenderPath::Deferred && !m_ViewProfile.SceneCapture )
            {
                if ( const std::optional<glm::uvec2> hzbSize = FrameHzbSize( graph, textures ) )
                {
                    occlusion.Hzb                = FramePrevHzb( graph, frame, hzbSize->x, hzbSize->y );
                    occlusion.PrevViewProjection = frame.PrevViewProjection;
                    occlusion.Extent             = glm::uvec3(
                         *hzbSize, static_cast<uint32_t>( std::bit_width( std::max( hzbSize->x, hzbSize->y ) ) ) );
                }
            }
            const RDG::GpuStatScope gpuStat( RDG::GpuStat::Landscape );
            auto* terrain = m_Systems.Terrain.get();
            if ( const Common::BoolResultStr culled =
                      terrain->AddDiceCullPass( graph, textures, frame, occlusion );
                 !culled )
                LOG_ERROR( "[SceneRenderer] {}: {}", m_ViewResources.GetName(), culled.GetError() );
        }
        if ( growsGrass )
        {
            const RDG::GpuStatScope gpuStat( RDG::GpuStat::Foliage );
            m_Systems.Grass->CommitFrame( graph, *m_Systems.Mesh.get() );
        }
        {
            const RDG::GpuStatScope gpuStat( RDG::GpuStat::Landscape );
            // LANDSCAPE-RVT: the landscape's runtime virtual texture pages, before the G-buffer and forward passes
            // read them (the terrain's G-buffer; on either path the meshes that blend into the ground, RVT-MESH-BLEND).
            auto* terrain = m_Systems.Terrain.get();
            if ( const Common::BoolResultStr virtualTexture =
                      terrain->AddVirtualTexturePasses( graph, textures, frame, !m_ViewProfile.SceneCapture );
                 !virtualTexture )
                LOG_ERROR( "[SceneRenderer] {}: {}", m_ViewResources.GetName(), virtualTexture.GetError() );
        }

        // The scene's GPU scene (current + previous world, both bone palettes of every primitive this view
        // queues), synced once before any pass is declared: every view pass of this frame reads the same rows.
        {
            auto* const       meshes  = m_Systems.Mesh.get();
            const auto* const terrain = m_Systems.Terrain.get();
            // Every landscape tile is a GPU-scene primitive too (its TLAS custom index): world-space vertices, so
            // an identity World.
            DESERT_PROFILE_PHASE( setupPhases, "Setup: Skin cache + displacement" );
            m_ScratchTileMotions.clear();
            for ( const System::TerrainDrawData& tile : terrain->GetQueue() )
                m_ScratchTileMotions.push_back(
                     { .Entity = tile.Landscape.Entity, .Part = 0, .World = glm::mat4( 1.0f ) } );
            // The scene's GPU skin cache (RayTracingSkinCache.hpp): every view of the scene shares it, each
            // skinned primitive is skinned once per frame by the skin step of the first view that queues it, the
            // raster and the TLAS of every view read the result.
            const uint64_t frameNumber = Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
            RayTracing::RayTracingSkinCache* skinCache = nullptr;
            if ( m_FrameRayTracingCache != nullptr )
            {
                m_FrameRayTracingCache->BeginViewFrame( frameNumber );
                skinCache = &m_FrameRayTracingCache->GetSkinCache();
                skinCache->SetEnabled( meshes->IsSkinCacheEnabled() );
                skinCache->SetDisplacement( &m_FrameRayTracingCache->GetDisplacement() );
                // Mesh displacement (DisplacementCache.hpp): this view's level requests, the frame's one
                // displacement (first view), and the twins every pass of this view draws.
                System::DisplacementCache& displacement = m_FrameRayTracingCache->GetDisplacement();
                displacement.SetQuality( System::DisplacementQuality{
                     .Enabled          = m_DisplacementDicingRate > 0,
                     .DicingRatePixels = static_cast<float>( std::max( m_DisplacementDicingRate, 1 ) ),
                     .PoolBytes        = static_cast<uint64_t>( m_DisplacementPoolMiB ) << 20u } );
                if ( const auto* viewCamera = GetMainCamera(); viewCamera != nullptr )
                    meshes->ApplyDisplacement(
                         displacement, meshes->MainLODView( *viewCamera ),
                         static_cast<float>( m_ViewExtent.Height ), frameNumber, !m_ViewProfile.SceneCapture );
            }
            if ( m_FrameGpuScene == nullptr )
            {
                LOG_ERROR( "[SceneRenderer] {}: no scene's GPU scene (BeginScene was not handed a scene); nothing "
                           "is drawn this frame",
                           m_ViewResources.GetName() );
                return;
            }
            DESERT_PROFILE_PHASE( setupPhases, "Setup: GPU scene sync" );
            if ( const Common::BoolResultStr rows =
                      meshes->SyncGpuScene( *m_FrameGpuScene, m_ScratchTileMotions, skinCache, frameNumber,
                                            graph );
                 !rows )
            {
                LOG_ERROR( "[SceneRenderer] {}: the scene's GPU scene could not be synced; nothing is drawn this "
                           "frame: {}",
                           m_ViewResources.GetName(), rows.GetError() );
                return;
            }
            // The skin step is declared by SyncGpuScene into this graph (FPS-ARCH-SETUP): the readers declare the
            // refs it wrote, so the graph barriers each read after the skinning.
            meshes->SkinCacheReads().clear();
            if ( skinCache != nullptr )
                skinCache->DeclareReads( graph, *meshes, frameNumber, meshes->SkinCacheReads() );
            meshes->DeclareCrowdReads( graph );
        }

        const auto sceneColor = [this, &textures]()
        {
            return textures.Refs(
                 { { m_TargetFramebuffer ? m_TargetFramebuffer->GetColorAttachmentImage( 0 ) : nullptr,
                     "SceneColor" } } );
        };

        // Every setup stage closes before the enclosing phase moves on (PhaseTimer::End).
        DESERT_PROFILE_PHASE_END( setupPhases );
        DESERT_PROFILE_PHASE( phases, "SceneRenderer: Grass, TLAS, shadow plan" );
        AddFrameClearMainFramebuffer( graph, textures );

        // The view's TLAS, before any pass that traces rays is declared (RayTracingSceneRenderer.hpp). A frame
        // whose TLAS could not be declared still draws; its ray readers see GetFrame().Built == false.
        {
            // Every RT allocation this block makes is a ledger row of the scene renderer (RT-SCENE-2 contract,
            // Memory accounting). The VIEW's rows — its TLAS storage, its landscape tiles' vertex / index buffers
            // and BLASes — carry this view's instance (RT-LEDGER-2) and are counted in HeldBytes. The scene
            // cache's variant, procedural and skin-cache BLASes and skinned positions carry the SCENE's instance
            // (RayTracingSceneRenderer::AddPasses opens the cache's scope around them): shared, in no view's
            // budget. A mesh BLAS built here by a lazy upload is claimed by the mesh service for its asset (an
            // explicit claim wins and clears the instance). The TLAS instance rows, PrimitiveInstances and the
            // metadata records are the view's persistent row buffers; the graph transients (build scratch, row
            // staging) live in the device's transient heaps, each a TransientHeap row of the Device. The view's
            // scope is OnUpdate's (RT-LEDGER-3), not a second one here.
            // The plan, by stage (GPU-COST-13): one row per stage, inside "Grass, TLAS, shadow plan".
            DESERT_PROFILE_PHASES( planPhases );
            DESERT_PROFILE_PHASE( planPhases, "Plan: View inputs" );
            auto* const     meshes     = m_Systems.Mesh.get();
            const auto*     camera     = GetMainCamera();
            const glm::vec3 viewOrigin = camera != nullptr ? camera->GetPosition() : glm::vec3( 0.0f );
            const float     lensScale =
                 camera != nullptr ? DrawDistanceScale( meshes->MainLODView( *camera ) ) : 1.0f;
            // The view's methods, or the scene's cards this view relights this frame with ray query.
            const bool required = ViewRayTracingSceneRequired() || SurfaceCacheUpdateTracesRayQuery();

            // The landscape tiles first: their vertex compute, then their BLAS requests join the RT scene's
            // dynamic-geometry pass, which the TLAS pass reads (orders it after the builds).
            DESERT_PROFILE_PHASE( planPhases, "Plan: Landscape RT tiles" );
            const auto* const                                   terrain   = m_Systems.Terrain.get();
            std::span<const System::TerrainDrawData>       queue     = terrain->GetQueue();
            const std::span<const System::TerrainInstance> instances = terrain->GetFrameInstances();
            const std::span<const System::TerrainFrameMaterial> materials = terrain->GetFrameMaterials();
            const std::span<const uint32_t>                rows      = meshes->GetOtherGpuInstances();
            // Parallel by construction (PrepareFrame packs one row per queued tile, SyncGpuScene one GpuScene
            // instance per tile record); a mismatch is a broken invariant, said and not traced, never truncated.
            std::vector<RayTracing::LandscapeRayTracingTile> tiles;
            if ( instances.size() != queue.size() || materials.size() != queue.size() ||
                 rows.size() != queue.size() )
            {
                LOG_ERROR(
                     "[SceneRenderer] {}: {} landscape tiles queued but {} terrain rows, {} materials and {} "
                     "GPU-scene rows; the landscape is not in this frame's TLAS",
                     m_ViewResources.GetName(), queue.size(), instances.size(), materials.size(), rows.size() );
                queue = {};
            }
            tiles.reserve( queue.size() );
            for ( std::size_t i = 0; i < queue.size(); ++i )
            {
                const System::TerrainDrawData& draw = queue[i];
                tiles.push_back( { .Entity         = draw.Landscape.Entity,
                                   .GpuSceneRow    = rows[i],
                                   .Heightmap      = draw.Heightmap,
                                   .HeightRevision = draw.Landscape.HeightRevision,
                                   .Weightmap      = draw.Weights.Weightmap,
                                   .WeightRevision = draw.Weights.Revision,
                                   .Instance       = instances[i],
                                   .Weights        = draw.Weights,
                                   .Material       = materials[i] } );
            }
            const Common::BoolResultStr landscape = [&]
            {
                const RDG::GpuStatScope gpuStat( RDG::GpuStat::Landscape );
                return m_LandscapeRayTracing.AddPasses( graph, textures, required, tiles );
            }();
            if ( !landscape )
            {
                LOG_ERROR( "[SceneRenderer] {}: the view's landscape could not enter the TLAS; rays miss it this "
                           "frame: {}",
                           m_ViewResources.GetName(), landscape.GetError() );
            }
            // A failed AddPasses may have registered tiles whose build was never declared: none enters the TLAS,
            // and those tiles stay pending (their target's IsBuilt is false), so the next frame builds them.
            DESERT_PROFILE_PHASE( planPhases, "Plan: TLAS + RT scene" );
            const RayTracing::LandscapeRayTracingFrame& landscapeFrame = m_LandscapeRayTracing.GetFrame();
            // The blade grass's level BLASes (GrassBladeRayTracing.hpp) join the same dynamic-geometry pass: their
            // primitives are the grass sections the gather reads from the mesh renderer. A face view grew no grass
            // this frame (above), so it hands none. The landscape stats stay the landscape's own.
            std::vector<RayTracing::RayTracingDynamicGeometryBuild> builds;
            std::vector<RDG::BufferRef>                             resident;
            if ( landscape.IsSuccess() )
            {
                builds.assign( landscapeFrame.Builds.begin(), landscapeFrame.Builds.end() );
                resident.assign( landscapeFrame.Resident.begin(), landscapeFrame.Resident.end() );
            }
            if ( !m_ViewProfile.SceneCapture )
            {
                const auto* const                                                 grass = m_Systems.Grass.get();
                const std::span<const RayTracing::RayTracingDynamicGeometryBuild> bladeBuilds =
                     grass->GetBladeRayTracing().GetBuilds();
                const std::span<const RDG::BufferRef> bladeResident = grass->GetBladeRayTracing().GetResident();
                builds.insert( builds.end(), bladeBuilds.begin(), bladeBuilds.end() );
                resident.insert( resident.end(), bladeResident.begin(), bladeResident.end() );
            }
            RayTracing::RayTracingExternalPrimitives external{ .Builds = builds, .Resident = resident };
            if ( landscape.IsSuccess() )
                external = { .Primitives       = landscapeFrame.Primitives,
                             .Builds           = builds,
                             .Resident         = resident,
                             .Built            = landscapeFrame.Built,
                             .Refit            = landscapeFrame.Refit,
                             .VertexBytes      = landscapeFrame.VertexBytes,
                             .BlasBytes        = landscapeFrame.BlasBytes,
                             .SegmentRecords   = landscapeFrame.SegmentRecords,
                             .LandscapeOpacity = landscapeFrame.Opacity,
                             .Serial           = landscapeFrame.Serial,
                             .Changed          = landscapeFrame.Changed };

            Common::BoolResultStr tlas = BOOLSUCCESS;
            if ( m_FrameRayTracingCache == nullptr )
                tlas = Common::MakeError(
                     std::string( "OnUpdate ran outside BeginScene/EndScene: no scene ray-tracing cache" ) );
            else
            {
                // RT-FOLIAGE-BLAS: the view's camera block (gust, local wind), what the swaying foliage's wind
                // BLASes are evaluated with - the block the raster's instanced vertex stage reads.
                RDG::BufferRef windCamera;
                if ( required )
                {
                    const ShaderProtocols::Camera windBlock = ShaderProtocols::MakeCameraUB( frame );
                    windCamera = graph.CreateBuffer( RDG::BufferDesc{ sizeof( windBlock ) },
                                                     "RayTracingScene.FoliageWind.CameraUB" );
                    graph.QueueBufferUpload(
                         windCamera, std::as_bytes( std::span<const ShaderProtocols::Camera>( &windBlock, 1 ) ) );
                }
                tlas = m_RayTracingScene.AddPasses( graph, required, *meshes, *m_FrameRayTracingCache, viewOrigin,
                                                    lensScale, external, windCamera );
            }
            for ( const std::string& error : m_RayTracingScene.GetGatherErrors() )
            {
                LOG_ERROR( "[SceneRenderer] {}: a mesh row traces nothing this frame: {}",
                           m_ViewResources.GetName(), error );
            }
            if ( !tlas )
                LOG_ERROR( "[SceneRenderer] {}: the view's TLAS could not be declared; ray-traced methods read "
                           "nothing this frame: {}",
                           m_ViewResources.GetName(), tlas.GetError() );
#if DESERT_DEV_INSTRUMENTS
            // The RT scene's view-memory lines, beside the targets' census, when its TLAS storage is
            // (re)allocated: the moment the view's RT memory steps, not every frame.
            const RayTracing::RayTracingSceneStats& rtStats = m_RayTracingScene.GetStats();
            if ( rtStats.Built && rtStats.TlasBytes != m_LoggedRayTracingTlasBytes )
            {
                m_LoggedRayTracingTlasBytes = rtStats.TlasBytes;
                LOG_INFO( "[ViewMemory] view '{}' {}", m_ViewResources.GetName(),
                          RayTracing::FormatRayTracingSceneMemory( rtStats ) );
                // The view's and the scene's budget entries, from the same rows the budget and the overlay read.
                LOG_INFO( "[ViewMemory] view '{}' ledger: {}", m_ViewResources.GetName(),
                          FormatViewLedgerMemory( TakeLedgerMemory() ) );
            }
#endif

            // THE FRAME'S SUN-SHADOW PATH, decided here ONCE, before any pass that reads it is declared: a
            // ray-traced sun whose frame has no traceable scene (TLAS not built - m_RayTracingScene's frame is
            // only this frame's when AddPasses succeeded - or the trace resources could not be created) resolves
            // to CascadedMaps for the whole frame (LowerShadowsForFrame: the overlay row and one log line name
            // it). Every reader - the cascades below, the depth/normal prepass, the trace, the composite,
            // "Deferred: Generic" - asks SunShadowIsScreenMask() (the ray-traced sun or the virtual shadow map),
            // which reads this resolution. Stochastic traces the sun AND the local lights: both its resources, or
            // neither method this frame.
            DESERT_PROFILE_PHASE( planPhases, "Plan: Method lowering + local shadows" );
            const bool sunTraced = SunShadowIsRayTraced();
            LowerShadowsForFrame(
                 m_RenderMethods,
                 !sunTraced || ( tlas && m_RayTracingScene.GetFrame().Built && EnsureRayTracedShadowResources() &&
                                 ( !LocalLightsAreStochastic() || EnsureMegaLightsResources() ) ) );
            // THE FRAME'S PATH TRACER, decided here the same way: a path-traced view whose frame has no traceable
            // scene (TLAS not built) or whose path tracer could not be brought up resolves to HardwareTraced GI
            // and reflections for the whole frame (LowerPathTracingForFrame: the overlay row and one log line name
            // it). Every reader below asks PathTraced( m_RenderMethods ).
            LowerPathTracingForFrame( m_RenderMethods, !PathTraced( m_RenderMethods ) ||
                                                            ( tlas && m_RayTracingScene.GetFrame().Built &&
                                                              EnsurePathTracerResources() ) );
            ReportRenderMethods( m_RenderMethods );
            // The point and spot lights' shadow views, once the frame's Shadows method is final (and before the
            // maps are imported): tiles of the atlas allocated (and the atlas itself, on the first light that
            // casts), each light's ShadowView written into its payload, and the views whose cached depth is stale
            // marked for this frame's graph (MeshRenderer::LocalShadowPasses). Under Stochastic MegaLights traces
            // the local lights: no map is drawn for any (UE: MegaLights lights render no shadow depths). A
            // path-traced frame draws none either: its paths trace every light's visibility through the TLAS.
            // Under HardwareTraced the deferred composite reads "Shadows: Ray Traced Local" (ShadowMaskSlot), and
            // the maps are drawn only while a queued forward draw in view samples them
            // (LocalShadowMapsRead: meshes, forward terrain, particles, the water, the volumetric fog's froxels) -
            // no reader the masks cannot serve loses its shadows - and for the lights whose denoiser history the
            // video memory does not hold (SelectLocalShadowHistories): the composite reads their map.
            // Under VirtualMaps no atlas is drawn: every reader (the forward and translucent cells, the forward
            // terrain, the water, the composite, the surface cache) reads DESERT_LOCAL_SHADOW_VSM
            // (ForwardShadowMaskVariant).
            {
                DESERT_PROFILE_PASS( "Shadow: UpdateLocalShadows" );
                System::MeshRenderer* const localShadowMeshes = m_Systems.Mesh.get();
                SelectLocalShadowHistories( frame );
                const bool tracedLocal = LocalShadowsAreRayTraced();
                const bool allMapsRead = tracedLocal && LocalShadowMapsRead();
                localShadowMeshes->UpdateLocalShadows(
                     m_PointLight.PointLights, m_PointLightShadows, m_SpotLight.SpotLights, m_SpotLightShadows,
                     !LocalLightsAreStochastic() && !PathTraced( m_RenderMethods ) &&
                          ( !LocalShadowsAreScreenMask() || allMapsRead || !m_LocalShadowMapLights.empty() ),
                     tracedLocal && !allMapsRead ? &m_LocalShadowMapLights : nullptr );
                // The terrain's draws into those views, at the LOD each light asks for (not the camera's, so a
                // cached local shadow survives a camera move), and its cache key, before LocalShadowPasses asks
                // for it (PlanLocalShadowCache). Before this ran, GetLocalShadowCasterLights was empty and every
                // light's key failed - TERRAIN-LOCAL-SHADOW-LOG.
                // NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast): the key names this exact type
                // And each sun cascade's, diced to its own texels (UpdateCascades fitted them above).
                // DL-7: a fixed array on the stack (was a heap vector per frame).
                std::array<float, SceneResources::kMaxCascadeViews> cascadeWorldPerTexel{};
                for ( uint32_t v = 0; v < SceneResources::kMaxCascadeViews; ++v )
                    cascadeWorldPerTexel[v] = localShadowMeshes->GetCascadeWorldPerTexel( v );
                m_Systems.Terrain->PrepareLocalShadowViews( localShadowMeshes->GetLocalShadowCasterLights(),
                                                            cascadeWorldPerTexel );
                // NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
                // The sun cascades' cache plan, from THIS frame's casters: the grass sections were submitted above
                // (GrassRenderer::AddFrame) and the terrain's cascade rows just now, so its key
                // (IShadowCaster::CascadeShadowSignature) is this frame's and the landscape is drawn into the
                // cached static layer (UE: a static landscape in the cached CSM). Nothing between UpdateCascades
                // and here reads the plan; DropDirectionalShadow / InvalidateCascadeCaches below and the passes
                // after. DEFORM-GRASS-2: where this frame's deformation contacts write first (AddFrameDeformationField
                // applies them later in this frame, before the shadow depths), so a standing cache redraws those
                // texels alone; a reflection capture's face keeps no field and hands none.
                localShadowMeshes->SetCascadeFootprints( m_FramePendingFootprints );
                localShadowMeshes->PlanCascadeCache();
                AssignLocalShadowMaskSlots( Core::Frustum( frame.Projection, frame.View ) );
                // The forward terrain's lights now carry their ShadowView / ShadowMaskSlot: the scene's
                // lit-material state goes onto its forward program here (the meshes' forward snapshot).
                // NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast): the key names this exact type
                m_Systems.Terrain->ApplySceneFrame( localShadowMeshes->CaptureFrameState( &frame ) );
                // NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
                // The per-light denoisers' histories: a frame off HardwareTraced parks every one (a method that
                // comes back starts new histories), and the retire queue is drained EVERY frame - a parked history
                // is released once every frame in flight that read it completed, whatever the method is now.
                const auto&    retireFrames      = Engine::FrameManager::GetInstance();
                const uint64_t retireFrame = retireFrames.GetAbsoluteFrameCount();
                if ( !LocalShadowsAreRayTraced() )
                {
                    for ( auto& [sourceId, denoiser] : m_LocalShadowDenoisers )
                        if ( denoiser )
                            m_RetiredLocalShadowDenoisers.Park( std::move( denoiser ), retireFrame );
                    m_LocalShadowDenoisers.clear();
                }
                m_RetiredLocalShadowDenoisers.Collect( retireFrame, retireFrames.GetMaxFramesInFlight() );
            }
            // The maps are imported at the budget taken above, before any pass reads them.
            DESERT_PROFILE_PHASE( planPhases, "Plan: Shadow maps + cascades" );
            ImportViewShadowMaps( graph, textures );
            // The sun's cascades this frame: always under CascadedMaps; under a ray-traced sun only when a program
            // of this frame samples them (SunCascadesRead: blended/glass mesh draws, forward terrain, particles,
            // the water, the volumetric fog's froxels - each program that declares ShadowCascadesTexture; the
            // low-detail sun CSM, budgeted by the Shadows.RayTracedTranslucency* rows). Not drawn -> the view
            // binds the far-plane stand-in, never last drawn frame's maps; drawn after a gap -> every cascade's
            // static cache is redrawn (it went stale while nothing drew it). A path-traced frame reads no cascade:
            // its paths trace the sun's visibility through the TLAS, and the lit passes that sample the maps do
            // not run. EVERY OTHER DIRECTIONAL LIGHT keeps its cascades under the sun's mask (the moon, slot
            // kShadowLightAtmosphere1: DeferredScreenShadowMask::Lights, the surface cache's cascade arm), so the
            // array is drawn while any slot casts. The sun's own slot is dropped when nothing reads it
            // (MeshRenderer::DropDirectionalShadow): its layers are not drawn for the moon's sake, and the
            // receivers that pack DirectionalShadows() below (the composite, the surface cache) see it with no
            // cascade.
            const bool sunCascadesUnread = SunShadowIsScreenMask() && !SunCascadesRead();
            if ( meshes != nullptr && sunCascadesUnread )
                meshes->DropDirectionalShadow( SceneResources::kDirectionalShadowSun );
            const auto anySlotCasts = [meshes]
            {
                for ( const SceneResources::DirectionalShadowView& light : meshes->DirectionalShadows() )
                    if ( light.CastShadows && light.Count > 0 )
                        return true;
                return false;
            };
            m_FrameCascades = meshes != nullptr && !PathTraced( m_RenderMethods ) &&
                              ( !sunCascadesUnread || anySlotCasts() );
            if ( !m_FrameCascades )
                textures.Transients.ShadowCascades = AddFrameNoSunCascades( graph );
            else if ( !m_CascadesDrawnLastFrame )
                meshes->InvalidateCascadeCaches();
            m_CascadesDrawnLastFrame = m_FrameCascades;
        }

        // A face view draws no particles (UE: a capture's ShowFlags.Particles = 0, "usually dynamic, and can't be
        // captured well"), and simulates none: the face views render first in a frame, and the first view to
        // prepare the tick is the one that simulates it.
        DESERT_PROFILE_PHASE( phases, "SceneRenderer: Add passes" );
        // The passes, by stage (GPU-COST-13): one row per stage of building the graph, inside "Add passes".
        DESERT_PROFILE_PHASES( addPhases );
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Particles" );
        if ( !m_ViewProfile.SceneCapture )
            AddFrameParticlesSimulate( graph );

        // The opaque raster of the systems, in this order: the cascade depths (the geometry's shadow lookups read
        // them), the scene target's sky and geometry, the outline mask.
        // This graph's shared traced records (m_TracedFrameShared) are made by their first reader - the surface
        // cache comes before the traced GI - so they are forgotten HERE, before any reader: a handle from the last
        // frame's graph is not a handle in this one.
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Draw bins" );
        m_TracedFrameShared = {};
        m_FrameRadianceCacheUpdate.reset(); // its resource handles are the last graph's (FPS-ASYNC-WAIT)
        // The virtual shadow map's cluster path is this frame's only if its VSM cut sets it again: a frame whose
        // method is not VirtualMaps (or whose cut is refused) holds no last frame's issue or refused groups.
        m_Systems.Mesh->ResetVirtualShadowGeometry();
        // The deformation field was added before the TLAS (AddFrameDeformationField above).
        AddFrameDrawBins( graph, textures, frame );
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Virtual geometry" );
        AddFrameVirtualGeometry( graph, frame );
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Shadow depths" );
        AddFrameShadowDepths( graph, textures );
        // The view's light grid, read by every lit node after it (the forward meshes of the base pass, the
        // deferred composite, the glass).
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Light grid + forward volumes" );
        // RENDER-CPU-COST-1: a row of its own per step (the phase had none: 0.35 ms self on the turn).
        DESERT_PROFILE_PHASES( lightGridPhases );
        DESERT_PROFILE_PHASE( lightGridPhases, "Light grid setup: Grid" );
        // THE LIGHT FUNCTION ATLAS (UE FLightFunctionAtlas): the tiles AddPointLight / AddSpotLight handed out,
        // drawn before any lit pass on EITHER path, the atlas slot stamped on every light with a tile BEFORE
        // AddFrameLightGrid copies the rows into "Upload: Lights.Point/Spot" (QueueBufferUpload copies at the call:
        // a stamp after it never reached the GPU). The imported atlas rides with the rows (ViewLightBuffers::
        // LightFunctionAtlas): every pass that binds them declares it. A frame with no light function adds no node
        // and stamps nothing: its lights keep tile -1 and shade exactly as before.
        RDG::TextureRef lightFunctionAtlas;
        if ( const int32_t atlasSlot =
                  m_LightFunctions.PrepareFrame( static_cast<float>( m_SceneTimeSeconds ), GetPipelineCache() );
             atlasSlot > 0 && m_LightFunctions.HasDraws() )
        {
            for ( auto& point : m_PointLight.PointLights )
                if ( point.LightFunctionTile >= 0 )
                    point.LightFunctionAtlasTexture = atlasSlot;
            for ( auto& spot : m_SpotLight.SpotLights )
                if ( spot.LightFunctionTile >= 0 )
                    spot.LightFunctionAtlasTexture = atlasSlot;
            lightFunctionAtlas =
                 textures.Import( m_LightFunctions.GetAtlas(), "LightFunctionAtlas", RDG::Access::SampledGraphics );
            const RDG::GpuStatScope gpuStat( RDG::GpuStat::Lighting );
            m_LightFunctions.AddPasses( graph, lightFunctionAtlas );
        }
        const LightGridParamsPayload lightGrid = AddFrameLightGrid( graph, textures, frame );
        textures.Transients.Lights.LightFunctionAtlas = lightFunctionAtlas;
        // The water's caustics, read by every sun receiver of both paths (the forward base pass, the deferred
        // direct lighting, the glass, the forward terrain) through the scene/view inputs.
        AddFrameWaterCaustics( graph, textures, frame );
        DESERT_PROFILE_PHASE( lightGridPhases, "Light grid setup: World grid + distance field" );
        // The MegaLights translucency volume the forward and glass cells read starts OFF (the neutral block); it is
        // lit by AddFrameMegaLightsVolume once its visibility source is drawn - before the base pass on the forward
        // path, after the virtual shadow map on the deferred one (its readers there are the glass and the
        // translucency: the deferred base pass draws no mesh).
        textures.Transients.MegaLightsVolume =
             System::AddMegaLightsVolumeOff( graph, textures.GraphRefs().System.Black3D );
        if ( WorldLightGridRead() )
            AddFrameLightGridWorld( graph, textures, frame );
        if ( GlobalDistanceFieldRead() )
            AddFrameGlobalDistanceField( graph, textures, frame );
        // THE FORWARD SHADING PATH UNDER Shadows VirtualMaps (UE: virtual shadow maps are independent of the
        // shading path): the point/spot lights' pages before the base pass, whose forward cells read the map itself
        // (DESERT_LOCAL_SHADOW_VSM) - the atlas is not drawn. No G-buffer: no sun pages (the forward sun reads its
        // cascades) and no screen masks; each light's coarse mip is marked ("VSM: Mark Coarse") and a receiver
        // reads its own mip where mapped, the coarse one otherwise (VsmLocalOccluderDistance).
        // The forward depth prepass (UE forward: the full depth prepass, every forward frame) runs first: "VSM: Mark
        // Local" marks the pages its pixels read, as it does the deferred G-buffer's, and the base pass tests
        // CloserOrEqual against it and writes no depth.
        DESERT_PROFILE_PHASE( lightGridPhases, "Light grid setup: Forward prepass + volume" );
        if ( m_RenderPath != Core::RenderPath::Deferred || !m_GBuffer )
        {
            const RDG::TextureRef sceneDepth = AddFrameForwardDepthPrepass( graph, textures );
            // "VSM: Mark Local" and the MegaLights volume's screen trace (its HZB) read a single-sample depth: at
            // MSAA the prepass's multisampled depth through its own resolve, once (the base pass writes no depth,
            // so this is the opaque depth the receivers read).
            const bool volumeTracesScreen = LocalLightsAreStochastic() && StochasticTraceSources().ScreenTrace();
            // A casting light without a shadow map is traced on this depth's hierarchy by the base pass.
            const bool baseTracesScreen = LocalLightsNeedScreenTrace();
            const RDG::TextureRef prepassDepth =
                 sceneDepth.IsValid() && ( LocalLightsReadVirtualPages() || volumeTracesScreen || baseTracesScreen )
                      ? AddFrameSceneDepthResolve( graph, textures, "Forward: Prepass DepthResolve" )
                      : RDG::TextureRef{};
            // Stochastic with vsm+screen: the volume's froxels read the same local pages (MegaLightsVolumeVirtual).
            if ( LocalLightsReadVirtualPages() )
            {
                m_FrameVsmPages.reset();
                (void)AddFrameVirtualShadows( graph, textures, prepassDepth, {}, glm::vec3( 0.0f, 1.0f, 0.0f ),
                                              frame, {} );
            }
            if ( baseTracesScreen && prepassDepth.IsValid() && EnsureScreenTraceResources() )
                AddFrameHZB( graph, textures, prepassDepth );
            AddFrameMegaLightsVolume( graph, textures, frame, lightGrid, prepassDepth );
        }
        DESERT_PROFILE_PHASE_END( lightGridPhases );
        // THE LUMEN SCENE'S LIGHTING BEFORE THE G-BUFFER (UE: the async Lumen scene lighting overlapping the base
        // pass; an async pass is declared as early as its inputs allow, since RDGCompile never moves one). The
        // surface cache's capture, direct lighting and lighting tiles read the cascades and the local shadow atlas
        // (AddFrameShadowDepths), the light buffers and the world grid (AddFrameLightGrid,
        // AddFrameLightGridWorld), the distance fields (AddFrameGlobalDistanceField), the TLAS and the cloud map
        // (the graph head) - no G-buffer texel - so its async run forks here and gathers while the graphics queue
        // rasters the G-buffer, instead of forking after it and lengthening the GI chain the composite joins. Its
        // radiosity stays in AddFrameTracedGI, after the radiance cache update that marks its probes from the
        // G-buffer's depth. Under virtual local pages its cards read the pages AddFrameVirtualShadows draws from
        // the G-buffer's depth (LocalLightsReadVirtualPages picks the lighting program): declared after them,
        // below.
        const bool deferredLighting =
             m_RenderPath == Core::RenderPath::Deferred && m_GBuffer && !PathTraced( m_RenderMethods );
        const bool surfaceCacheBeforeGBuffer = deferredLighting && !LocalLightsReadVirtualPages();
        if ( surfaceCacheBeforeGBuffer )
        {
            DESERT_PROFILE_PHASE( addPhases, "Add passes: Surface cache" );
            AddFrameSurfaceCache( graph, textures, frame );
        }
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Base pass" );
        AddFrameBasePass( graph, textures );
        // The selection outline's mask, which a face view's missing post chain would never read.
        if ( !m_ViewProfile.SceneCapture )
            AddFrameSilhouette( graph, textures );
        // A forward view lights its pixels with the sky's cubes: its captures are measured with the same.
        if ( m_RenderPath != Core::RenderPath::Deferred || !m_GBuffer )
            AddFrameReflectionCaptureUpdate( graph, textures, false );

        // Deferred: fill the G-buffer, then shade it (or show a debug channel) into the scene target before
        // the post chain.
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Opaque path setup" );
        if ( m_RenderPath == Core::RenderPath::Deferred && m_GBuffer )
        {
            auto*                              meshRenderer = m_Systems.Mesh.get();
            const std::vector<RDG::TextureRef> gbuffer = textures.Colors( m_GBuffer, "GBuffer" );

            // GRASS-VIS: the visibility buffer is allocated and cleared BEFORE the G-buffer's setup decides which
            // blade sections leave it, so a buffer that could not be made keeps every blade on the G-buffer path.
            VirtualGeometry::VisibilityBufferFrame grassVisibility;
            // GRASS-GPU-BASES: the grass's rows are the blades' [0, B) and the view's mesh range [B, E), E capped at
            // what a visibility word addresses (GrassCull's FIRSTS cuts the mesh instances past it). Only the
            // blades' rows can pass it: then the path is refused this frame, said with B and E when it starts,
            // and the grass draws through the G-buffer.
            const uint64_t   grassRows    = m_Systems.Grass->VisibilityRows();
            const glm::uvec2 meshRows     = m_Systems.Grass->VisibilityMeshRows();
            const bool       rowsOverflow = m_Systems.Grass->VisibilityRowsOverflow();
            if ( m_GrassVisibilityBuffer && rowsOverflow && !m_GrassVisibilityRowsOverflow )
                LOG_ERROR( "[SceneRenderer] {}: the grass draws through the G-buffer: its rows (blades [0, {}), "
                           "meshes [{}, {})) pass the {} a visibility word addresses (32 - kVisTriangleBits bits)",
                           m_ViewResources.GetName(), grassRows, meshRows.x, meshRows.y,
                           uint64_t{ 1 } << ( 32u - VirtualGeometry::kVisTriangleBits ) );
            m_GrassVisibilityRowsOverflow = m_GrassVisibilityBuffer && rowsOverflow;
            // VG-SW-RASTER R2: the view keeps the buffer for the grass, for the VG's SW clusters, or for both; the
            // grass's sections join it only when the grass draws through it (empty spans: no grass section).
            const bool grassOnVisibility = m_GrassVisibilityBuffer && !rowsOverflow;
            const bool vgOnVisibility    = m_FrameVirtualGeometry && m_FrameVirtualGeometry->SoftwareRaster;
            if ( ( grassOnVisibility || vgOnVisibility ) && meshRenderer != nullptr )
            {
                VirtualGeometry::GrassVisibilitySections grassSections{};
                if ( grassOnVisibility )
                {
                    grassSections.BladeFirstRows     = m_Systems.Grass->VisibilitySectionFirstRows();
                    grassSections.MeshSectionRecords = m_Systems.Grass->VisibilityMeshSectionRecords();
                    if ( !grassSections.MeshSectionRecords.empty() )
                        grassSections.SetupRecords = m_Systems.Grass->BladeSetupRef();
                }
                auto made =
                     m_GrassVisibility.AddFrame( graph, m_RenderExtent.Width, m_RenderExtent.Height, grassSections );
                if ( made )
                {
                    grassVisibility = made.GetValue();
                    m_GrassVisibilityError.clear();
                }
                else if ( made.GetError() != m_GrassVisibilityError )
                {
                    m_GrassVisibilityError = made.GetError();
                    LOG_ERROR( "[SceneRenderer] {}: the grass draws through the G-buffer: {}",
                               m_ViewResources.GetName(), m_GrassVisibilityError );
                }
            }
            // VG-SW-RASTER: the main cut's SW clusters (AddFrameVirtualGeometry split them only when this view
            // keeps a visibility buffer) atomic-maxed into the same words after their clear, their rows past
            // every grass row (GrassRenderer::VisibilityRows), so the grass's depth pass and HZB see them.
            if ( grassVisibility.IsValid() && vgOnVisibility && m_FrameDrawBins && m_VirtualGeometry )
            {
                const FrameDrawBins&        bins = *m_FrameDrawBins;
                const FrameVirtualGeometry& cut  = *m_FrameVirtualGeometry;
                const ViewFrame* const      view = GetViewFrame();
                VirtualGeometry::ClusterCullResult culled;
                culled.VisibleClusters = cut.VisibleClusters;
                culled.RasterArgs      = cut.RasterArgs;
                culled.VisibleCapacity = cut.VisibleCapacity;
                // The VG rows follow the grass's when the grass shares the buffer, else they start at 0: the row
                // base of the gate the main cut asked before its HW/SW split (one gate, one row base; it passed
                // there, so cut.SoftwareRaster is set only when it passes here too).
                const Common::ResultStr<uint32_t> rows = VirtualGeometrySwRasterRowBase( cut.VisibleCapacity );
                if ( !rows && rows.GetError() != m_VirtualGeometrySwRasterError )
                {
                    LOG_ERROR( "[SceneRenderer] {}: {}", m_ViewResources.GetName(), rows.GetError() );
                    m_VirtualGeometrySwRasterError = rows.GetError();
                }
                if ( rows && view != nullptr && cut.Pass < GpuDriven::kMeshPassCount )
                {
                    const uint32_t rowBase  = rows.GetValue();
                    const auto vgMeshes = VirtualGeometry::VirtualMeshTable::Get().Import( graph );
                    const GpuDriven::PassDrawBuffers& passSlots = bins.Upload.Passes[cut.Pass];
                    const GpuDriven::PassDrawTable&   passTable =
                         meshRenderer->GetDrawCommandCache()->Passes()[cut.Pass];
                    const Common::BoolResultStr sw = m_VirtualGeometry->AddSoftwareRaster(
                         graph, bins.Scene, vgMeshes, passSlots, bins.Upload.SubmeshTransforms, culled,
                         grassVisibility.Words, view->JitteredViewProjection, rowBase, false );
                    // R2: the frame now carries VG rows - its depth, classify, material depth and the VG resolve
                    // run for them with or without a grass section (SceneRendererFrameMesh.cpp); R1: the tables
                    // "Grass: Visibility Material Depth" walks from a VG row to its IndirectGroup.
                    if ( sw )
                    {
                        grassVisibility.VgFirstRow        = rowBase;
                        grassVisibility.VgRowCount        = cut.VisibleCapacity;
                        grassVisibility.VgVisibleClusters = cut.VisibleClusters;
                        grassVisibility.VgGroups          = {
                                      .Instances      = bins.Scene.Instances,
                                      .PrimitiveDraws = passSlots.PrimitiveDraws,
                                      .DrawSlots      = passSlots.DrawSlots,
                                      .Bins           = passSlots.Bins,
                                      .Clusters       = vgMeshes.Clusters,
                                      .Dags           = vgMeshes.Dags,
                                      .PrimitiveRows  = static_cast<uint32_t>( passTable.PrimitiveDraws.size() ),
                                      .DrawSlotRows   = static_cast<uint32_t>( passTable.DrawSlots.size() ),
                                      .BinRows        = static_cast<uint32_t>( passTable.Bins.size() ),
                                      .GroupCount     = static_cast<uint32_t>( passTable.Groups.size() ) };
                    }
                    if ( !sw && sw.GetError() != m_VirtualGeometrySwRasterError )
                    {
                        LOG_ERROR( "[SceneRenderer] {}: {}", m_ViewResources.GetName(), sw.GetError() );
                        m_VirtualGeometrySwRasterError = sw.GetError();
                    }
                }
            }
            // VG-SW-RASTER: the post cut splits HW/SW by FrameVirtualGeometry::SoftwareRaster
            // (AddFrameVirtualGeometryPostOcclusion); without the main SW raster's rows in the visibility buffer
            // (refused above, logged) no "Software Raster Post" runs, so the post cut keeps every cluster on the
            // hardware raster instead of handing clusters to a raster that never comes.
            if ( m_FrameVirtualGeometry && m_FrameVirtualGeometry->SoftwareRaster &&
                 !grassVisibility.HasVirtualGeometryRows() )
                m_FrameVirtualGeometry->SoftwareRaster = false;
            // THE MESHES' EARLY-Z MODE (UE r.EarlyZPass; RenderPipeline.EarlyZPass, default Masked). UE DBuffer
            // decals force the full early-Z (r.EarlyZPass 2 when r.DBuffer is on): "Deferred: Decals" runs between
            // the prepass and the base pass and reconstructs every receiver from that depth, so a frame with a
            // decal prepasses every opaque mesh too. Without one the alpha-tested meshes alone pay a depth-only
            // draw (their clip once, then EQUAL in the G-buffer); an opaque mesh's own depth write in the G-buffer
            // is cheaper than a second draw of it.
            Common::Scalability::EarlyZPassMode earlyZ =
                 m_Quality.As<Common::Scalability::EarlyZPassMode>( Common::Scalability::Parameter::EarlyZPass );
            if ( m_Decals.HasDecals() && meshRenderer != nullptr )
                earlyZ = Common::Scalability::EarlyZPassMode::All;
            if ( meshRenderer != nullptr )
            {
                // The grass's sections leave the G-buffer path only when the grass itself chose the buffer: a
                // frame made for the VG's SW rows alone keeps every blade on its cells (R2).
                meshRenderer->SetGrassVisibilityActive( grassVisibility.IsValid() && grassOnVisibility );
                // UE r.EarlyZPass: which meshes "Deferred: Masked Depth Prepass" draws (MeshRenderer::SetEarlyZPass).
                meshRenderer->SetEarlyZPass( earlyZ );
                // UE r.MinScreenRadiusForDepthPrepass: the large opaque occluders written before the masked
                // prepass under Masked (MeshRenderer::SetEarlyZOccluderScreenRadius; thousandths of the screen).
                meshRenderer->SetEarlyZOccluderScreenRadius(
                     static_cast<float>(
                          m_Quality.As<int>( Common::Scalability::Parameter::EarlyZOccluderScreenRadius ) ) /
                     1000.0f );
            }
            // THE GROUND'S DEPTH PREPASS, by its own rule (UE: the landscape is an occluder of every depth pass,
            // whatever r.EarlyZPass admits of the meshes): "Deferred: Terrain Depth Prepass" (AddFrameGBuffer)
            // runs whenever the frame runs an early-Z pass at all - the meshes' Masked as much as All - and only
            // beside the meshes' node: without a mesh renderer no prepass runs and "TerrainGBuffer" writes its
            // own depth.
            if ( auto* ground = m_Systems.Terrain.get(); ground != nullptr )
            {
                const bool groundPrepass =
                     meshRenderer != nullptr && earlyZ != Common::Scalability::EarlyZPassMode::Off;
                ground->SetDepthPrepass( groundPrepass );
            }
            // This view's decals (fade, cull, program, sort, rows) before AddFrameGBuffer declares "Deferred:
            // Decals"; the box matrices are the jittered ones the prepass depth was rastered with, so a depth
            // texel reconstructs exactly into the box. Every view prepares (it clears the last view's draws); with
            // no mesh renderer there is no full prepass and AddFrameGBuffer adds no decal node.
            m_Decals.PrepareFrame( frame.JitteredViewProjection, frame.CameraPosition, frame.Projection[1][1],
                                   GetPipelineCache() );
            DESERT_PROFILE_PHASE( addPhases, "Add passes: GBuffer" );
            // A view with decals or a prepassed ground rasters the grass's phase 1 inside AddFrameGBuffer, before
            // "Deferred: Decals" and the base pass, so "TerrainGBuffer" rejects the ground under the blades
            // (FPS-HZB-CULL).
            const bool grassRasteredBeforeDecals =
                 AddFrameGBuffer( graph, textures, meshRenderer, grassVisibility );
            AddFrameTerrainGBuffer( graph, textures );
            // The opaque / masked particle sprites and ribbons, into the same G-buffer (UE: in the base pass); a
            // face view draws no particles (AddFrameParticlesSimulate above).
            if ( auto* particles = m_Systems.Particle.get(); particles != nullptr && !m_ViewProfile.SceneCapture )
                AddSystemRaster( graph, textures, particles->GBufferPass() );
            if ( grassVisibility.IsValid() && !grassRasteredBeforeDecals )
                AddFrameGrassVisibility( graph, textures, meshRenderer, grassVisibility, false );
            // Two-phase occlusion: this frame's HZB of that depth, then what last frame's HZB held back from the
            // bins and this one finds visible - and from the grass's camera list (GRASS-VIS).
            DESERT_PROFILE_PHASE( addPhases, "Add passes: Post-occlusion + depth" );
            // RENDER-CPU-COST-1: a row of its own per step (the phase had none: 0.67 ms self on the turn).
            DESERT_PROFILE_PHASES( postOcclusionPhases );
            DESERT_PROFILE_PHASE( postOcclusionPhases, "Post-occlusion setup: Draw bins" );
            AddFrameDrawBinsPostOcclusion( graph, textures, meshRenderer, frame );
            DESERT_PROFILE_PHASE( postOcclusionPhases, "Post-occlusion setup: Grass" );
            AddFrameGrassPostOcclusion( graph, textures, meshRenderer, frame, grassVisibility );
            // VG-SW-RASTER (UE Nanite: one SW raster per pass into the same VisBuffer64): the post cut's SW
            // clusters, appended to the main cut's VisibleClusters (AddFrameVirtualGeometryPostOcclusion), into the
            // same words at the same row base, before "Grass: Visibility Classify" reads them; their depth reaches
            // the G-buffer through "Grass: Visibility Depth Post-Occlusion" and their material through the VG
            // resolve, whose rows [VgFirstRow, + VgRowCount) already span the whole shared list.
            if ( grassVisibility.HasVirtualGeometryRows() && m_FrameVirtualGeometry &&
                 m_FrameVirtualGeometry->PostRasterArgs.IsValid() && m_FrameDrawBins && m_VirtualGeometry &&
                 meshRenderer != nullptr && m_FrameVirtualGeometry->Pass < GpuDriven::kMeshPassCount )
            {
                const FrameDrawBins&        bins = *m_FrameDrawBins;
                const FrameVirtualGeometry& cut  = *m_FrameVirtualGeometry;
                if ( const ViewFrame* const view = GetViewFrame(); view != nullptr )
                {
                    VirtualGeometry::ClusterCullResult culled;
                    culled.VisibleClusters = cut.VisibleClusters;
                    culled.RasterArgs      = cut.PostRasterArgs;
                    culled.VisibleCapacity = cut.VisibleCapacity;
                    const Common::BoolResultStr sw = m_VirtualGeometry->AddSoftwareRaster(
                         graph, bins.Scene, VirtualGeometry::VirtualMeshTable::Get().Import( graph ),
                         bins.Upload.Passes[cut.Pass], bins.Upload.SubmeshTransforms, culled, grassVisibility.Words,
                         view->JitteredViewProjection, grassVisibility.VgFirstRow, true );
                    if ( !sw && sw.GetError() != m_VirtualGeometrySwRasterError )
                    {
                        LOG_ERROR( "[SceneRenderer] {}: {}; the post cut's SW clusters are not drawn this frame",
                                   m_ViewResources.GetName(), sw.GetError() );
                        m_VirtualGeometrySwRasterError = sw.GetError();
                    }
                }
            }
            if ( grassVisibility.IsValid() )
                AddFrameGrassVisibilityResolve( graph, textures, meshRenderer, grassVisibility );
            DESERT_PROFILE_PHASE( postOcclusionPhases, "Post-occlusion setup: Forward depth + normal" );
            AddFrameForwardDepthNormal( graph, textures, meshRenderer );
            DESERT_PROFILE_PHASE( postOcclusionPhases, "Post-occlusion setup: Depth resolve + sky" );
            AddFrameDepthResolve( graph, textures );
            // The scene target's depth is the opaque scene's now: the sky behind it, before the composite (which
            // discards the texels it shades) and before every node that reads the scene colour. Not between the
            // traced GI's fork and its join: it loads every scene-target attachment, the velocity the screen
            // probes read on the async pipe among them (a graphics write after an async read joins the run there).
            AddFrameSkyBehindScene( graph, textures );
            DESERT_PROFILE_PHASE_END( postOcclusionPhases );

            // THE PATH-TRACED FRAME (UE RenderPathTracing): the lit image is the path tracer's accumulation,
            // written over the scene colour in place of the deferred lighting chain - no SSAO, surface cache,
            // screen or traced GI, SSR, sun mask, composite, scene copy, water or glass (the paths integrate what
            // those approximate). The G-buffer and depth above stay: the overlays, the editor's grid and the
            // velocity read them.
            DESERT_PROFILE_PHASE( addPhases, "Add passes: Deferred lighting" );
            if ( PathTraced( m_RenderMethods ) )
            {
                if ( const Common::BoolResultStr traced = AddFramePathTracing( graph, textures, frame ); !traced )
                {
                    LOG_ERROR( "[SceneRenderer] {}: the path tracer refused the frame; the scene colour shows the "
                               "unlit base pass: {}",
                               m_ViewResources.GetName(), traced.GetError() );
                }
            }
            else
            {
                const FrameSun  sun        = GetFrameSun();
                const glm::vec4 lightDir   = sun.Direction;
                const glm::vec4 lightColor = sun.ColorIntensity;
                // THE VIRTUAL SHADOW MAP before its first reader (UE: VSM page marking and rendering after the
                // base pass, before the lighting): the surface cache's cards and every forward cell read the point/
                // spot lights' shadows from it (DESERT_LOCAL_SHADOW_VSM), the composite its masks. Under VirtualMaps
                // the translucent front layer's G-buffer is drawn first: its depth marks the pages the glass reads
                // ("VSM: Mark Receivers"), and the front layer's reflections below reuse it.
                // "VSM: Project" writes the sun's screen mask the composite's DESERT_SUN_SHADOW_SCREEN_MASK
                // permutation reads; under VirtualMaps the point/spot lights' pages share the sun's map: one page
                // pass for both, and "VSM: Project Local" writes the local masks the composite reads as the traced
                // ones.
                // RENDER-CPU-COST-1: the lighting chain's setup in rows of its own (the phase had none: 0.53 ms
                // self on the turn, scn-1104-073309).
                DESERT_PROFILE_PHASES( lightingPhases );
                DESERT_PROFILE_PHASE( lightingPhases, "Deferred lighting: Virtual shadows + volume" );
                m_FrameVsmPages.reset();
                std::optional<FrontLayerSurface> frontLayerSurface;
                if ( LocalShadowsAreVirtual() && meshRenderer != nullptr )
                    if ( const FrontLayerWriters writers = BuildFrontLayerWriters( meshRenderer ); writers.Any() )
                        frontLayerSurface =
                             AddFrameFrontLayerSurface( graph, textures, meshRenderer, gbuffer, writers );
                const RDG::TextureRef receivers[] = { frontLayerSurface ? frontLayerSurface->Depth
                                                                        : RDG::TextureRef{} };
                const FrameVirtualShadows virtualShadows =
                     SunShadowIsVirtual() ? AddFrameVirtualShadows( graph, textures,
                                                                    textures.Depth( m_GBuffer, "GBuffer" ), gbuffer,
                                                                    -glm::vec3( lightDir ), frame, receivers )
                                          : FrameVirtualShadows{};
                // The MegaLights volume after its visibility source (the TLAS, or the local pages just drawn) and
                // before its first reader (the front layer, the glass).
                AddFrameMegaLightsVolume( graph, textures, frame, lightGrid, {} );

                DESERT_PROFILE_PHASE( lightingPhases, "Deferred lighting: SSAO + surface cache" );
                AddFrameTileClassify( graph, textures, gbuffer );
                AddFrameSSAO( graph, textures, gbuffer, frame );
                // The cards lit through the virtual local pages just drawn (AddFrameVirtualShadows); otherwise the
                // surface cache was declared before the G-buffer (surfaceCacheBeforeGBuffer).
                if ( !surfaceCacheBeforeGBuffer )
                    AddFrameSurfaceCache( graph, textures, frame );

                // The screen traces - SSR's rays and the screen probes' (UE ScreenProbeTraceScreenTextures) - walk
                // this frame's HZB and return LAST frame's lit scene at a hit: the view's scene colour history,
                // which this frame's scene copy below refills.
                // ScreenSpace, SoftwareTraced and HardwareTraced run the same pass (the traced two its traced
                // permutation over their tracer, AddFrameSSR).
                DESERT_PROFILE_PHASE( lightingPhases, "Deferred lighting: Screen trace + traced GI" );
                const Common::Scalability::ReflectionMethod reflections = m_RenderMethods.Reflections.Effective;
                System::SSRRenderer* const                  ssr =
                     ( reflections == Common::Scalability::ReflectionMethod::ScreenSpace ||
                       reflections == Common::Scalability::ReflectionMethod::SoftwareTraced ||
                       reflections == Common::Scalability::ReflectionMethod::HardwareTraced ) &&
                               EnsureSSRResources()
                                           ? m_Systems.SSR.get()
                                           : nullptr;
                const bool             probesTrace = RadianceCacheRuns() && m_GIPipeline.ScreenProbes;
                // The radiance cache's update (Mark .. Trace) ahead of the screen trace's HZB (FPS-PROBE-WAIT-2):
                // it reads the depth and the normals, no HZB, so its async run forks at the depth's last writer.
                // Only on a frame whose cache holds no filtered update yet: otherwise the readers read the last
                // update and this frame's is declared after the last reader (FPS-ASYNC-WAIT,
                // AddFrameTracedGIUpdate).
                const std::optional<TracedGIUpdate> tracedGI =
                     AddFrameTracedGIUpdate( graph, textures, gbuffer, lightDir, lightColor, frame );
                // Its update after the last reader of the cache, at the graph's tail (FPS-ASYNC-WAIT).
                if ( tracedGI && tracedGI->UpdateAfterReaders )
                    m_FrameRadianceCacheUpdate = tracedGI;
                const FrameScreenTrace screenTrace =
                     ( ssr != nullptr || ( probesTrace && EnsureScreenTraceResources() ) ||
                       ( m_RenderMethods.GlobalIllumination.Effective ==
                              Common::Scalability::GIMethod::ScreenSpace &&
                         EnsureSSGIResources() ) )
                          ? AddFrameScreenTrace( graph, textures, frame )
                          : FrameScreenTrace{};
                AddFrameTracedGIGather( graph, textures, gbuffer, tracedGI, screenTrace, frame );
                AddFrameSSGI( graph, textures, gbuffer, screenTrace, frame );
                // THE GRAPHICS QUEUE'S WORK WHILE THE GI GATHERS (UE FDeferredShadingSceneRenderer::Render:
                // Lumen's gather on the async pipe while the graphics pipe renders what reads none of it - the
                // volumetric fog among it, ComputeVolumetricFog before the lights). The radiance cache above forks
                // after the depth and the screen probes after the screen trace (the surface cache's run forked
                // before the G-buffer, surfaceCacheBeforeGBuffer) and join at their first readers (the
                // reflections, the composite: RDGCompile CutRunsAtConsumers), so every node declared between the
                // two that reads nothing the runs write - and writes nothing they read - fills the graphics
                // queue's wait instead of sitting after the join. The volumetric fog's froxels: the light grid,
                // the cascades and the local shadows (atlas or virtual maps, all drawn above), the distant sky
                // light and their own history, into their own volumes; their readers (the height fog, the
                // translucency) come after the composite (AddFrameOpaqueFog). The cascades themselves cannot come
                // here: the surface cache's card lighting reads them (AddFrameSurfaceCache: DeferredCascadeShadow)
                // and both runs read the cards.
                DESERT_PROFILE_PHASE( lightingPhases, "Deferred lighting: Volumetric fog + clouds" );
                AddFrameVolumetricFog( graph, textures, frame );
                // THE CLOUDS BETWEEN THE SCREEN PROBES' FORK AND THEIR JOIN (UE: the volumetric render target
                // traced before the lights while Lumen's gather runs on the async queue). The march, its temporal
                // resolve and its upsample read the sky LUTs (the graph head), the cloud shadow map and the scene
                // depth - nothing the async runs write. FPS-CLOUDS-MARCH: they run on the async queue as their
                // own run after the probes' (CloudQueue::AsyncCompute), joined only at their composite in the
                // translucency, so the graphics queue pays none of the march (0.46-0.49 ms on FIELD-BARN-TURN);
                // the reflections and the composite still wait only on the runs they read (RDGCompile
                // FindAsyncRuns: the join at the first consumer). Here only when the depth they march
                // against is already final (otherwise after the opaque scene, below): a single-sample target (no
                // resolve after the opaque passes) and no "Deferred: Generic" draw (a blended program writes the
                // depth) or depth-writing glass section.
                // FPS-CLOUDS-WATER: the water surface no longer keeps them late. They march the G-buffer depth
                // (the opaque scene without the water, UE SceneDepthWithoutSingleLayerWater:
                // AddFrameVolumetricClouds), and the composite, which draws after the water, depth-tests each
                // pixel's cloud front against the water's own depth (CloudComposite.shader) - UE's volumetric
                // clouds traced against the scene depth with the water composited over.
                {
                    // GPU-ASYNC-WAIT: only a draw that WRITES the depth after the composite keeps the march late -
                    // a generic record in the frustum, or a translucent section whose draw state writes depth
                    // (MeshRenderer::LateDepthWriterInView); an off-screen generic record or a glass section that
                    // writes none no longer moves 0.9 ms of clouds out of the probes' window. (The composite's
                    // depth test would settle those too, but a generic record also draws OPAQUE pixels after the
                    // march, whose surface hides the sky behind them: those keep the late march.)
                    const bool noLateMeshDepth =
                         meshRenderer == nullptr ||
                         meshRenderer->LateDepthWriterInView() == System::MeshRenderer::LateDepthWriter::None;
                    const bool depthFinal =
                         m_TargetFramebuffer->GetSpecification().Samples <= 1 && noLateMeshDepth;
                    if ( depthFinal && !m_DebugView.HidesAtmosphere() )
                    {
                        AddFrameVolumetricClouds( graph, textures, frame, CloudQueue::AsyncCompute );
                        m_FrameCloudsTraced = true;
                    }
                }
                // The pending capture's cube, measured by this view's GI (the radiance cache this frame's update
                // just wrote) or, without traced GI, by the sky's irradiance - before the composite that reads it.
                DESERT_PROFILE_PHASE( lightingPhases, "Deferred lighting: Reflections + shadow masks" );
                AddFrameReflectionCaptureUpdate( graph, textures, RadianceCacheRuns() );

                // SSR before the lighting, which composes it over the reflection environment (UE: SSR, then the
                // reflection environment pass).
                const FrameSSR ssrFrame = ssr != nullptr
                                               ? AddFrameSSR( graph, textures, *ssr, gbuffer, screenTrace, frame )
                                               : FrameSSR{};
                // The translucent front layer (UE FFrontLayerTranslucencyData): its G-buffer whenever a consumer
                // asks for it (TranslucentFrontLayerRequired: its reflections, or the traced refraction that
                // starts from it), then - Reflections.TranslucentFrontLayer under a screen-trace method - its rays
                // through the opaque reflections' method (UE Lumen front layer translucency reflections): the same
                // screen trace (HZB, last frame's scene), tracer, hit lighting and denoiser, for the glass below.
                FrameFrontLayer frontLayer =
                     TranslucentFrontLayerRequired()
                          ? AddFrameTranslucentFrontLayer( graph, textures, meshRenderer, gbuffer, screenTrace, frame,
                                                           ssr != nullptr && TranslucentFrontLayerReflections(),
                                                           frontLayerSurface ? &*frontLayerSurface : nullptr )
                          : FrameFrontLayer{};

                // The cascades and the cloud shadow map reach the composite as scene view inputs (block entries
                // with their neutral defaults), not as a second, separately resolved read list.
                // "Shadows: Ray Traced Sun" in place of the cascades (SunShadowIsRayTraced): the composite's
                // DESERT_SUN_SHADOW_SCREEN_MASK permutation reads this mask; "VSM: Project" likewise (above).
                const RDG::TextureRef sunShadowMask =
                     SunShadowIsVirtual() ? virtualShadows.SunMask
                     : SunShadowIsRayTraced()
                          ? AddFrameRayTracedSunShadow( graph, textures, gbuffer, -glm::vec3( lightDir ), frame )
                          : RDG::TextureRef{};
                // "Shadows: Distance Field Sun" / "... Light 1": the cascade arm's directional lights past their
                // last cascades, one trace per slot that casts, each into its channel of one mask (the composite's
                // DeferredCascadeShadow::DistanceField, SceneViewInputs::SunDistanceFieldShadow).
                if ( DistanceFieldShadowRuns() )
                    AddFrameDistanceFieldShadow( graph, textures, gbuffer, -glm::vec3( lightDir ), frame );
                // GPU-DRIVEN CULL validation: the GPU's visible sets beside the CPU's, after the VSM pages exist.
                if ( m_DebugView.ValidateGpuCulling )
                    AddFrameGpuCull( graph, textures, frame );
                // Shadows Stochastic: the local lights sampled, traced and denoised by MegaLights, which the
                // composite's MegaLights program reads in place of its light-grid loop.
                const System::MegaLightsLighting megaLights =
                     LocalLightsAreStochastic() ? AddFrameMegaLights( graph, textures, gbuffer, frame )
                                                : System::MegaLightsLighting{};
                // Shadows HardwareTraced: the point/spot lights' ray-traced masks, one layer per ShadowMaskSlot.
                // Shadows VirtualMaps: the same layers, from "VSM: Project Local".
                const RDG::TextureRef localShadowMasks =
                     LocalShadowsAreRayTraced() ? AddFrameRayTracedLocalShadows( graph, textures, gbuffer, frame )
                     : LocalShadowsAreVirtual() ? virtualShadows.LocalMasks
                                                : RDG::TextureRef{};
                // SSS-PROFILE: the composite splits the scattered texels' diffuse into this target when the view
                // scatters; Burley + Recombine add it back BEFORE the forward meshes (AddFrameGeneric), which may
                // stand in front of a scattered texel and must not receive its diffuse.
                const RDG::TextureRef subsurfaceDiffuse =
                     SubsurfaceRuns()
                          ? graph.CreateTexture(
                                 RDG::TextureDesc{ .Size   = { .Width  = m_TargetFramebuffer->GetFramebufferWidth(),
                                                               .Height = m_TargetFramebuffer->GetFramebufferHeight() },
                                                   .Format = ViewTargetFormats::kSubsurfaceDiffuse },
                                 "SubsurfaceDiffuse" )
                          : RDG::TextureRef{};
                DESERT_PROFILE_PHASE( lightingPhases, "Deferred lighting: Composite + forward meshes" );
                AddFrameComposite( graph, textures, gbuffer, ssrFrame.Resolved, sunShadowMask, localShadowMasks,
                                   megaLights, meshRenderer, lightDir, lightColor, frame, subsurfaceDiffuse );
                if ( subsurfaceDiffuse.IsValid() )
                    AddFrameSubsurface( graph, textures, gbuffer, subsurfaceDiffuse, frame );
                AddFrameGeneric( graph, textures, meshRenderer, sunShadowMask, localShadowMasks );

                // The opaque scene is complete: its fog (and the fog volumes the translucency below reads) BEFORE
                // the scene copy, so the refraction sees the fogged scene, and before every translucent draw,
                // which fogs itself at its own depth rather than being fogged by the opaque depth behind it (UE's
                // order). Its froxels were added while the GI gathers (above, AddFrameVolumetricFog).
                AddFrameOpaqueFog( graph, textures, frame, OpaqueFogFroxels::AddedEarlier );

                DESERT_PROFILE_PHASE( lightingPhases, "Deferred lighting: Scene copy, water + glass" );
                auto* copy = m_Systems.SceneColorCopy.get();
                // With a screen trace on, the copy IS the view's scene colour history (what next frame's traces
                // read): one copy serves this frame's refraction and next frame's SSR and screen probes.
                std::function<void()> stampHistory;
                if ( screenTrace.SceneHistory.IsValid() )
                {
                    // type
                    auto* history = m_Systems.SceneColorHistory.get();
                    stampHistory  = [history, index = frame.FrameIndex]() { history->Stamp( index ); };
                }
                // THE COPY ONLY FOR A CONSUMER (UE: the scene colour copy only for a view with a refractive
                // primitive): next frame's screen traces (the history above), this frame's water, or a translucent
                // section in the view (the glass refraction). None of them: no copy, and the water and glass
                // nodes, which have nothing to draw, add none.
                const auto* water = m_Systems.Water.get();
                const bool  copyConsumed =
                     screenTrace.SceneHistory.IsValid() || ( water != nullptr && ( water->HasDraws() || water->HasUnderwater() ) ) ||
                     ( meshRenderer != nullptr && meshRenderer->TranslucentSectionsVisible() );
                const RDG::TextureRef sceneCopy =
                     copyConsumed ? AddFrameSceneCopy( graph, textures, sceneColor(), copy,
                                                       screenTrace.SceneHistory, std::move( stampHistory ) )
                                  : RDG::TextureRef{};

                // The water after the copy (the scene without water, which its refraction reads) and before the
                // glass.
                AddFrameWater( graph, textures, sceneCopy, frontLayer );
                frontLayer.Refraction =
                     AddFrameRayTracedRefraction( graph, textures, gbuffer, frontLayer, sceneCopy, frame );
                AddFrameGlass( graph, textures, sceneCopy, meshRenderer, frontLayer );
            }
        }
        else
        {
            // FORWARD: the base pass drew the opaque scene (its translucent objects are the glass node's alone,
            // MeshRenderer's opaque buckets skip them), so the glass composites over it through the same route
            // as Deferred - the scene copy it refracts, then the glass node. No screen trace runs on this path:
            // the copy is no scene history, and there is no front layer (the glass reads "the sky alone").
            // NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast): the keys name these exact types
            auto* meshRenderer = m_Systems.Mesh.get();
            auto* copy         = m_Systems.SceneColorCopy.get();
            // NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
            // The opaque scene is complete: its fog, and the fog inputs the glass reads, before the copy.
            AddFrameOpaqueFog( graph, textures, frame, OpaqueFogFroxels::AddHere );
            // The copy only for a translucent section in the view (its one consumer on this path).
            const RDG::TextureRef sceneCopy =
                 meshRenderer != nullptr && meshRenderer->TranslucentSectionsVisible()
                      ? AddFrameSceneCopy( graph, textures, sceneColor(), copy, {}, {} )
                      : RDG::TextureRef{};
            AddFrameGlass( graph, textures, sceneCopy, meshRenderer, FrameFrontLayer{} );
        }

        // The water writes the scene depth: the clouds and the particles after it read the resolve again. The
        // opaque depth is final here: the PostOpaque particle stage simulates against it (depth collision).
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Depth resolve + after opaque" );
        const RDG::TextureRef resolvedDepth = AddFrameSceneDepthResolve( graph, textures );
        if ( !m_ViewProfile.SceneCapture )
            AddFrameParticlesPostOpaque( graph, resolvedDepth );
        // The path tracer's paths carry no participating media (PathTracer.hpp: a task of its own), so a
        // path-traced frame composites no height fog, cloud layer or particles over its accumulation; the
        // editor's passes at the extension points still draw. The clouds reach its paths through the sky
        // capture (the environment) and the cloud shadow map (the sun), so the layer's sky-occlusion volume,
        // which the capture marches through, is still written.
        // The opaque fog (and the fog inputs every translucent draw reads) was added in both paths before the
        // scene copy (AddFrameOpaqueFog; a G-buffer view adds its inputs but not its apply); the sky LUTs are the
        // graph head's. A G-buffer or wireframe view (HidesAtmosphere) composites no cloud layer. The clouds come
        // here when the deferred lighting did not trace them between the probes' fork and join
        // (m_FrameCloudsTraced): the depth they march against is final only after the forward draws (a multisampled
        // target, a late depth writer in view, the forward path).
        if ( !pathTraced && !m_DebugView.HidesAtmosphere() )
        {
            if ( !m_FrameCloudsTraced )
                AddFrameVolumetricClouds( graph, textures, frame, CloudQueue::Graphics );
        }
        else
            AddFrameCloudSkyOcclusion( graph, textures );

        // The opaque scene is complete (lit, composited, the sky/fog/cloud nodes declared): passes from outside
        // the engine that belong under every translucent layer join here.
        AddExtensionPoint( graph, textures, RDG::ExtensionPoint::AfterOpaque, {} );

        // AutoExposure's build-time step, before the first node that reads last frame's adapted luminance: the
        // temporal node (a vendor upscaler's exposure input) and the adaptation pass after it.
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Exposure + post" );
        const RDG::TextureRef exposurePrevious = PrepareFrameAutoExposure( textures );
        // The temporal method's passes over the OPAQUE scene, before the translucency composites into the scene
        // colour (ITemporalUpscaler::AddOpaquePasses; UE AddTSRMeasureFlickeringLuma). A refusal is said; the
        // temporal node then refuses itself by name if it needed the result.
        RDG::TextureRef opaqueLuma;
        // A multisampled scene target has no temporal resolve (AddFrameTemporal's refusal), so nothing to measure.
        // A reflection capture's face view ends at the lit scene (below): no temporal resolve to measure for.
        if ( !m_ViewProfile.SceneCapture && frame.Method != TemporalMethod::None &&
             m_TemporalUpscaler != nullptr && m_TargetFramebuffer &&
             m_TargetFramebuffer->GetSpecification().Samples == 1 )
        {
            const Common::ResultStr<RDG::TextureRef> measured = m_TemporalUpscaler->AddOpaquePasses(
                 graph, frame,
                 TemporalUpscalerOpaqueInputs{
                      .SceneColor =
                           textures.Import( m_TargetFramebuffer->GetColorAttachmentImage( 0 ), "SceneColor" ),
                      .Quality = &m_Quality } );
            if ( measured )
                opaqueLuma = measured.GetValue();
            else
                LOG_ERROR( "[SceneRenderer] {}: the temporal method's opaque passes are refused: {}",
                           m_ViewResources.GetName(), measured.GetError() );
        }

        // The translucency, the debug lines and the UI canvas run AFTER the deferred lighting composite so lit
        // geometry does not paint over them, and as LOAD nodes so a CLEAR never wipes the depth later overlays
        // test against (the particle top-down bug / grid-through-meshes).
        if ( pathTraced )
            AddExtensionPoint( graph, textures, RDG::ExtensionPoint::AfterTranslucency, {} );
        else
            AddFrameTranslucency( graph, textures, frame );

#if DESERT_DEV_INSTRUMENTS
        if ( m_DebugView.DeferredDebug == DeferredDebugMode::Overdraw )
        {
            AddFrameOverdraw( graph, textures );
        }
        if ( m_DebugView.VirtualGeometry == VirtualGeometryView::Clusters )
            AddFrameVirtualGeometryClusters( graph, textures );
#endif // DESERT_DEV_INSTRUMENTS

        // THE RADIANCE CACHE'S UPDATE AFTER ITS LAST READER (FPS-ASYNC-WAIT): the translucency above is the last
        // node that reads the cache (the forward meshes' and the glass's lighting, the front layer); nothing
        // below does (the resolves, the temporal upscale, the post chain, the overlays). Its async run forks
        // after that reader and overlaps the frame's tail; the next frame's readers read what it filtered.
        AddFrameRadianceCacheDeferredUpdate( graph, textures );

        // After the last node that draws the scene geometry's velocity into the scene target (the translucency),
        // before its one reader, the temporal node. The overlays and post nodes below never write velocity (their
        // fragment shaders do not write slot 1: colour write mask 0, VulkanPipeline::CreateColorBlendState).
        DESERT_PROFILE_PHASE( addPhases, "Add passes: Colour resolves + hand-off" );
        AddFrameGraphColorResolves( graph, textures );

        // WHAT THIS GRAPH HANDS OVER at its end, to a reader outside it.
        std::shared_ptr<Image2D> handed;
        std::string_view         handedName;
        RDG::Access              handedAccess = RDG::Access::SampledGraphics;
        if ( m_ViewProfile.SceneCapture )
        {
            // A REFLECTION CAPTURE'S FACE VIEW ENDS AT THE LIT HDR SCENE (UE CaptureSceneIntoScratchCubemap: the
            // capture's view family has PostProcessing, MotionBlur, LightShafts, on-screen debug and the editor's
            // primitives off). The capture resamples the scene colour, so the temporal resolve, the overlays, the
            // outline, eye adaptation, bloom, shafts, flare, tonemap and AA were a face view's work for nothing
            // (~1.8 ms of a 3.9 ms Bistro face, REFL-CAPTURE-NORM-2). The capture's Assemble samples the colour in
            // the next graph's compute.
            handed       = GetSceneColorImage();
            handedName   = "scene colour";
            handedAccess = RDG::Access::SampledCompute;
        }
        else
        {
            // THE TEMPORAL RESOLVE (TAA1-B 5c). Everything after it reads its output and the overlays draw into
            // it - never into the history, never into the pre-resolve scene colour. Overlays (debug lines, grid,
            // gizmos, UI) are UNJITTERED: their shaders read ViewFrame::ViewProjection or the camera's matrices,
            // never JitteredViewProjection (Camera.hpp WHICH MATRIX). Without a temporal method the post input is
            // the scene colour, as before.
            const OverlayTargets overlay =
                 AddFrameTemporal( graph, textures, frame, exposurePrevious, opaqueLuma );
            const std::vector<RDG::TextureRef> postInput =
                 overlay.IsValid() ? std::vector<RDG::TextureRef>{ overlay.Color } : sceneColor();
#if DESERT_DEV_INSTRUMENTS
            AddFrameVelocityView( graph, textures, postInput.empty() ? RDG::TextureRef{} : postInput.front() );
            AddFrameIndirectView( graph, textures, postInput.empty() ? RDG::TextureRef{} : postInput.front(),
                                  frame );
            AddFrameLightGridWorldView( graph, textures, postInput.empty() ? RDG::TextureRef{} : postInput.front(),
                                        frame );
            AddFrameGlobalDistanceFieldView( graph, textures, frame,
                                             postInput.empty() ? RDG::TextureRef{} : postInput.front() );
            AddFrameSurfaceCacheView( graph, textures, frame,
                                      postInput.empty() ? RDG::TextureRef{} : postInput.front() );
            AddFrameDeformationFieldView( graph, textures, frame,
                                          postInput.empty() ? RDG::TextureRef{} : postInput.front() );
#endif // DESERT_DEV_INSTRUMENTS
            AddFrameLinearCapture( graph, textures, postInput.empty() ? RDG::TextureRef{} : postInput.front(), frame );

#if DESERT_DEV_INSTRUMENTS
            // The engine's debug lines (bounding boxes), the first overlay. The scene's gameplay debug drawing
            // is not here: it draws over the final image (AddFrameDebugDraw, below).
            if ( auto* mesh = m_Systems.Mesh.get() )
                AddSystemRaster( graph, textures, mesh->DebugLinesPass(), overlay );
#endif // DESERT_DEV_INSTRUMENTS
       // The editor's authoring overlays (colliders, cubemap preview) over the engine's debug lines.
            AddExtensionPoint( graph, textures, RDG::ExtensionPoint::Overlay, overlay );

            // The outline composites over the post input and hands the tonemap its result: the tonemap reading
            // the post input directly left the composite's output unread, so no selection was ever outlined.
            const RDG::TextureRef postSource = postInput.empty() ? RDG::TextureRef{} : postInput.front();
            const RDG::TextureRef outlined   = AddFrameJumpFlood( graph, textures, postSource );
            AddFrameAutoExposure( graph, textures, postInput, exposurePrevious );
            AddFrameLocalExposure( graph, textures, postInput );
            AddFrameBloom( graph, textures, postInput );
            AddFrameLightShafts( graph, textures, postInput, values );
            AddFrameLensFlare( graph, textures, postInput, values );
            AddFrameTonemap( graph, textures, outlined.IsValid() ? outlined : postSource, frame );

            // THE GAME UI OVER THE FINAL IMAGE (UE: Slate/UMG draw over the display-referred final image, after
            // the tonemapper). The canvas holds display-encoded colours: drawn before the post chain it was
            // exposed, tonemapped and bloomed as scene light, and a buffer view (World Normal...), which skips the
            // exposure, turned the menu white. The glass's pyramid is the final image under it, the picture the
            // player sees.
            if ( const std::shared_ptr<Image2D> display = GetFinalImage() )
            {
                const RDG::TextureRef displayRef = textures.Import( display, "Display" );
#if DESERT_DEV_INSTRUMENTS
                // The gameplay debug drawing over the final image, under the game UI.
                AddFrameDebugDraw( graph, textures, displayRef, overlay );
#endif // DESERT_DEV_INSTRUMENTS
                if ( m_BackdropBlurNeeded && displayRef.IsValid() )
                    AddFrameBackdropBlur( graph, textures, { displayRef } );
                AddExtensionPoint( graph, textures, RDG::ExtensionPoint::UI, {} );
            }
            handed     = GetFinalImage();
            handedName = "final image";
        }
        // The final image is sampled after the graph (editor viewport, runtime blit), a face view's scene colour
        // by the capture that resamples it: the graph ends it there.
        if ( const auto extracted = textures.ExtractImported( handed, handedName, handedAccess ); !extracted )
        {
            LOG_ERROR( "SceneRenderer: frame graph '{}' cannot hand over its {}: {}", graph.GetName(), handedName,
                       extracted.GetError() );
        }
        else
        {
            // What the viewport / runtime blit shows (or the capture reads): without its writer this frame has no
            // picture (black).
            graph.SetFaultPolicy( textures.Import( handed, handedName ), RDG::ExternalFaultPolicy::FrameFatal );
        }

        // Its faults are logged by the graph backend and its own failures by ExecuteGraph; a FrameFault leaves
        // the final image black for this frame.
        // A FrameFault never reaches EndFrame: the next BeginFrame still sees the last committed frame as
        // previous. A frame that executed commits as previous with what its report says it lost.
        DESERT_PROFILE_PHASE_END( addPhases );
        DESERT_PROFILE_PHASE( phases, "SceneRenderer: ExecuteGraph" );
        if ( Renderer::ExecuteGraph( graph ).IsSuccess() )
        {
            m_ViewState.EndFrame( graph.GetExecuteReport() );
            // The scene's GPU scene keeps this frame's transforms: a frame no view executed is discarded by the
            // next sync (GpuSceneRegistry::BeginFrame), as the view's own history ignores it.
            if ( m_FrameGpuScene != nullptr )
                m_FrameGpuScene->CommitFrame( Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() );
        }
#if DESERT_DEV_INSTRUMENTS
        // CPU-FRAME-ARENA: what the view's graph arena holds at the end of this frame's graph, once a second. In a
        // steady scene the block count settles in the first frames (Reset folds a chain into one block).
        const auto arenaNow = std::chrono::steady_clock::now();
        if ( arenaNow - m_FrameArenaLoggedAt >= std::chrono::seconds( 1 ) )
        {
            m_FrameArenaLoggedAt                          = arenaNow;
            const Common::Memory::FrameArena::Stats arena = graph.GetArenaStats();
            LOG_INFO( "[Memory] frame arena view '{}': {} B used, {} B peak, {} B reserved in {} block(s), "
                      "{} passes",
                      m_ViewResources.GetName(), arena.UsedBytes, arena.PeakBytes, arena.ReservedBytes,
                      arena.Blocks, graph.GetPassCount() );
        }
#endif
        textures.ResetInvalidatedHistories();
    }

#if DESERT_DEV_INSTRUMENTS
    void SceneRendererImpl::WatchPrimitive( const uint32_t entity )
    {
        // The frame the request was made in, taken now: a deferred write still names it (EndScene's freshness).
        const uint64_t frame = Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
        BetweenRecordings(
             [this, entity, frame]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::WatchPrimitive" );
                 m_PrimitiveWatch = PrimitiveWatch{ entity, frame };
             } );
    }
#endif

    NO_DISCARD Common::BoolResultStr SceneRendererImpl::EndScene()
    {
        const ActiveViewScope viewScope( m_ViewResources ); // same reason as OnUpdate: phases interleave
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        // The Debug write check's window closes on every exit (opened at the head of OnUpdate on the render task).
        struct RecordingEnds
        {
            std::atomic<bool>& Flag;
            ~RecordingEnds()
            {
                Flag.store( false, std::memory_order_release );
            }
        };
        const RecordingEnds recordingEnds{ m_RecordingOnTask };

        // THE FRAME'S STATISTICS ARE PUBLISHED HERE, where the frame that counted them ends: the interface reads
        // them (the status bar, the cascade viewer) while the next frame may be recording on the render task, so
        // it reads the last finished frame's value, never the mesh renderer's state mid-frame.
        if ( const auto& mesh = m_Systems.Mesh )
        {
            const auto* meshRenderer = mesh.get();
            m_PublishedViewTriangles.store( meshRenderer->GetViewTrianglesDrawn(), std::memory_order_relaxed );
            // The cascade caches: assigned in place (no allocation once sized), a shared_ptr copy per cascade.
            const uint32_t         cascades = meshRenderer->GetCascadeCount();
            const std::scoped_lock lock( m_PublishedCascadesMutex );
            m_PublishedCascadeCaches.resize( cascades );
            for ( uint32_t c = 0; c < cascades; ++c )
                m_PublishedCascadeCaches[c] = meshRenderer->GetCascadeCacheImage( c );
        }

#if DESERT_DEV_INSTRUMENTS
        // The gameplay debugger's Rendering category: the watched entity described from the queues the passes
        // drew, BEFORE they are cleared. A watch older than the previous frame is dropped (the debugger hid).
        if ( m_PrimitiveWatch.has_value() )
        {
            const uint64_t frame = Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
            if ( frame > m_PrimitiveWatch->Frame + 1 )
            {
                m_PrimitiveWatch.reset();
                m_PrimitiveReadout.reset();
            }
            else
            {
                PrimitiveReadout readout;
                readout.Entity = m_PrimitiveWatch->Entity;
                readout.Frame  = frame;
                // The sun as this frame shadowed it: the VSM pages, else the traced mask, else the cascades.
                readout.Sun = m_FrameVsmPages.has_value() ? SunShadowReadout::Virtual
                              : SunShadowIsRayTraced()    ? SunShadowReadout::RayTraced
                              : m_FrameCascades           ? SunShadowReadout::Cascaded
                                                          : SunShadowReadout::None;
                readout.Draws      = m_Systems.Mesh->DescribePrimitive( readout.Entity );
                m_PrimitiveReadout = std::move( readout );
            }
        }
#endif
        m_Systems.Mesh->ClearQueues();
        m_Systems.Terrain->ClearQueue();
        m_Systems.Grass->ClearQueue();
        if ( m_Systems.Water )
            m_Systems.Water->ClearQueue();

        m_PointLight.PointLights.clear();
        m_SpotLight.SpotLights.clear();
        m_Decals.ClearQueue();
        m_LightFunctions.ClearQueue();
        m_PointLightShadows.clear();
        m_SpotLightShadows.clear();
        m_LocalFogVolumes.clear(); // keeps the capacity reserved by AddLocalFogVolume
        m_HeterogeneousVolumes.clear(); // keeps the capacity reserved by AddHeterogeneousVolume
        m_FrameExtensions         = nullptr;
#if DESERT_DEV_INSTRUMENTS
        if ( m_DebugDraw )
            m_DebugDraw->SetWorld( nullptr );
#endif
        m_FrameReflectionCaptures = nullptr;
        m_FrameRayTracingCache    = nullptr;
        m_Systems.Mesh->ForgetGpuScene();
        m_FrameGpuScene           = nullptr;
        m_FrameLocalShadows       = nullptr;
        m_FrameDistanceFields     = nullptr;
        m_FrameDeformationCaptured = false;
        // This graph's field refs end with it (the next AddFrameDeformationField hands the next graph's).
        if ( m_Systems.Mesh )
            m_Systems.Mesh->SetFrameDeformationField( {} );
        m_FrameSurfaceCache       = nullptr;

        return BOOLSUCCESS;
    }

    // EnsureSSRResources is LAZY on purpose: every PreviewViewport owns a SceneRenderer, so allocating its
    // full-screen targets eagerly multiplied them (and the system's own ping-pong accumulation pair) by the number
    // of live previews — for a feature a preview never enables. It runs outside any render pass, and goes through
    // WaitDeviceIdle before touching GPU resources, matching what Resize() below does. A failure is non-fatal and
    // latched, so a broken shader cannot make this retry every frame.

    bool SceneRendererImpl::SunShadowIsRayTraced() const
    {
        // Stochastic's sun follows its visibility source: ray traced with the ray query (MegaLights shades the
        // local lights), the virtual map's clipmap with vsm+screen (SunShadowIsVirtual), the cascades with screen.
        using Common::Scalability::ShadowMethod;
        return m_RenderMethods.Shadows.Effective == ShadowMethod::HardwareTraced ||
               ( m_RenderMethods.Shadows.Effective == ShadowMethod::Stochastic &&
                 m_RenderMethods.Visibility == Common::Scalability::StochasticVisibility::RayQuery );
    }

    bool SceneRendererImpl::LocalLightsAreStochastic() const
    {
        return m_RenderMethods.Shadows.Effective == Common::Scalability::ShadowMethod::Stochastic;
    }

    bool SceneRendererImpl::LocalShadowsAreRayTraced() const
    {
        return m_RenderMethods.Shadows.Effective == Common::Scalability::ShadowMethod::HardwareTraced &&
               !PathTraced( m_RenderMethods );
    }

    bool SceneRendererImpl::LocalShadowsAreVirtual() const
    {
        return LocalShadowsVirtual( m_RenderMethods );
    }

    Common::Scalability::StochasticSources SceneRendererImpl::StochasticTraceSources() const
    {
        using Common::Scalability::StochasticSources;
        using Common::Scalability::StochasticVisibility;
        const auto lights = [&]( const StochasticVisibility source )
        { return m_StochasticSourceLights[static_cast<std::size_t>( source )] > 0; };
        const StochasticSources sources{ .RayQuery    = lights( StochasticVisibility::RayQuery ),
                                         .VirtualMaps = lights( StochasticVisibility::VirtualMapsAndScreen ),
                                         .Screen      = lights( StochasticVisibility::Screen ) };
        if ( !sources.Empty() )
            return sources;
        // No casting light in the view: nothing is traced; the frame's source names the program, and a vsm+screen
        // frame drew no local page, so the screen one.
        return StochasticSources::Of( m_RenderMethods.Visibility == StochasticVisibility::VirtualMapsAndScreen
                                           ? StochasticVisibility::Screen
                                           : m_RenderMethods.Visibility );
    }

    bool SceneRendererImpl::LocalLightsReadVirtualPages() const
    {
        return m_LocalLightsVirtualPages;
    }

    bool SceneRendererImpl::LocalShadowsAreScreenMask() const
    {
        return LocalShadowsAreRayTraced() || LocalShadowsAreVirtual();
    }

    namespace
    {
        // The readers of one shadow map name outside the mesh renderer: the forward terrain, the view's particle
        // sprites, the water surface (all prepared before OnUpdate's shadow gates) and the volumetric fog. A
        // froxel has no screen position, so no screen mask can stand in for its lookup: while the fog's nodes run
        // this frame (VolumetricFogRenderer::IsActive, settled by BeginScene and the scene's fog command) its
        // scattering pass reads the sun's cascades and - outside VirtualMaps - the point/spot atlas through the
        // same Point/SpotLightShadow every surface reads (Mesh/LocalLightShadowLookup.glslh). Without its maps the
        // lights' ShadowView is -1 and the froxels light through every wall. The water is in no opaque depth the
        // screen masks were traced against either: its program reads the maps wherever it draws
        // (WaterRenderer::FrameSamples, after FinishPrepare).
        bool ShadowMapReadersOutsideMeshes( const SceneRenderSystems& systems, const std::string_view mapName )
        {
            if ( systems.VolumetricFog && systems.VolumetricFog->IsActive() )
                return true;
            if ( systems.Water && systems.Water->FrameSamples( mapName ) )
                return true;
            if ( systems.Terrain && systems.Terrain->ForwardReadsTexture( mapName ) )
                return true;
            return systems.Particle && systems.Particle->ViewEmittersSample( mapName );
        }
    } // namespace

    std::span<const System::ParticleViewEmitterCull> SceneRendererImpl::ParticleViewEmitterCulls() const
    {
        const auto& particles = m_Systems.Particle;
        if ( !particles )
            return {};
        return particles->ViewEmitterCulls();
    }

    bool SceneRendererImpl::LocalShadowMapsRead() const
    {
        const auto& meshes = m_Systems.Mesh;
        if ( meshes && meshes->LocalShadowMapReadersQueued() )
            return true;
        return ShadowMapReadersOutsideMeshes( m_Systems, kSceneViewLocalShadowAtlasName );
    }

    bool SceneRendererImpl::SunCascadesRead() const
    {
        const auto& meshes = m_Systems.Mesh;
        if ( meshes && meshes->SunCascadeReadersQueued() )
            return true;
        return ShadowMapReadersOutsideMeshes( m_Systems, kSceneViewShadowCascadesName );
    }

    void SceneRendererImpl::SelectLocalShadowHistories( const ViewFrame& frame )
    {
        m_LocalShadowMapLights.clear();
        const uint32_t height  = frame.Split.Render.Height;
        const uint64_t history = System::ScreenSpaceDenoiser::HistoryBytes( frame.Split.Render.Width, height );
        // The parked ones too: they stay on the device until the frames in flight that read them complete.
        const uint64_t held =
             static_cast<uint64_t>( m_LocalShadowDenoisers.size() + m_RetiredLocalShadowDenoisers.Size() ) * history;
        if ( !LocalShadowsAreRayTraced() || history == 0 )
        {
            m_LocalShadowHistoryBudget.Declare( 0, 0, held );
            return;
        }

        // The lights AddFrameRayTracedLocalShadows would denoise: in view, casting, with a penumbra and an identity.
        // The others are traced with one hard ray and keep no history.
        struct Candidate
        {
            uint32_t SourceId = 0;
            float    Rank     = 0.0f;
            float    Distance = 0.0f;
        };
        const Core::Frustum view( frame.Projection, frame.View );
        const glm::vec3     eye( frame.InvView[3] );
        const float         focal      = std::abs( frame.Projection[1][1] );
        const float         tanHalfFov = focal > 0.0f ? 1.0f / focal : 0.0f;
        // A light that owns a history keeps it until another is a quarter larger on screen: a history handed over
        // restarts its accumulation, and two lamps of one size would trade it every frame.
        constexpr float                           kOwnerBias = 1.25f;
        std::vector<Candidate>                    candidates;
        std::unordered_map<uint32_t, std::size_t> byId; // an entity's point and spot share one history
        const auto consider = [&]( const LocalLightShadowSettings& shadow, const glm::vec3& position,
                                   const float range, const float sourceRadius, const float sourceLength )
        {
            if ( !shadow.CastShadows || shadow.SourceId == 0 || range <= 0.0f ||
                 ( sourceRadius <= 0.0f && sourceLength <= 0.0f ) || !view.IntersectsSphere( position, range ) )
                return;
            const float bias = m_LocalShadowDenoisers.contains( shadow.SourceId ) ? kOwnerBias : 1.0f;
            const float radius =
                 SphereScreenRadiusPx( position, range, eye, tanHalfFov, static_cast<float>( height ) );
            const Candidate made{ shadow.SourceId, bias * radius, glm::length( position - eye ) };
            const auto [it, added] = byId.try_emplace( shadow.SourceId, candidates.size() );
            if ( added )
                candidates.push_back( made );
            else if ( made.Rank > candidates[it->second].Rank )
                candidates[it->second] = made;
        };
        for ( std::size_t i = 0; i < m_PointLight.PointLights.size() && i < m_PointLightShadows.size(); ++i )
        {
            const auto& point = m_PointLight.PointLights[i];
            consider( m_PointLightShadows[i], point.Position, point.Radius, point.SourceRadius, point.SourceLength );
        }
        for ( std::size_t i = 0; i < m_SpotLight.SpotLights.size() && i < m_SpotLightShadows.size(); ++i )
        {
            const auto& spot = m_SpotLight.SpotLights[i];
            consider( m_SpotLightShadows[i], spot.Position, spot.Range, spot.SourceRadius, spot.SourceLength );
        }

        m_LocalShadowHistoryBudget.Declare( 0, candidates.size() * history, held );
        const uint64_t granted = m_LocalShadowHistoryBudget.Grant() / history;
        if ( granted >= candidates.size() )
            return;
        std::sort( candidates.begin(), candidates.end(),
                   []( const Candidate& a, const Candidate& b )
                   {
                       if ( a.Rank != b.Rank )
                           return a.Rank > b.Rank;
                       return a.Distance != b.Distance ? a.Distance < b.Distance : a.SourceId < b.SourceId;
                   } );
        for ( std::size_t i = static_cast<std::size_t>( granted ); i < candidates.size(); ++i )
            m_LocalShadowMapLights.insert( candidates[i].SourceId );
    }

    void SceneRendererImpl::AssignLocalShadowMaskSlots( const Core::Frustum& view )
    {
        // ShadowFlags' kLightShadowInView is UpdateLocalShadows' answer "this light casts in this view" (CastShadows, and the view
        // draws shadows), whether or not a map was drawn for it.
        m_LocalShadowMaskLights.clear();
        m_StochasticLightMethods.clear();
        m_StochasticSourceLights = {};
        // Under Stochastic every casting light's own source (its Shadow Method, ResolveLightVisibility) goes into
        // its payload (ShadowVisibility, MegaLights' trace); a light whose source is vsm+screen gets a slot = its
        // index in the virtual map's local lights (Common/MegaLights.glslh MegaLightsLightShadowMaskSlot).
        using Common::Scalability::LightShadowMethod;
        using Common::Scalability::StochasticVisibility;
        const bool screenMask = LocalShadowsAreScreenMask();
        const bool stochastic = m_RenderMethods.Shadows.Effective == Common::Scalability::ShadowMethod::Stochastic &&
                                !PathTraced( m_RenderMethods );
        const auto source     = [&]( const LocalLightShadowSettings& shadow )
        {
            const StochasticVisibility effective = ResolveLightVisibility( shadow.ShadowMethod, m_RenderMethods );
            ++m_StochasticSourceLights[static_cast<std::size_t>( effective )];
            if ( shadow.ShadowMethod == LightShadowMethod::Auto )
                return effective;
            m_StochasticLightMethods.push_back(
                 { .SourceId = shadow.SourceId, .Requested = shadow.ShadowMethod, .Effective = effective } );
            const bool clamped =
                 ( shadow.ShadowMethod == LightShadowMethod::RayQuery && effective != StochasticVisibility::RayQuery ) ||
                 ( shadow.ShadowMethod == LightShadowMethod::VirtualMaps &&
                   effective != StochasticVisibility::VirtualMapsAndScreen );
            const uint64_t key = ( static_cast<uint64_t>( shadow.SourceId ) << 8u ) |
                                 static_cast<uint64_t>( shadow.ShadowMethod );
            if ( clamped && m_ReportedLightMethodClamps.insert( key ).second )
                LOG_WARN( "[SceneRenderer] {}: light {} asks Shadow Method {}, which this device/frame does not run; "
                          "its samples test {}",
                          m_ViewResources.GetName(), shadow.SourceId,
                          Common::Scalability::kLightShadowMethodNames[static_cast<std::size_t>( shadow.ShadowMethod )],
                          Common::Scalability::kStochasticVisibilityNames[static_cast<std::size_t>( effective )] );
            return effective;
        };
        // THE VIEW CULL FOUR LIGHTS AT A TIME (UE's light grid over SoA positions and radii): lights @p first ..
        // first + 3 of @p lights gathered into one SphereQuad, bit i = view.IntersectsSphere for light first + i
        // (Frustum::IntersectsSphere4 is that test bit for bit); bits past the list are clear. The walks below
        // ask it at every i % 4 == 0: the test reads only a light's position and range, which the walk does not
        // write, so the verdicts are the ones the per-light call made.
        const auto inView4 = [&view]( const auto& lights, const std::size_t first, const auto& rangeOf )
        {
            Common::Math::SphereQuad quad;
            uint32_t                 live = 0u;
            for ( std::size_t lane = 0; lane < 4u && first + lane < lights.size(); ++lane )
            {
                const auto& light = lights[first + lane];
                quad.Set( lane, light.Position.x, light.Position.y, light.Position.z, rangeOf( light ) );
                live |= 1u << lane;
            }
            return view.IntersectsSphere4( quad ) & live;
        };
        const auto pointRange = []( const auto& light ) { return light.Radius; };
        const auto spotRange  = []( const auto& light ) { return light.Range; };
        int32_t    slot       = 0;
        uint32_t   pointsIn   = 0u;
        for ( std::size_t i = 0; i < m_PointLight.PointLights.size(); ++i )
        {
            if ( ( i & 3u ) == 0u )
                pointsIn = inView4( m_PointLight.PointLights, i, pointRange );
            auto& point          = m_PointLight.PointLights[i];
            point.ShadowMaskSlot   = -1;
            point.ShadowVisibility = static_cast<int32_t>( m_RenderMethods.Visibility );
            // Per-light view cull (UE: a light whose bounds miss the view frustum renders no shadow): no pixel of
            // the view is inside its attenuation sphere, so no slot, no trace, no pack.
            if ( ( point.ShadowFlags & ShaderProtocols::kLightShadowInView ) == 0 || ( ( pointsIn >> ( i & 3u ) ) & 1u ) == 0u )
                continue;
            bool slotted = screenMask;
            if ( stochastic )
            {
                const StochasticVisibility effective =
                     source( i < m_PointLightShadows.size() ? m_PointLightShadows[i] : LocalLightShadowSettings{} );
                point.ShadowVisibility = static_cast<int32_t>( effective );
                slotted                = effective == StochasticVisibility::VirtualMapsAndScreen;
            }
            const uint32_t sourceId = i < m_PointLightShadows.size() ? m_PointLightShadows[i].SourceId : 0u;
            // A light without a denoiser history reads its map; one the atlas had no room for either is traced hard,
            // one ray from its centre, which needs no history - it never goes unshadowed.
            const bool mapLight = m_LocalShadowMapLights.contains( sourceId );
            if ( !slotted || ( mapLight && point.ShadowView >= 0 ) )
                continue;
            point.ShadowMaskSlot = slot++;
            m_LocalShadowMaskLights.push_back( System::RayTracedLocalShadowLight{
                 .Position          = point.Position,
                 .AttenuationRadius = point.Radius,
                 .SourceRadius      = mapLight ? 0.0f : point.SourceRadius,
                 // Mesh/LightSources.glslh LightSourceHalfAxis: a point light's tube along cross(AxisX, AxisY).
                 .SourceHalfAxis = glm::cross( point.AxisX, point.AxisY ) *
                                   ( mapLight ? 0.0f : 0.5f * point.SourceLength ),
                 .SourceId       = sourceId } );
        }
        uint32_t spotsIn = 0u;
        for ( std::size_t i = 0; i < m_SpotLight.SpotLights.size(); ++i )
        {
            if ( ( i & 3u ) == 0u )
                spotsIn = inView4( m_SpotLight.SpotLights, i, spotRange );
            auto& spot          = m_SpotLight.SpotLights[i];
            spot.ShadowMaskSlot   = -1;
            spot.ShadowVisibility = static_cast<int32_t>( m_RenderMethods.Visibility );
            if ( ( spot.ShadowFlags & ShaderProtocols::kLightShadowInView ) == 0 || ( ( spotsIn >> ( i & 3u ) ) & 1u ) == 0u )
                continue;
            bool slotted = screenMask;
            if ( stochastic )
            {
                const StochasticVisibility effective =
                     source( i < m_SpotLightShadows.size() ? m_SpotLightShadows[i] : LocalLightShadowSettings{} );
                spot.ShadowVisibility = static_cast<int32_t>( effective );
                slotted               = effective == StochasticVisibility::VirtualMapsAndScreen;
            }
            const uint32_t sourceId = i < m_SpotLightShadows.size() ? m_SpotLightShadows[i].SourceId : 0u;
            // A light without a denoiser history reads its map; one the atlas had no room for either is traced hard,
            // one ray from its centre, which needs no history - it never goes unshadowed.
            const bool mapLight = m_LocalShadowMapLights.contains( sourceId );
            if ( !slotted || ( mapLight && spot.ShadowView >= 0 ) )
                continue;
            spot.ShadowMaskSlot = slot++;
            m_LocalShadowMaskLights.push_back( System::RayTracedLocalShadowLight{
                 .Position          = spot.Position,
                 .AttenuationRadius = spot.Range,
                 .SourceRadius      = mapLight ? 0.0f : spot.SourceRadius,
                 // Mesh/LightSources.glslh LightSourceHalfAxis: a spot's tube along its cone axis.
                 .SourceHalfAxis = spot.Direction * ( mapLight ? 0.0f : 0.5f * spot.SourceLength ),
                 .SpotDirection  = spot.Direction,
                 .CosOuter       = spot.CosOuter,
                 .SourceId       = sourceId } );
        }
        // The frame's one answer to "the local lights have virtual pages" (RenderMethods' rule over this view's
        // lights): every page reader of the frame - the page passes, MegaLights, the surface cache's cards - reads
        // it.
        constexpr std::size_t kVirtualMapsSource =
             static_cast<std::size_t>( StochasticVisibility::VirtualMapsAndScreen );
        m_LocalLightsVirtualPages =
             LocalLightsVirtualPages( m_RenderMethods, m_StochasticSourceLights[kVirtualMapsSource] );
    }

    bool SceneRendererImpl::EnsureMegaLightsResources()
    {
        if ( m_MegaLightsReady )
            return true;
        if ( m_MegaLightsFailed )
            return false;
        if ( const Common::BoolResultStr initialized = m_MegaLights.Initialize(); !initialized )
        {
            LOG_ERROR( "[SceneRenderer] {}: MegaLights could not be created; Shadows Stochastic resolves to "
                       "CascadedMaps: {}",
                       m_ViewResources.GetName(), initialized.GetError() );
            m_MegaLightsFailed = true;
            return false;
        }
        m_MegaLightsReady = true;
        return true;
    }

    bool SceneRendererImpl::EnsureSSGIResources()
    {
        if ( m_SSGIReady )
            return true;
        if ( m_SSGIFailed )
            return false;
        static constexpr std::array<Common::Scalability::GIMethod, 1> kSSGIMethods{
             Common::Scalability::GIMethod::ScreenSpace };
        // The trace walks the view's HZB and returns its scene colour history: without them there is no method.
        if ( !EnsureScreenTraceResources() )
        {
            RefuseProgramMethods( kSSGIMethods, "HZB",
                                  "the screen trace's HZB or scene colour history did not build" );
            m_SSGIFailed = true;
            return false;
        }
        if ( const Common::BoolResultStr initialized = m_SSGI.Initialize(); !initialized )
        {
            RefuseProgramMethods( kSSGIMethods, "SSGI", initialized.GetError() );
            m_SSGIFailed = true;
            return false;
        }
        m_SSGIReady = true;
        return true;
    }

    System::MegaLightsLighting SceneRendererImpl::AddFrameMegaLights( RDG::Builder& graph, FrameTextures& textures,
                                                                      const std::vector<RDG::TextureRef>& gbuffer,
                                                                      const ViewFrame&                    frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Shadows );
        using Common::Scalability::StochasticVisibility;
        if ( !EnsureMegaLightsResources() )
            return {}; // said once by EnsureMegaLightsResources
        const auto pointCount = static_cast<uint32_t>( GetPointLights().PointLights.size() );
        const auto spotCount  = static_cast<uint32_t>( GetSpotLights().SpotLights.size() );
        // The emissive triangles of the materials with Emissive Lights Scene on: lights after the points and spots
        // (AddFrameSceneEmissiveLights). A list that cannot be built this frame is said once per cause and the
        // frame samples the local lights alone over an empty list (the bindings need one).
        RayTracing::EmissiveLightsFrame emissive;
        if ( const Common::ResultStr<RayTracing::EmissiveLightsFrame> built = AddFrameSceneEmissiveLights( graph );
             built )
        {
            emissive = built.GetValue();
            m_ReportedSceneEmissive.clear();
        }
        else
        {
            if ( m_ReportedSceneEmissive != built.GetError() )
            {
                m_ReportedSceneEmissive = built.GetError();
                LOG_ERROR( "[SceneRenderer] {}: no emissive lights in MegaLights this frame: {}",
                           m_ViewResources.GetName(), m_ReportedSceneEmissive );
            }
            const Common::BoolResultStr                              ready = m_SceneEmissiveLights->Initialize();
            const Common::ResultStr<RayTracing::EmissiveLightsFrame> empty =
                 ready ? m_SceneEmissiveLights->AddPasses( graph, RayTracing::EmissiveTriangleList{} )
                       : Common::MakeError<RayTracing::EmissiveLightsFrame>( ready.GetError() );
            if ( !empty )
            {
                LOG_ERROR( "[SceneRenderer] {}: {}; the local lights are unlit this frame", m_ViewResources.GetName(),
                           empty.GetError() );
                return {};
            }
            emissive = empty.GetValue();
        }
        const uint32_t emissiveTriangles = emissive.Static.TriangleCount + emissive.Dynamic.TriangleCount;
        if ( pointCount + spotCount == 0 && emissiveTriangles == 0 )
            return {}; // no local light and no emissive light: nothing to sample, the composite adds none
        if ( gbuffer.size() < 4 )
        {
            LOG_ERROR( "[SceneRenderer] {}: MegaLights needs the 4 G-buffer colours, the graph has {}; the local "
                       "lights are unlit this frame",
                       m_ViewResources.GetName(), gbuffer.size() );
            return {};
        }
        // The frame's visibility source (LowerShadowsForFrame): the ray query only with this frame's TLAS built;
        // without rays the closest HZB (the screen traces' when they built one this frame) and, vsm+screen, the
        // virtual map AddFrameVirtualShadows drew this frame.
        // Per light its own source (payload ShadowVisibility): the program holds every source present
        // (StochasticTraceSources), the HZB (the frame's one, AddFrameHZB: the screen traces' and the volume's)
        // whenever one of them traces the screen (a ray-query frame with a Screen or VirtualMaps lamp too).
        const Common::Scalability::StochasticSources sources = StochasticTraceSources();
        const RDG::TextureRef hzb = sources.ScreenTrace() ? AddFrameHZB( graph, textures ) : RDG::TextureRef{};
        const RayTracing::RayTracingSceneFrame& scene = m_RayTracingScene.GetFrame();
        const FrameGraphRefs                    refs  = textures.GraphRefs();
        const System::MegaLightsInputs               inputs{
                           .Depth       = textures.Depth( m_GBuffer, "GBuffer" ),
                           .GBufferA    = gbuffer[0],
                           .GBufferB    = gbuffer[1],
                           .ShadingWord = gbuffer[2],
                           .Velocity    = textures.Transients.Velocity,
                           .Black       = refs.System.Black,
                           .Sources     = sources,
                           .Tlas        = sources.RayQuery ? scene.Tlas : RDG::BufferRef{},
                           .Metadata = sources.RayQuery ? scene.Metadata : RayTracing::RayTracingMetadataFrame{},
                           .Hzb      = hzb,
                           .Vsm      = textures.Transients.Vsm,
                           .Lights   = refs.Transients.Lights,
                           .PointLights = pointCount,
                           .SpotLights  = spotCount,
                           .PointSources = m_PointLightShadows,
                           .SpotSources  = m_SpotLightShadows,
                           .Width       = frame.Split.Render.Width,
                           .Height      = frame.Split.Render.Height,
             // The G-buffer depth is the opaque scene: the march has
             // something to hit (as the composite's contact shadows).
                           .ContactShadowView =
                  SceneResources::ContactShadowViewVector( GetContactShadowSettings( frame, true ) ),
                           .Emissive = emissive };
        const Common::ResultStr<System::MegaLightsLighting> lighting =
             m_MegaLights.AddPasses( graph, inputs, m_MegaLightsQuality, frame );
        if ( !lighting )
        {
            LOG_ERROR( "[SceneRenderer] {}: {}; the local lights are unlit this frame", m_ViewResources.GetName(),
                       lighting.GetError() );
            return {};
        }
        return lighting.GetValue();
    }

    void SceneRendererImpl::AddFrameMegaLightsVolume( RDG::Builder& graph, FrameTextures& textures,
                                                      const ViewFrame&              frame,
                                                      const LightGridParamsPayload& lightGrid,
                                                      const RDG::TextureRef         hzbDepth )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Shadows );
        const FrameGraphRefs refs            = textures.GraphRefs();
        const auto           pointCount      = static_cast<uint32_t>( GetPointLights().PointLights.size() );
        const auto           spotCount       = static_cast<uint32_t>( GetSpotLights().SpotLights.size() );
        // Off unless lit below: the OFF block OnUpdate set after the light grid stays.
        // A path-traced frame's lit image is the accumulation: no forward or glass cell lights over it.
        if ( !LocalLightsAreStochastic() || pointCount + spotCount == 0 || PathTraced( m_RenderMethods ) )
            return; // the forward cells loop their light grid; the glass adds no local light
        // The froxels' visibility is the frame's StochasticVisibility (LowerShadowsForFrame): the TLAS only when
        // this frame built it; under vsm+screen and screen the closest HZB (the frame's one, AddFrameHZB - of the
        // forward prepass's depth on the forward path) and, vsm+screen, the local lights' virtual pages
        // (AddFrameVirtualShadows drew them before this call).
        // Each froxel sample tests its light's own source (payload ShadowVisibility); the program holds them all.
        const Common::Scalability::StochasticSources  sources = StochasticTraceSources();
        const bool                                    rays    = sources.RayQuery;
        // The forward path has no G-buffer depth to fall back on: without its prepass depth no HZB (AddPasses
        // refuses the frame, logged below).
        const bool            forward = m_RenderPath != Core::RenderPath::Deferred || !m_GBuffer;
        const RDG::TextureRef hzb     = !sources.ScreenTrace() || ( forward && !hzbDepth.IsValid() )
                                             ? RDG::TextureRef{}
                                             : AddFrameHZB( graph, textures, hzbDepth );
        const RayTracing::RayTracingSceneFrame&       scene   = m_RayTracingScene.GetFrame();
        const System::MegaLightsVolumeInputs          inputs{ .Sources     = sources,
                                                              .Tlas        = rays ? scene.Tlas : RDG::BufferRef{},
                                                              .Metadata    = rays ? scene.Metadata
                                                                                  : RayTracing::RayTracingMetadataFrame{},
                                                              .Hzb         = hzb,
                                                              .Vsm         = textures.Transients.Vsm,
                                                              .Lights      = textures.Transients.Lights,
                                                              .Black3D     = refs.System.Black3D,
                                                              .PointLights = pointCount,
                                                              .SpotLights  = spotCount,
                                                              .Width       = frame.Split.Render.Width,
                                                              .Height      = frame.Split.Render.Height,
                                                              .Near        = lightGrid.ZParams.x,
                                                              .Far         = lightGrid.ZParams.z };
        const Common::ResultStr<MegaLightsVolumeRefs> volume =
             m_MegaLightsVolume.AddPasses( graph, inputs, m_MegaLightsVolumeQuality, frame );
        if ( !volume )
        {
            LOG_ERROR(
                 "[SceneRenderer] {}: {}; the forward and translucent surfaces get no local light this frame",
                 m_ViewResources.GetName(), volume.GetError() );
            return;
        }
        textures.Transients.MegaLightsVolume = volume.GetValue();
    }

    bool SceneRendererImpl::SunShadowIsVirtual() const
    {
        return m_RenderMethods.Shadows.Effective == Common::Scalability::ShadowMethod::VirtualMaps ||
               ( m_RenderMethods.Shadows.Effective == Common::Scalability::ShadowMethod::Stochastic &&
                 m_RenderMethods.Visibility == Common::Scalability::StochasticVisibility::VirtualMapsAndScreen );
    }

    bool SceneRendererImpl::SunShadowIsScreenMask() const
    {
        return SunShadowIsRayTraced() || SunShadowIsVirtual();
    }

    bool SceneRendererImpl::DistanceFieldShadowRuns() const
    {
        if ( !m_RenderMethods.DistanceFieldShadows || m_RenderPath != Core::RenderPath::Deferred || !m_GBuffer ||
             SunShadowIsScreenMask() )
            return false;
        const auto* const meshRenderer = m_Systems.Mesh.get();
        if ( meshRenderer == nullptr )
            return false;
        for ( const SceneResources::DirectionalShadowView& view : meshRenderer->DirectionalShadows() )
            if ( view.CastShadows )
                return true;
        return false;
    }

    bool SceneRendererImpl::SunDistanceFieldShadowBudget() const
    {
        return m_RenderMethods.DistanceFieldShadows && m_RenderPath == Core::RenderPath::Deferred &&
               !SunShadowIsScreenMask() && !m_DistanceFieldShadowFailed;
    }

    bool SceneRendererImpl::EnsureDistanceFieldShadowResources()
    {
        if ( m_DistanceFieldShadowReady )
            return true;
        if ( m_DistanceFieldShadowFailed )
            return false;
        if ( const Common::BoolResultStr initialized = m_DistanceFieldShadow.Initialize(); !initialized )
        {
            LOG_ERROR( "[SceneRenderer] {}: Shadows: Distance Field Sun could not be created; the sun keeps its "
                       "cascades alone: {}",
                       m_ViewResources.GetName(), initialized.GetError() );
            m_DistanceFieldShadowFailed = true;
            return false;
        }
        m_DistanceFieldShadowReady = true;
        return true;
    }

    void SceneRendererImpl::AddFrameDistanceFieldShadow( RDG::Builder& graph, FrameTextures& textures,
                                                         const std::vector<RDG::TextureRef>& gbuffer,
                                                         const glm::vec3& directionToSun, const ViewFrame& frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Shadows );
        if ( !EnsureDistanceFieldShadowResources() )
            return;
        const auto* const meshRenderer = m_Systems.Mesh.get();
        if ( meshRenderer == nullptr )
            return;
        const SceneResources::DirectionalShadowViews views = meshRenderer->DirectionalShadows();
        FrameTransients&                             t     = textures.Transients;
        System::DistanceFieldShadowInputs            in;
        in.Depth                     = textures.Depth( m_GBuffer, "GBuffer" );
        in.Normal                    = gbuffer[1];
        in.Fields                    = t.MeshDistanceFields;
        in.Clipmaps                  = t.GlobalDistanceField;
        in.Levels                    = t.GlobalDistanceFieldLevels;
        in.InvJitteredViewProjection = frame.InvJitteredViewProjection;
        in.CameraPosition            = frame.CameraPosition;
        in.Width                     = frame.Split.Render.Width;
        in.Height                    = frame.Split.Render.Height;
        // Slot 1 travels along GetFrameLight1's direction (the composite's Light1Direction: L1 = -it).
        const std::array<glm::vec3, SceneResources::kMaxShadowedDirectionalLights> towardLight{
             directionToSun, -glm::vec3( GetFrameLight1().Direction ) };
        RDG::TextureRef mask;
        uint32_t        written = 0;
        for ( uint32_t light = 0; light < SceneResources::kMaxShadowedDirectionalLights; ++light )
        {
            // A slot casting nothing is lit past its cascades (DistanceFieldShadowHandOver = 0): no pass.
            const SceneResources::DirectionalShadowView& view = views[light];
            if ( !view.CastShadows )
                continue;
            in.DirectionToLight = towardLight[light];
            in.SourceTanHalf    = view.SourceTanHalf;
            in.LastCascade      = nullptr;
            if ( view.CascadeVP != nullptr && view.Count > 0 )
                in.LastCascade = &view.CascadeVP[view.Count - 1];
            const Common::ResultStr<RDG::TextureRef> traced =
                 m_DistanceFieldShadow.AddPasses( graph, in, light, mask );
            if ( !traced )
            {
                LOG_ERROR( "[SceneRenderer] {}: {}; that light keeps its cascades alone this frame",
                           m_ViewResources.GetName(), traced.GetError() );
                continue;
            }
            mask = traced.GetValue();
            written |= 1u << light;
        }
        t.SunDistanceFieldShadow    = mask;
        t.DistanceFieldShadowLights = written;
    }

    bool SceneRendererImpl::EnsureVirtualShadowResources()
    {
        if ( m_VirtualShadowReady )
            return true;
        if ( m_VirtualShadowFailed )
            return false;
        if ( const Common::BoolResultStr initialized = m_VirtualShadowMap.Initialize(); !initialized )
        {
            LOG_ERROR(
                 "[SceneRenderer] {}: Shadows: Virtual Shadow Map could not be created; the sun casts no shadow "
                 "while the method resolves to VirtualMaps: {}",
                 m_ViewResources.GetName(), initialized.GetError() );
            m_VirtualShadowFailed = true;
            return false;
        }
        m_VirtualShadowReady = true;
        return true;
    }

    SceneRendererImpl::FrameVirtualShadows SceneRendererImpl::AddFrameVirtualShadows(
         RDG::Builder& graph, FrameTextures& textures, const RDG::TextureRef viewDepth,
         const std::vector<RDG::TextureRef>& gbuffer, const glm::vec3& directionToSun, const ViewFrame& frame,
         const std::span<const RDG::TextureRef> receiverDepths )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Shadows );
        if ( !EnsureVirtualShadowResources() )
            return {};
        const bool                               deferred = gbuffer.size() > 1;
        const System::VirtualShadowMapViewInputs view{ .Depth   = viewDepth,
                                                       .Normal  = deferred ? gbuffer[1] : RDG::TextureRef{},
                                                       .NoDepth = textures.GraphRefs().System.Black,
                                                       .InvJitteredViewProjection =
                                                            frame.InvJitteredViewProjection,
                                                       .Projection     = frame.Projection,
                                                       .CameraPosition = frame.CameraPosition,
                                                       .Width          = frame.Split.Render.Width,
                                                       .Height         = frame.Split.Render.Height,
                                                       .FrameIndex     = frame.FrameIndex,
                                                       .NoiseIndex     = SceneResources::ViewNoiseFrame( frame ) };
        // The sun only when the scene has a directional light (a night scene's map holds its lamps alone), and only
        // from a G-buffer: the forward path's sun reads its cascades.
        // `composite`: the deferred composite reads this frame's masks; a forward view has no G-buffer, its depth
        // prepass (AddFrameForwardDepthPrepass) marks the local lights' pages only.
        const bool composite = deferred && m_RenderPath == Core::RenderPath::Deferred;
        const bool                        hasSun = composite && !m_DirectionLights.DirectionLights.empty();
        const System::VirtualShadowMapSun sun{ .DirectionToSun     = directionToSun,
                                               .SourceAngleDegrees = m_SunSourceAngleDegrees };
        // The point/spot lights given a mask slot (AssignLocalShadowMaskSlots: they cast, and their sphere meets
        // the view), slot = layer.
        std::vector<System::VirtualShadowMapLocalLight> locals;
        if ( LocalLightsReadVirtualPages() )
        {
            locals.reserve( m_LocalShadowMaskLights.size() );
            for ( size_t slot = 0; slot < m_LocalShadowMaskLights.size(); ++slot )
            {
                const System::RayTracedLocalShadowLight& light = m_LocalShadowMaskLights[slot];
                const bool spot = light.CosOuter != System::kRayTracedLocalShadowNoCone;
                locals.push_back( { .SourceId      = light.SourceId,
                                    .Position      = light.Position,
                                    .Radius        = light.AttenuationRadius,
                                    .SpotDirection = light.SpotDirection,
                                    .CosOuter      = spot ? light.CosOuter : System::kVsmLocalPointCone,
                                    .SourceRadius  = light.SourceRadius,
                                    .MaskSlot      = static_cast<uint32_t>( slot ) } );
            }
        }
        // Under VirtualMaps every local-shadow reader is a VSM program (the forward cells, the terrain and the glass
        // take the frame's LocalShadowsAreVirtual, as the generic prepass checked): the map's refs exist even when
        // no light casts this frame (the page passes run over none; the view slots are a high-water mark, so the
        // cached pages stay).
        if ( !hasSun && !LocalLightsReadVirtualPages() )
            return {};
        auto* const meshes = m_Systems.Mesh.get();
        // The casters that changed since the last frame drop their cached pages (UE VSM cache invalidation).
        System::VirtualShadowInvalidation& invalidation = m_VsmInvalidation;
        meshes->CollectVirtualShadowInvalidation( invalidation );
        const Common::ResultStr<System::VirtualShadowMapFrame> pages = m_VirtualShadowMap.AddPagePasses(
             graph, view, hasSun ? &sun : nullptr, locals, receiverDepths, m_VirtualShadowQuality,
             invalidation.Boxes, invalidation.MovableBoxes, invalidation.StaticCastersChanged );
        if ( !pages )
        {
            LOG_ERROR( "[SceneRenderer] {}: {}; the virtual shadow map casts no shadow this frame",
                       m_ViewResources.GetName(), pages.GetError() );
            return {};
        }
        m_FrameVsmPages = pages.GetValue();
        // The levels' cluster cuts, before the raster that draws them (and leaves their VG primitives off the
        // walk).
        AddFrameVirtualGeometryShadowPages( graph, pages.GetValue() );
        // "VSM: Raster": every caster into the dirty pages (the sun's levels, then the local lights' mips), before
        // the projections read the pool. A refusal is a missing caster program or pipeline, which no later frame
        // repairs: said once, and the method stays dark.
        if ( const Common::BoolResultStr raster =
                  meshes->AddVirtualShadowRasterPasses( graph, pages.GetValue(), m_VirtualShadowMap );
             !raster.IsSuccess() )
        {
            LOG_ERROR( "[SceneRenderer] {}: Shadows: Virtual Shadow Map casters cannot be drawn; nothing casts a "
                       "shadow while the method resolves to VirtualMaps: {}",
                       m_ViewResources.GetName(), raster.GetError() );
            m_VirtualShadowFailed = true;
            m_VirtualShadowReady  = false;
            return {};
        }
        // The map for its readers (DESERT_LOCAL_SHADOW_VSM: the forward and translucent cells, the composite's
        // transmission, the surface cache's cards), bound by name through SceneViewInputs::Vsm.
        textures.Transients.Vsm = VirtualShadowMapReadRefs{ .FrameData    = pages.GetValue().FrameData,
                                                             .PageTable    = pages.GetValue().PageTable,
                                                             .PhysicalPool = pages.GetValue().PhysicalPool,
                                                             .LocalLights  = pages.GetValue().LocalLights };
        FrameVirtualShadows result;
        if ( hasSun )
        {
            const Common::ResultStr<RDG::TextureRef> mask =
                 m_VirtualShadowMap.AddProjection( graph, pages.GetValue(), view );
            if ( !mask )
            {
                LOG_ERROR( "[SceneRenderer] {}: {}; the sun casts no shadow this frame", m_ViewResources.GetName(),
                           mask.GetError() );
            }
            else
                result.SunMask = mask.GetValue();
        }
        // The local masks are the deferred composite's and the generic opaque cells' (screen pixels of the
        // G-buffer); the forward path's cells read the map itself. Under Stochastic MegaLights reads the pages.
        if ( composite && !locals.empty() && LocalShadowsAreVirtual() )
        {
            const RDG::TextureRef masks = System::RayTracedLocalShadowRenderer::CreateMasks(
                 graph, view.Width, view.Height, static_cast<uint32_t>( locals.size() ) );
            if ( const Common::BoolResultStr projected =
                      m_VirtualShadowMap.AddLocalProjection( graph, pages.GetValue(), view, masks );
                 !projected.IsSuccess() )
            {
                LOG_ERROR( "[SceneRenderer] {}: {}; the local lights cast no virtual shadow this frame",
                           m_ViewResources.GetName(), projected.GetError() );
            }
            else
                result.LocalMasks = masks;
        }
        return result;
    }

    bool SceneRendererImpl::EnsureRayTracedShadowResources()
    {
        if ( m_RayTracedShadowReady )
            return true;
        if ( m_RayTracedShadowFailed )
            return false;
        Common::BoolResultStr initialized = m_RayTracedSunShadow.Initialize();
        if ( initialized )
            initialized = m_SunShadowDenoiser.Initialize();
        if ( initialized )
            initialized = m_RayTracedLocalShadow.Initialize();
        if ( !initialized )
        {
            LOG_ERROR( "[SceneRenderer] {}: Shadows: Ray Traced Sun could not be created; the sun casts no shadow "
                       "while the method resolves to HardwareTraced: {}",
                       m_ViewResources.GetName(), initialized.GetError() );
            m_RayTracedShadowFailed = true;
            return false;
        }
        m_RayTracedShadowReady = true;
        return true;
    }

    RayTracing::RayTracingSceneReadsInputs SceneRendererImpl::AddFrameRayTracingSceneReads( RDG::Builder&  graph,
                                                                                           FrameTextures& textures )
    {
        RayTracing::RayTracingSceneReadsInputs reads;
        // The table the raster's materials read this frame (UploadWorldParameters), byte for byte.
        reads.WorldParameters = graph.CreateBuffer(
             RDG::BufferDesc{ std::max<std::size_t>( m_WorldParameterBytes.size(), sizeof( glm::vec4 ) ) },
             "RayTracing.WorldParameters" );
        if ( !m_WorldParameterBytes.empty() )
            graph.QueueBufferUpload( reads.WorldParameters, std::span<const std::byte>( m_WorldParameterBytes ) );
        // The map the raster binds (System.White without one) and its block (Params.y = 0: no map).
        reads.RainOcclusionMap = SceneViewInputsOf( textures.GraphRefs() ).RainOcclusionMap;
        reads.ShoreFoam        = textures.Transients.ShoreFoam;
        RainOcclusionUniforms rain{};
        if ( const auto* mesh = m_Systems.Mesh.get() )
            rain = mesh->GetRainOcclusionUniforms();
        reads.RainOcclusion = graph.CreateBuffer( RDG::BufferDesc{ sizeof( rain ) }, "RayTracing.RainOcclusionUB" );
        graph.QueueBufferUpload( reads.RainOcclusion,
                                 std::as_bytes( std::span<const RainOcclusionUniforms>( &rain, 1 ) ) );
        return reads;
    }

    uint64_t SceneRendererImpl::RayTracingSceneReadsHash() const
    {
        // FNV-1a over the table's bytes and the rain occlusion block (std140 floats, no padding of its own).
        uint64_t   hash  = 14695981039346656037ull;
        const auto mixIn = [&hash]( std::span<const std::byte> bytes )
        {
            for ( const std::byte b : bytes )
                hash = ( hash ^ static_cast<uint64_t>( b ) ) * 1099511628211ull;
        };
        mixIn( std::span<const std::byte>( m_WorldParameterBytes ) );
        if ( const auto* mesh = m_Systems.Mesh.get() )
        {
            // Without the foam map's lanes: the water moves every frame, and an accumulation must not restart.
            RainOcclusionUniforms rain = mesh->GetRainOcclusionUniforms();
            rain.Shore                 = {};
            mixIn( std::as_bytes( std::span<const RainOcclusionUniforms>( &rain, 1 ) ) );
        }
        return hash;
    }

    RDG::TextureRef SceneRendererImpl::AddFrameRayTracedSunShadow( RDG::Builder& graph, FrameTextures& textures,
                                                                   const std::vector<RDG::TextureRef>& gbuffer,
                                                                   const glm::vec3& directionToSun,
                                                                   const ViewFrame& frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Shadows );
        // The frame resolved to a ray-traced sun only with this frame's TLAS built (OnUpdate,
        // LowerShadowsForFrame).
        const RayTracing::RayTracingSceneFrame& scene  = m_RayTracingScene.GetFrame();
        const uint32_t                          width  = frame.Split.Render.Width;
        const uint32_t                          height = frame.Split.Render.Height;
        const RDG::TextureRef                   depth  = textures.Depth( m_GBuffer, "GBuffer" );
        const System::ScreenShadowMaskInputs    inputs{ .Depth    = depth,
                                                        .Normal   = gbuffer[1],
                                                        .Tlas     = scene.Tlas,
                                                        .Metadata = scene.Metadata,
                                                        .InvJitteredViewProjection = frame.InvJitteredViewProjection,
                                                        .Width  = width,
                                                        .Height = height };
        const System::RayTracedSunShadowParams  params = System::MakeRayTracedSunShadowParams(
             m_SunSourceAngleDegrees, directionToSun, m_RayTracedShadowSamples,
             System::kRayTracedSunShadowMaxDistance,
             static_cast<uint32_t>( SceneResources::ViewNoiseFrame( frame ) ) );
        const Common::ResultStr<System::RayTracedSunShadowOutputs> traced =
             m_RayTracedSunShadow.AddPass( graph, inputs, params );
        if ( !traced )
        {
            LOG_ERROR( "[SceneRenderer] {}: {}; the sun casts no shadow this frame", m_ViewResources.GetName(),
                       traced.GetError() );
            return {};
        }
        const RDG::TextureRef velocity = textures.Transients.Velocity;
        if ( !velocity.IsValid() )
        {
            LOG_ERROR( "[SceneRenderer] {}: Shadows: Ray Traced Sun: the denoiser reprojects its history through "
                       "the view's velocity, the frame has none; the undenoised mask is shaded",
                       m_ViewResources.GetName() );
            return traced.GetValue().Mask;
        }
        return m_SunShadowDenoiser.DenoiseShadowVisibility(
             graph,
             System::ShadowVisibilityDenoiserInputs{ .Mask                    = traced.GetValue().Mask,
                                                     .ClosestOccluder         = traced.GetValue().ClosestOccluder,
                                                     .LightSourceAngleRadians = params.SourceAngleRadians,
                                                     .ReconstructionRadius    = m_ShadowDenoiserRadius },
             System::DenoiserSceneTextures{ .GBufferNormal = gbuffer[1],
                                            .GBufferDepth  = depth,
                                            .Velocity      = velocity,
                                            .Black         = textures.GraphRefs().System.Black },
             frame, width, height );
    }

    RDG::TextureRef SceneRendererImpl::AddFrameRayTracedLocalShadows( RDG::Builder& graph, FrameTextures& textures,
                                                                      const std::vector<RDG::TextureRef>& gbuffer,
                                                                      const ViewFrame&                    frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Shadows );
        // As the sun: the frame resolved to HardwareTraced only with this frame's TLAS built and the renderers
        // initialised (LowerShadowsForFrame, EnsureRayTracedShadowResources).
        const RayTracing::RayTracingSceneFrame& scene  = m_RayTracingScene.GetFrame();
        const uint32_t                          width  = frame.Split.Render.Width;
        const uint32_t                          height = frame.Split.Render.Height;
        const RDG::TextureRef                   depth  = textures.Depth( m_GBuffer, "GBuffer" );
        const RDG::TextureRef                   white  = textures.GraphRefs().System.White;
        const RDG::TextureRef                   velocity = textures.Transients.Velocity;
        const System::ScreenShadowMaskInputs    inputs{ .Depth    = depth,
                                                        .Normal   = gbuffer[1],
                                                        .Tlas     = scene.Tlas,
                                                        .Metadata = scene.Metadata,
                                                        .InvJitteredViewProjection = frame.InvJitteredViewProjection,
                                                        .Width  = width,
                                                        .Height = height };
        const auto            count = static_cast<uint32_t>( m_LocalShadowMaskLights.size() );
        const RDG::TextureRef masks = System::RayTracedLocalShadowRenderer::CreateMasks( graph, width, height, count );
        std::unordered_set<uint32_t> live;
        for ( uint32_t slot = 0; slot < std::max( count, 1u ); ++slot )
        {
            RDG::TextureRef visibility = white; // no slot at all: layer 0 lit, never unwritten
            if ( slot < count )
            {
                const System::RayTracedLocalShadowLight& light = m_LocalShadowMaskLights[slot];
                const Common::ResultStr<System::RayTracedSunShadowOutputs> traced =
                     m_RayTracedLocalShadow.AddTracePass(
                          graph, inputs, light, m_RayTracedShadowSamples,
                          static_cast<uint32_t>( SceneResources::ViewNoiseFrame( frame ) ) );
                if ( !traced )
                {
                    LOG_ERROR( "[SceneRenderer] {}: {}; local light slot {} casts no shadow this frame",
                               m_ViewResources.GetName(), traced.GetError(), slot );
                }
                else
                    visibility = traced.GetValue().Mask;
                // A point emitter (SourceRadius 0, no tube) casts a hard shadow from one ray: nothing to denoise.
                // A light with no identity (SourceId 0) has no history to keep: its mask is shaded as traced.
                const float halfLength = glm::length( light.SourceHalfAxis );
                if ( traced && ( light.SourceRadius > 0.0f || halfLength > 0.0f ) && light.SourceId != 0 )
                {
                    if ( !velocity.IsValid() )
                    {
                        LOG_ERROR( "[SceneRenderer] {}: Shadows: Ray Traced Local: the denoiser reprojects its "
                                   "history through the view's velocity, the frame has none; the undenoised mask "
                                   "is shaded",
                                   m_ViewResources.GetName() );
                    }
                    else
                    {
                        live.insert( light.SourceId );
                        std::unique_ptr<System::ScreenSpaceDenoiser>& denoiser =
                             m_LocalShadowDenoisers[light.SourceId];
                        if ( !denoiser )
                        {
                            denoiser = std::make_unique<System::ScreenSpaceDenoiser>(
                                 System::DenoiserSignal::ShadowVisibility );
                            const Common::BoolResultStr initialized = denoiser->Initialize();
                            if ( !initialized )
                            {
                                LOG_ERROR( "[SceneRenderer] {}: Shadows: Ray Traced Local: the light's denoiser "
                                           "could not be created; its undenoised mask is shaded: {}",
                                           m_ViewResources.GetName(), initialized.GetError() );
                                denoiser.reset();
                            }
                        }
                        if ( denoiser )
                        {
                            const RDG::TextureRef denoised = denoiser->DenoiseShadowVisibility(
                                 graph,
                                 System::ShadowVisibilityDenoiserInputs{
                                      .Mask            = traced.GetValue().Mask,
                                      .ClosestOccluder = traced.GetValue().ClosestOccluder,
                                      // The denoiser's penumbra kernel is isotropic: a tube's reach is its
                                      // radius plus its half-length (the bound along the tube).
                                      .LocalLight = glm::vec4( light.Position, light.SourceRadius + halfLength ),
                                      .ReconstructionRadius = m_ShadowDenoiserRadius },
                                 System::DenoiserSceneTextures{ .GBufferNormal = gbuffer[1],
                                                                .GBufferDepth  = depth,
                                                                .Velocity      = velocity,
                                                                .Black = textures.GraphRefs().System.Black },
                                 frame, width, height );
                            if ( denoised.IsValid() )
                                visibility = denoised;
                        }
                    }
                }
            }
            const Common::BoolResultStr packed =
                 m_RayTracedLocalShadow.AddPackPass( graph, visibility, masks, slot, width, height );
            if ( !packed )
            {
                LOG_ERROR( "[SceneRenderer] {}: {}; the local lights read their shadow maps (or none) this frame",
                           m_ViewResources.GetName(), packed.GetError() );
                return {};
            }
        }
        // The histories of lights that left the frame go with them (a light that comes back starts a new one),
        // through the frame-retire path: parked at this frame, released after every frame in flight completed.
        const auto&    frames      = Engine::FrameManager::GetInstance();
        const uint64_t frameNumber = frames.GetAbsoluteFrameCount();
        for ( auto it = m_LocalShadowDenoisers.begin(); it != m_LocalShadowDenoisers.end(); )
        {
            if ( live.contains( it->first ) )
            {
                ++it;
                continue;
            }
            if ( it->second )
                m_RetiredLocalShadowDenoisers.Park( std::move( it->second ), frameNumber );
            it = m_LocalShadowDenoisers.erase( it );
        }
        return masks;
    }

    bool SceneRendererImpl::EnsureSSRResources()
    {
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        if ( m_SSRResourcesReady )
            return true;
        if ( m_SSRResourcesFailed || !m_ViewProfile.ScreenSpaceReflections )
            return false;

        Renderer::GetInstance().WaitDeviceIdle();

        RegisterSystem<System::SSRRenderer>( m_Systems.SSR, this, m_TargetFramebuffer );
        const auto& ssrSys = m_Systems.SSR;
        if ( const Common::BoolResultStr initialized = ssrSys->Initialize(); !initialized )
        {
            RefuseProgramMethods( kScreenTraceReflectionMethods, "SSR", initialized.GetError() );
            m_SSRResourcesFailed = true;
            return false;
        }
        if ( !EnsureScreenTraceResources() )
        {
            m_SSRResourcesFailed = true;
            return false;
        }

        m_SSRResourcesReady = true;
        return true;
    }

    namespace
    {
        // @p retried: the refusals that stood before the last recompile - the same one again is not said again.
        template <typename Method, std::size_t N>
        void RefuseMethods( std::vector<MethodRefusal<Method>>&       refusals,
                            const std::vector<MethodRefusal<Method>>& retried,
                            const std::span<const Method> methods, const std::string_view axis,
                            const std::array<std::string_view, N>& names, const std::string_view program,
                            const std::string_view error )
        {
            for ( const Method method : methods )
                if ( AddRefusal( refusals, method, program, error ) &&
                     !HoldsRefusal( retried, method, program, error ) )
                    LOG_ERROR( "[SceneRenderer] {} {} refused on this device: its program '{}' did not build: {}",
                               axis, names[static_cast<std::size_t>( method )], program, error );
        }
    } // namespace

    void SceneRendererImpl::RefuseProgramMethods( const std::span<const Common::Scalability::GIMethod> methods,
                                                  const std::string_view program, const std::string_view error )
    {
        RefuseMethods( m_ProgramRefusals.GlobalIllumination, m_RetriedProgramRefusals.GlobalIllumination, methods,
                       "GI", Common::Scalability::kGIMethodNames, program, error );
    }

    void
    SceneRendererImpl::RefuseProgramMethods( const std::span<const Common::Scalability::ReflectionMethod> methods,
                                             const std::string_view program, const std::string_view error )
    {
        RefuseMethods( m_ProgramRefusals.Reflections, m_RetriedProgramRefusals.Reflections, methods, "Reflections",
                       Common::Scalability::kReflectionMethodNames, program, error );
    }

    void SceneRendererImpl::RefuseProgramMethods( const std::span<const Common::Scalability::ShadowMethod> methods,
                                                  const std::string_view program, const std::string_view error )
    {
        RefuseMethods( m_ProgramRefusals.Shadows, m_RetriedProgramRefusals.Shadows, methods, "Shadows",
                       Common::Scalability::kShadowMethodNames, program, error );
    }

    bool SceneRendererImpl::EnsureReSTIRGatherPrograms()
    {
        const auto built = m_ScreenProbeGather->EnsureReSTIRPrograms( m_GIPipeline );
        if ( built )
            return true;
        static constexpr std::array kReSTIR{ Common::Scalability::ScreenProbeGatherMethod::ReSTIR };
        RefuseMethods( m_ProgramRefusals.FinalGather, m_RetriedProgramRefusals.FinalGather,
                       std::span<const Common::Scalability::ScreenProbeGatherMethod>( kReSTIR ), "Final gather",
                       Common::Scalability::kScreenProbeGatherMethodNames, "ReSTIRGather", built.GetError() );
        return false;
    }

    void SceneRendererImpl::RefuseShadowPrograms( const ProgramRefusals& deferred )
    {
        for ( const MethodRefusal<Common::Scalability::ShadowMethod>& refusal : deferred.Shadows )
            RefuseProgramMethods( std::span<const Common::Scalability::ShadowMethod>( &refusal.Refused, 1 ),
                                  refusal.Program, refusal.Reason );
    }

    void SceneRendererImpl::RefusePathTracer( const std::string_view program, const std::string_view error )
    {
        using Common::Scalability::GIMethod;
        using Common::Scalability::ReflectionMethod;
        // One integrator for both axes: both are refused, and the refusal is said once, by the path tracer's name.
        const bool added =
             AddRefusal( m_ProgramRefusals.GlobalIllumination, GIMethod::PathTraced, program, error );
        AddRefusal( m_ProgramRefusals.Reflections, ReflectionMethod::PathTraced, program, error );
        if ( added &&
             !HoldsRefusal( m_RetriedProgramRefusals.GlobalIllumination, GIMethod::PathTraced, program, error ) )
            LOG_ERROR(
                 "[SceneRenderer] {}: GI and Reflections PathTraced refused on this device: '{}' could not be "
                 "brought up: {}",
                 m_ViewResources.GetName(), program, error );
    }

    void SceneRendererImpl::RetryRefusedProgramsAfterRecompile()
    {
        const std::uint64_t generation = Runtime::ResourceRegistry::GetShaderService()->RecompileGeneration();
        if ( generation == m_ProgramRefusalsGeneration )
            return;
        m_ProgramRefusalsGeneration = generation;
        // Only the refusals of the generation just ended are remembered: a method that drew after a fix and breaks
        // again with the old reason is a new failure, and is said again.
        m_RetriedProgramRefusals.GlobalIllumination = std::exchange( m_ProgramRefusals.GlobalIllumination, {} );
        m_RetriedProgramRefusals.Reflections        = std::exchange( m_ProgramRefusals.Reflections, {} );
        m_RetriedProgramRefusals.Shadows            = std::exchange( m_ProgramRefusals.Shadows, {} );
        m_RetriedProgramRefusals.FinalGather        = std::exchange( m_ProgramRefusals.FinalGather, {} );
        // The deferred composite's refused permutations are acquired and built again now (they are not made
        // lazily on use): the ones still refused are refused again, said only when the reason changed.
        const auto& deferredSystem = m_Systems.DeferredLighting;
        if ( auto* const deferred =
                  !deferredSystem ? nullptr
                                  : dynamic_cast<System::DeferredLightingRenderer*>( deferredSystem.get() ) )
        {
            deferred->RetryRefusedPrograms();
            RefuseShadowPrograms( deferred->Refusals() );
        }
        // The renderers latched as failed with those refusals are brought up again on their next use (the GI
        // renderers are not latched: a failed one was never kept, AddFrameTracedGI makes it again; the path tracer
        // is brought up again by EnsurePathTracerResources once PathTraced resolves again).
        m_SSRResourcesFailed         = false;
        m_SSGIFailed                 = false;
        m_ScreenTraceResourcesFailed = false;
    }

    bool SceneRendererImpl::EnsurePathTracerResources()
    {
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        if ( m_PathTracerReady )
            return true;

        Renderer::GetInstance().WaitDeviceIdle();

        RegisterSystem<System::PathTracer>( m_Systems.PathTracer, this, m_TargetFramebuffer );
        const auto& pathTracer = m_Systems.PathTracer;
        // A refusal holds PathTraced off both axes from the next BeginScene (this frame LowerPathTracingForFrame
        // renders HardwareTraced) until the shader service recompiles a program
        // (RetryRefusedProgramsAfterRecompile).
        if ( const Common::BoolResultStr initialized = pathTracer->Initialize(); !initialized )
        {
            RefusePathTracer( "PathTracer", initialized.GetError() );
            return false;
        }
        if ( const Common::BoolResultStr emissive = m_EmissiveLights->Initialize(); !emissive )
        {
            RefusePathTracer( "EmissiveLightList", emissive.GetError() );
            return false;
        }
        m_PathTracerReady = true;
        return true;
    }

    bool SceneRendererImpl::EnsureScreenTraceResources()
    {
        if ( m_ScreenTraceResourcesReady )
            return true;
        if ( m_ScreenTraceResourcesFailed )
            return false;
        Renderer::GetInstance().WaitDeviceIdle();
        // The hierarchy every screen trace walks (HZBRenderer) and the scene colour history every trace returns at
        // a hit (SceneColorHistoryRenderer): the view's, built with the first trace that needs them.
        RegisterSystem<System::HZBRenderer>( m_Systems.HZB, this, m_TargetFramebuffer );
        if ( const Common::BoolResultStr initialized = m_Systems.HZB->Initialize(); !initialized )
        {
            // The screen probes run without their screen leg (black HZB, AddFrameTracedGI); the reflections that
            // trace the screen cannot.
            RefuseProgramMethods( kScreenTraceReflectionMethods, "HZB", initialized.GetError() );
            m_ScreenTraceResourcesFailed = true;
            return false;
        }
        RegisterSystem<System::SceneColorHistoryRenderer>( m_Systems.SceneColorHistory, this,
                                                           m_TargetFramebuffer );
        if ( const Common::BoolResultStr initialized = m_Systems.SceneColorHistory->Initialize(); !initialized )
        {
            RefuseProgramMethods( kScreenTraceReflectionMethods, "SceneColorHistory", initialized.GetError() );
            m_ScreenTraceResourcesFailed = true;
            return false;
        }
        m_ScreenTraceResourcesReady = true;
        return true;
    }

    void SceneRendererImpl::Resize( const uint32_t width, const uint32_t height )
    {
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        // A SIZE THAT NO TARGET CAN BE BUILT AT IS SKIPPED, and `width == 0 && height == 0` was not that
        // test. It let through exactly the sizes the UI actually produces: a collapsed dock panel is 0 on ONE
        // side, and a panel dragged shut hands out a negative ImGui float that becomes ~4.29e9 on the cast to
        // uint32_t. Both reached vmaCreateImage, which refuses a 0-pixel or 4-billion-pixel image with
        // VK_ERROR_INITIALIZATION_FAILED -- and VK_CHECK_RESULT turns that refusal into a debugger break. The
        // extent is NOT recorded either: committing an unusable extent would make the next Resize to the real
        // size compare equal to it and return early, leaving the targets at whatever they were last built at.
        if ( !IsUsableViewExtent( width, height ) )
            return;
        // Same size: nothing to rebuild. The thumbnail renderer resizes to the extent it was built at so
        // that its camera turns square, and a rebuild would idle the device for identical targets.
        if ( m_ViewExtent == ViewExtent{ width, height } )
            return;
        // THE TARGETS ARE REBUILT BELOW, and the view's frame may still be recording into them on the render task:
        // a viewport panel resizes its view while the interface is drawn, which is exactly when the scene records.
        ::Desert::Engine::RenderTask::Get().JoinOnGameThread();
        // A LIVE VIEW'S RESIZE IS NEVER REFUSED (Engine::ViewBudget::ResizeOverrunBytes): the view is on
        // screen, and refusing its size is what left the main view at its 64x64 placeholder on a full device.
        // Going past the budget is said once per size, since the panel asks again every frame it stays that
        // size; admission of a NEW view is where the budget says no.
        if ( m_TargetFramebuffer )
        {
            const ViewExtent requested{ width, height };
            if ( const auto overrun =
                      DescribeResizeOverrun( m_ViewResources.GetName(), m_ViewProfile, m_ViewExtent, requested ) )
            {
                if ( !( m_OverrunWarnedAt == requested ) )
                    LOG_WARN( "[ViewBudget] {}.", *overrun );
                m_OverrunWarnedAt = requested;
            }
        }
        m_ViewExtent = ViewExtent{ width, height };
        // Before the first build there is no target yet and the extent is all there is to update: the
        // build reads it.
        if ( !m_TargetFramebuffer )
            return;
        auto& renderer = Renderer::GetInstance();
        // Ensure all in-flight GPU work is done before destroying/recreating Vulkan resources
        // (framebuffers, descriptor pools). Resize can be triggered from UI code while a command
        // buffer is still recording or submitted frames are executing.
        renderer.WaitDeviceIdle();
        renderer.ResizeWindowEvent( width, height );
        // THE OUTPUT SET (ViewTargetSet::Output): the post-process chain after the temporal resolve (FXAA and SMAA
        // run before it on graph textures and have no target of their own).
        m_Systems.Tonemap->Resize( width, height );
        // THE RENDER SET at the last accepted frame's scale; the next frame's own split corrects it if the
        // scale changed (OnUpdate -> ResizeRenderTargets( frame.Split.Render )).
        if ( const auto split = MakeResolutionSplit( m_ViewExtent, m_LastRenderScalePercent ) )
            ResizeRenderTargets( split.GetValue().Render );
        else
            ResizeRenderTargets( m_ViewExtent );
    }

    void SceneRendererImpl::ResizeRenderTargets( const ViewExtent render )
    {
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        if ( !m_TargetFramebuffer || m_RenderExtent == render )
            return;
        m_RenderExtent        = render;
        const uint32_t width  = render.Width;
        const uint32_t height = render.Height;
        Renderer::GetInstance().WaitDeviceIdle();
        m_TargetFramebuffer->Resize( width, height );
        if ( m_GBuffer )
            m_GBuffer->Resize( width, height );
        if ( auto resolve = m_Systems.SceneDepthResolve )
            resolve->Resize( width, height );

        // The silhouette mask and the overdraw target are drawn with the scene's meshes: the scene's extent.
        if ( const auto& maskFb = m_Systems.Mesh->GetSilhouetteMaskFramebuffer() )
            maskFb->Resize( width, height );

#if DESERT_DEV_INSTRUMENTS
        if ( const auto& overdrawFb = m_Systems.Mesh->GetOverdrawFramebuffer() )
            overdrawFb->Resize( width, height );
#endif

        // The outline keeps no image: its seeds and output are the frame's transients at the scene's extent.
    }

    namespace
    {
        // THE REPLAY'S CHECK, READ-ONLY (RenderCommand::Execute runs on the render task too): the device buffers
        // were made at the update's fence (SceneRenderer::PrepareMesh); a mesh that has none is not drawn.
        [[nodiscard]] bool ReadyForDraw( Mesh& mesh )
        {
            return mesh.GetGeometry().IsResident();
        }
    } // namespace

    float SceneRendererImpl::NoteTextureDemand( const Mesh& mesh, const std::span<const glm::mat4> transforms,
                                                const std::span<const Material* const> materials,
                                                const MaterialOverrides*               overrides ) const
    {
        const auto* camera = GetMainCamera();
        if ( camera == nullptr || transforms.empty() || GetViewExtent().Height == 0 )
            return 0.0f;
        return NoteTextureDemandOfBounds( Geometry::LocalBounds( mesh.GetSubmeshes() ), transforms, materials,
                                          overrides );
    }

    float SceneRendererImpl::NoteTextureDemandOfBounds( const Common::Math::AABB&              local,
                                                        const std::span<const glm::mat4>       transforms,
                                                        const std::span<const Material* const> materials,
                                                        const MaterialOverrides*               overrides ) const
    {
        const auto* camera = GetMainCamera();
        if ( camera == nullptr || transforms.empty() || GetViewExtent().Height == 0 )
            return 0.0f;
        if ( Geometry::IsEmpty( local ) )
            return 0.0f;
        const Geometry::LODView view{ camera->GetPosition(), camera->GetProjectionMatrix() };
        // The largest any instance covers: the nearest instance decides what the shared textures must hold.
        float pixels = 0.0f;
        for ( const glm::mat4& transform : transforms )
        {
            const auto [center, radius] = TextureStreamingDemand::WorldSphere( local, transform );
            pixels                      = std::max(
                 pixels, TextureStreamingDemand::ScreenPixels( center, radius, view, GetViewExtent().Height ) );
        }
        pixels       = TextureStreamingDemand::BiasedPixels( pixels, TextureMipBiasOf( m_Quality ) );
        auto& demand = TextureStreamingDemand::Get();
        for ( const Material* material : materials )
            demand.Note( material, pixels );
        if ( overrides != nullptr )
            for ( const auto& [slot, asset] : overrides->Textures )
                demand.NoteAsset( Common::AssetHandle( asset ), pixels );
        return pixels;
    }

    float
    SceneRendererImpl::NoteInstanceFieldDemand( const Mesh&                                          mesh,
                                                const std::shared_ptr<const std::vector<glm::mat4>>& transforms,
                                                const std::span<const Material* const> materials ) const
    {
        const auto* camera = GetMainCamera();
        if ( camera == nullptr || !transforms || transforms->empty() || GetViewExtent().Height == 0 )
            return 0.0f;
        const Common::Math::AABB local = Geometry::LocalBounds( mesh.GetSubmeshes() );
        if ( Geometry::IsEmpty( local ) )
            return 0.0f;
        const Geometry::LODView view{ camera->GetPosition(), camera->GetProjectionMatrix() };
        auto&                   demand = TextureStreamingDemand::Get();
        // The field's bounds tree, built once per instance snapshot and measured once per view: the nearest
        // instance's size without walking the instances (CPU-STREAM-DEMAND).
        const float pixels = TextureStreamingDemand::BiasedPixels(
             demand.FieldScreenPixels( transforms, local, view, GetViewExtent().Height ),
             TextureMipBiasOf( m_Quality ) );
        for ( const Material* material : materials )
            demand.Note( material, pixels );
        return pixels;
    }

    bool SceneRendererImpl::IsWithinMaxDrawDistance( const Mesh* mesh, const glm::mat4& transform,
                                                     float maxDrawDistance ) const
    {
        const auto* camera = GetMainCamera();
        if ( maxDrawDistance <= 0.0f || mesh == nullptr || camera == nullptr )
            return true;
        return IsWithinDrawDistance( m_Systems.Mesh->MainLODView( *camera ), transform,
                                     Geometry::LocalBounds( mesh->GetSubmeshes() ), maxDrawDistance );
    }

    void SceneRendererImpl::SetLODPreview( const uint32_t entity, const int level )
    {
        // THE LEASE CHANGES BETWEEN RECORDINGS (UE: ENQUEUE_RENDER_COMMAND): the Modeling panel renews it while it
        // is drawn, which is when this view may be recording on the render task and reading the lease
        // (LODPreviewFor). Deferred to the fence (BetweenRecordings; now when nothing is in flight).
        BetweenRecordings(
             [this, entity, level]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::SetLODPreview" );
                 if ( level < 0 )
                 {
                     m_LODPreview = {};
                     return;
                 }
                 // Two frames: the renewal and the frame's BeginScene may come in either order within one frame.
                 m_LODPreview = { .Entity = entity, .Level = level, .FramesLeft = 2 };
             } );
    }

    int SceneRendererImpl::LODPreviewFor( const uint32_t entity, const int authoredForcedLOD ) const
    {
        if ( m_LODPreview.FramesLeft > 0 && m_LODPreview.Level >= 0 && m_LODPreview.Entity == entity )
            return m_LODPreview.Level;
        return authoredForcedLOD;
    }

    void SceneRendererImpl::SubmitMesh( const Mesh* mesh, const MaterialSlotBindingPtr& materialSlots,
                                        const glm::mat4& transform, const RenderSubmissionExtra& extra )
    {
        if ( !mesh || !materialSlots || materialSlots->Slots.empty() )
        {
            return;
        }
        // SubmitMesh's const is the caller-facing contract; MeshRenderData and the RenderMesh chain below it
        // still carry a mutable Mesh* and never write through it.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        auto* drawnMesh = const_cast<Mesh*>( mesh );
        if ( !ReadyForDraw( *drawnMesh ) )
            return;
        {
            // One scratch list of the slots' parents per replaying thread (the capture faces on the game thread,
            // the views on the render task), reused per draw.
            thread_local std::vector<const Material*> parents;
            parents.clear();
            for ( const MaterialInstance* slot : materialSlots->Slots )
                parents.push_back( slot != nullptr ? slot->GetParentMaterial() : nullptr );
            NoteTextureDemand( *drawnMesh, std::span<const glm::mat4>( &transform, 1 ), parents );
        }
        m_Systems.Mesh->SubmitMesh( { .Entity                   = extra.Entity,
                                      .MotionPart               = extra.MotionPart,
                                      .Mesh                     = drawnMesh,
                                      .Transform                = transform,
                                      .MaterialSlots            = materialSlots,
                                      .SectionSlot              = extra.SectionSlot,
                                      .BoneMatrices             = extra.BoneMatrices,
                                      .MorphWeights             = extra.MorphWeights,
                                      .MorphRevision            = extra.MorphRevision,
                                      .LodFeedback              = extra.LodFeedback,
                                      .Leader                   = extra.Leader,
                                      .Outlined                 = extra.Outlined,
                                      .HiddenSubmeshes          = extra.HiddenSubmeshes,
                                      .ForcedLOD                = LODPreviewFor( extra.Entity, extra.ForcedLOD ),
                                      .LODBias                  = extra.LODBias,
                                      .CastShadows              = extra.CastShadows,
                                      .ReceiveShadows           = extra.ReceiveShadows,
                                      .CastContactShadow        = extra.CastContactShadow,
                                      .ReceivesDecals           = extra.ReceivesDecals,
                                      .TranslucencySortPriority = extra.TranslucencySortPriority } );
    }

    namespace
    {
        // One entry per parent, the largest size any of its draws asked for (TextureStreamingDemand keeps the
        // largest per texture, so one note at the maximum is the same demand as one note per draw).
        void FoldMaterialDemand( std::vector<Render::StaticSceneViewAdmission::MaterialDemand>& demand )
        {
            using Entry = Render::StaticSceneViewAdmission::MaterialDemand;
            std::sort( demand.begin(), demand.end(), []( const Entry& a, const Entry& b )
                       { return std::less<const Material*>{}( a.Parent, b.Parent ); } );
            std::size_t kept = 0;
            for ( std::size_t i = 0; i < demand.size(); ++i )
            {
                if ( kept != 0 && demand[kept - 1].Parent == demand[i].Parent )
                    demand[kept - 1].Pixels = std::max( demand[kept - 1].Pixels, demand[i].Pixels );
                else
                    demand[kept++] = demand[i];
            }
            demand.resize( kept );
        }
    } // namespace

    void SceneRendererImpl::SubmitStaticScene( const Render::StaticSceneSnapshot& scene )
    {
        DESERT_PROFILE_SCOPE( "SceneRendererImpl::SubmitStaticScene" );
        // THE VIEW'S ADMISSION IS RETAINED PER CHUNK AND RE-WALKED ON EVENTS ONLY (UE FScene: per-frame work over
        // the dirty set; Render::StaticSceneViewAdmission names the events): a chunk MeshECSSystem rebuilt (its
        // pointer), a view that moved (camera position / projection, target height, LOD preview), a section that
        // waited for its geometry, a mesh upload. A camera that only turns re-walks nothing: the admission (draw
        // distance) and the texture demand are measured from the position, not the direction.
        using ViewAdmission = Render::StaticSceneViewAdmission;
        ViewAdmission&      cache  = m_Systems.Mesh->StaticViewAdmission();
        const auto*         camera = GetMainCamera();
        ViewAdmission::View view;
        if ( camera != nullptr )
        {
            view.HasCamera  = true;
            view.Position   = camera->GetPosition();
            view.Projection = camera->GetProjectionMatrix();
        }
        view.Height           = GetViewExtent().Height;
        view.TextureMipBias   = TextureMipBiasOf( m_Quality );
        view.LODDistanceScale = m_Systems.Mesh->IsLODEnabled() ? m_Systems.Mesh->GetLODDistanceScale() : 0.0f;
        if ( m_LODPreview.FramesLeft > 0 && m_LODPreview.Level >= 0 ) // LODPreviewFor's lease, as it answers
        {
            view.PreviewEntity = m_LODPreview.Entity;
            view.PreviewLevel  = m_LODPreview.Level;
        }
        std::optional<Geometry::LODView> lodView;
        if ( camera != nullptr )
        {
            lodView.emplace( m_Systems.Mesh->MainLODView( *camera ) );
            view.DrawDistance = lodView->DrawDistance;
        }
        const bool sameView = cache.Valid && cache.Current == view;
        cache.Current       = view;
        cache.Valid         = true;
        const bool demandAsked = camera != nullptr && view.Height != 0;
        // THE IMPOSTOR SWITCH'S EYE (WP-FAR-12E, StaticSceneSection::ImpostorScreenSize) is the LOD eye, as every
        // other level is chosen; none while LOD is off (source side).
        const bool impostorLod = lodView.has_value() && view.LODDistanceScale > 0.0f;

        // Uploads (the render revision, the residency, the cached bounds' validity) follow the stale epoch; while
        // it held over two recorded frames that compared the admitted revisions, none is pending (the cache's
        // comment). Until then every kept chunk's admitted entries are compared, one load each.
        const uint64_t epoch = Mesh::GetStaleEpoch();
        if ( epoch != cache.StaleEpoch )
        {
            cache.StaleEpoch  = epoch;
            cache.EpochChecks = 0;
        }
        const bool checkRevisions = cache.EpochChecks < 2u;
        if ( checkRevisions )
            ++cache.EpochChecks;

        // One chunk's walk: what this view admits of it and the demand its sections ask, folded per parent. The
        // slots' parents are the chunk's, taken on its change (StaticSceneChunk::OwnerParents).
        const auto walkChunk = [&]( const uint32_t c, ViewAdmission::Chunk& held )
        {
            const Render::StaticSceneChunk& chunk = *scene.Chunks[c];
            held.Source                           = scene.Chunks[c];
            held.Admitted.clear();
            held.Demand.clear();
            held.Pending = false;
            for ( uint32_t s = 0; s < static_cast<uint32_t>( chunk.Sections.size() ); ++s )
            {
                const Render::StaticSceneSection& section = chunk.Sections[s];
                const MaterialSlotBindingPtr&     slots   = chunk.Owners[section.Owner];
                if ( section.Mesh == nullptr || !slots || slots->Slots.empty() )
                    continue;
                Mesh* mesh = section.Mesh;
                if ( !ReadyForDraw( *mesh ) )
                {
                    held.Pending = true; // walked again next frame, until its geometry is resident
                    continue;
                }
                // The cached bounds are the mesh's as of the revision they were taken at; an in-place edit
                // (DynamicMesh, uploaded at this fence) bumped the revision and is measured afresh.
                const Common::Math::AABB local = section.BoundsRevision == mesh->GetRenderRevision()
                                                      ? section.LocalBounds
                                                      : Geometry::LocalBounds( mesh->GetSubmeshes() );
                if ( section.MaxDrawDistance > 0.0f && lodView.has_value() &&
                     !IsWithinDrawDistance( *lodView, section.Transform, local, section.MaxDrawDistance ) )
                    continue;
                bool rayTracingOnly = false;
                if ( section.ImpostorScreenSize > 0.0f )
                {
                    // THE DITHERED SWITCH'S CPU UNION (WP-FAR-12F): the side either temporal sample draws (the card
                    // below the switch size, the source at or above; LOD off: the source) is queued; the GPU cull's
                    // ImpostorGate (InstanceCull.shader) fades the pair between the samples. While the samples
                    // disagree the chunk is walked again each frame, until the fade settles on one side.
                    const std::array<float, 2> switchSizes{ Geometry::kLOD0ScreenSize, section.ImpostorScreenSize };
                    const uint32_t             side  = section.ImpostorCard ? 1u : 0u;
                    bool                       drawn = !section.ImpostorCard;
                    if ( impostorLod )
                    {
                        const Geometry::LODMask mask = Geometry::SelectDitheredLODFromBounds(
                             section.Transform, section.ImpostorBounds, *lodView, switchSizes, -1, 0 );
                        drawn = mask.Levels[0] == side || mask.Levels[1] == side;
                        if ( mask.IsDithered() )
                            held.Pending = true;
                    }
                    if ( !drawn )
                    {
                        // The card leaves; the source stays queued for the ray tracing scene alone (the TLAS holds
                        // the source at every distance, never the card - RayTracingGather).
                        if ( section.ImpostorCard )
                            continue;
                        rayTracingOnly = true;
                    }
                }
                if ( demandAsked )
                {
                    // Measured only (no material handed in: nothing noted here); noted once per parent below.
                    const float pixels =
                         NoteTextureDemandOfBounds( local, std::span<const glm::mat4>( &section.Transform, 1 ), {} );
                    if ( pixels > 0.0f )
                        for ( const Material* parent : chunk.ParentsOf( section.Owner ) )
                            if ( parent != nullptr )
                                held.Demand.push_back( { .Parent = parent, .Pixels = pixels } );
                }
                held.Admitted.push_back( { .Chunk        = c,
                                           .Section      = s,
                                           .ForcedLOD    = LODPreviewFor( section.Entity, section.ForcedLOD ),
                                           .MeshRevision   = mesh->GetRenderRevision(),
                                           .RayTracingOnly = rayTracingOnly } );
            }
            FoldMaterialDemand( held.Demand );
        };

        const std::size_t chunkCount = scene.Chunks.size();
        bool              rewalked   = !sameView || cache.Chunks.size() != chunkCount;
        cache.Chunks.resize( chunkCount ); // a shorter scene releases the chunks it no longer names
        for ( uint32_t c = 0; c < static_cast<uint32_t>( chunkCount ); ++c )
        {
            ViewAdmission::Chunk& held = cache.Chunks[c];
            bool                  walk = !sameView || held.Pending || held.Source != scene.Chunks[c];
            if ( !walk && checkRevisions )
                for ( const Render::StaticSceneAdmission& entry : held.Admitted )
                    if ( held.Source->Sections[entry.Section].Mesh->GetRenderRevision() != entry.MeshRevision )
                    {
                        walk = true;
                        break;
                    }
            if ( !walk )
                continue;
            walkChunk( c, held );
            rewalked = true;
        }

        // The admitted list, chunk-major, rebuilt only when a chunk was re-walked: written over the list built
        // last time, each entry compared as it is written; a list that differs anywhere takes a new revision
        // (MeshRenderer::SubmitStaticScene keeps its queue while the revision holds, with no compare of its own).
        static std::atomic<uint64_t> s_NextAdmittedRevision{ 0 };
        if ( rewalked || m_StaticAdmittedRevision == 0 )
        {
            std::vector<Render::StaticSceneAdmission>& admitted = m_StaticAdmitted;
            const std::size_t                          before   = admitted.size();
            std::size_t                                count    = 0;
            bool                                       differs  = m_StaticAdmittedRevision == 0;
            cache.Demand.clear();
            for ( const ViewAdmission::Chunk& held : cache.Chunks )
            {
                for ( const Render::StaticSceneAdmission& entry : held.Admitted )
                {
                    if ( count < admitted.size() )
                    {
                        if ( !differs && !( admitted[count] == entry ) )
                            differs = true;
                        admitted[count] = entry;
                    }
                    else
                        admitted.push_back( entry );
                    ++count;
                }
                cache.Demand.insert( cache.Demand.end(), held.Demand.begin(), held.Demand.end() );
            }
            FoldMaterialDemand( cache.Demand );
            if ( count != before )
                differs = true;
            admitted.resize( count );
            if ( differs )
                m_StaticAdmittedRevision = s_NextAdmittedRevision.fetch_add( 1, std::memory_order_relaxed ) + 1;
        }
        // The demand is the frame's (TextureStreamingDemand::TakeFrame): noted every frame, once per parent.
        if ( demandAsked )
        {
            auto& demand = TextureStreamingDemand::Get();
            for ( const ViewAdmission::MaterialDemand& asked : cache.Demand )
                demand.Note( asked.Parent, asked.Pixels );
        }
        m_Systems.Mesh->SubmitStaticScene( scene, m_StaticAdmitted, m_StaticAdmittedRevision );
    }

    void SceneRendererImpl::SubmitLandscapeTile( const std::shared_ptr<Image2D>&                 heightmap,
                                                 const System::LandscapeTileDraw&                tile,
                                                 const std::shared_ptr<const MaterialOverrides>& overrides,
                                                 const System::LandscapeWeightDraw&              weights )
    {
        // TEX-STREAMING: the tile's layer textures are asked for at the size the tile covers; its sphere spans the
        // tile's square around its base height, so a camera over the tile asks for everything.
        if ( const auto* camera = GetMainCamera(); camera != nullptr && GetViewExtent().Height != 0 )
        {
            const float     side   = static_cast<float>( tile.QuadsPerTile ) * tile.SpacingCm;
            const glm::vec3 center = { tile.OriginX + ( static_cast<float>( tile.FirstSampleX ) +
                                                        0.5f * static_cast<float>( tile.QuadsPerTile ) ) *
                                                           tile.SpacingCm,
                                       tile.BaseY,
                                       tile.OriginZ + ( static_cast<float>( tile.FirstSampleZ ) +
                                                        0.5f * static_cast<float>( tile.QuadsPerTile ) ) *
                                                           tile.SpacingCm };
            const float     pixels = TextureStreamingDemand::BiasedPixels(
                 TextureStreamingDemand::ScreenPixels(
                      center, side * 0.70710678f, { camera->GetPosition(), camera->GetProjectionMatrix() },
                      GetViewExtent().Height ),
                 TextureMipBiasOf( m_Quality ) );
            for ( const auto& [slot, asset] : overrides->Textures )
                TextureStreamingDemand::Get().NoteAsset( Common::AssetHandle( asset ), pixels );
        }
        m_Systems.Terrain->Submit(
             { .Heightmap = heightmap, .Landscape = tile, .Weights = weights, .Overrides = overrides } );
    }

    void SceneRendererImpl::SubmitLandscapeGrass( const System::GrassFieldDraw& draw )
    {
        m_Systems.Grass->Submit( draw );
    }

    void SceneRendererImpl::SubmitGenericMesh( const uint32_t entity, Mesh* mesh, const glm::mat4& transform,
                                               const std::string& shaderName, const MaterialOverrides& overrides,
                                               bool outlined, Image2D* directTexture,
                                               const std::string& directTextureSampler, bool castShadows,
                                               bool                                    visibleInRayTracing,
                                               const RayTracing::RayTracingProgramHit& rayHit,
                                               const GenericValuesRevision             revision )
    {
        if ( mesh == nullptr || !ReadyForDraw( *mesh ) )
            return;
        if ( const float pixels =
                  NoteTextureDemand( *mesh, std::span<const glm::mat4>( &transform, 1 ), {}, &overrides );
             directTexture != nullptr )
            TextureStreamingDemand::Get().NoteAsset( directTexture->GetOwningAsset(), pixels );
        // By address: every reference is the recorded command's or its producer's (see the declaration).
        m_Systems.Mesh->SubmitGenericMesh( { .Entity                  = entity,
                                             .Mesh                    = mesh,
                                             .Transform               = transform,
                                             .ShaderNameRef           = &shaderName,
                                             .OverridesRef            = &overrides,
                                             .DirectTextureSamplerRef = &directTextureSampler,
                                             .RayHitRef               = &rayHit,
                                             .ValuesRevision          = revision.Revision,
                                             .RevisionHasShaderName   = revision.HasShaderName,
                                             .Outlined                = outlined,
                                             .CastShadows             = castShadows,
                                             .VisibleInRayTracing     = visibleInRayTracing,
                                             .DirectTexture           = directTexture } );
    }

    void SceneRendererImpl::SubmitSlotMaterialMesh( const uint32_t entity, Mesh* mesh, const glm::mat4& transform,
                                                    Material* material, uint64_t visibleSubmeshMask, bool outlined,
                                                    bool castShadows, const uint32_t motionPart )
    {
        if ( mesh == nullptr || !ReadyForDraw( *mesh ) )
            return;
        {
            const Material* const drawn[] = { material };
            NoteTextureDemand( *mesh, std::span<const glm::mat4>( &transform, 1 ), drawn );
        }
        m_Systems.Mesh->SubmitGenericMesh(
             { .Entity      = entity,
               .MotionPart  = motionPart,
               .Mesh        = mesh,
               .Transform   = transform,
               .Outlined    = outlined,
               .CastShadows = castShadows,
               // A per-slot material draw is always a mesh's submeshes: a surface rays hit.
               .VisibleInRayTracing = true,
               .SlotMaterial        = material,
               .VisibleSubmeshMask  = visibleSubmeshMask } );
    }

    uint32_t SceneRendererImpl::GetIsmInstancesDrawn() const
    {
        const auto& found = m_Systems.Mesh;
        if ( !found )
            return 0;
        return found->GetIsmInstancesDrawn();
    }

    const Engine::Neural::NrcStats* SceneRendererImpl::GetRadianceCacheStats() const
    {
        const auto& found = m_Systems.PathTracer;
        if ( !found )
            return nullptr;
        return found->GetRadianceCacheStats();
    }

    System::PathTracer::RadianceCacheStatus SceneRendererImpl::GetRadianceCacheStatus() const
    {
        // REQUESTED IS THE VIEW'S SETTING, NOT THE PATH TRACER'S LAST RUN. The path tracer learns
        // PathTracing.RadianceCache only on a frame it traces, so on a view whose GI / reflections did not resolve
        // to PathTraced it kept saying "requested Off" over a setting of Nrc - a request that was not carried out
        // named no reason (state nrc after "Quality: PathTracing.RadianceCache Nrc" on a HardwareTraced view).
        using Method = Common::Scalability::PathTracingRadianceCacheMethod;
        System::PathTracer::RadianceCacheStatus status;
        if ( const auto& found = m_Systems.PathTracer )
            status = found->GetRadianceCacheStatus();
        status.Requested = m_PathTracingSettings.RadianceCache;
        if ( status.Requested != Method::Off && !PathTraced( m_RenderMethods ) )
        {
            status.Effective = Method::Off;
            status.Reason    = "the path tracer does not run on this view -";
            for ( const std::string& row : FormatRenderMethods( m_RenderMethods ) )
                status.Reason += " " + row + ";";
        }
        return status;
    }

    const GpuDriven::DrawCommandCache* SceneRendererImpl::GetDrawCommandCache() const
    {
        const auto& found = m_Systems.Mesh;
        if ( !found )
            return nullptr;
        return found->GetDrawCommandCache();
    }

    uint32_t SceneRendererImpl::GetStandInDraws() const
    {
        const auto& found = m_Systems.Mesh;
        if ( !found )
            return 0;
        return found->GetStandInDraws();
    }

    uint64_t SceneRendererImpl::GetViewTrianglesDrawn() const
    {
        return m_PublishedViewTriangles.load( std::memory_order_relaxed );
    }

    System::ForwardPrepassStats SceneRendererImpl::GetForwardPrepassStats() const
    {
        const auto& found = m_Systems.Mesh;
        if ( !found )
            return {};
        return found->GetForwardPrepassStats();
    }

    void SceneRendererImpl::SubmitInstancedScene( const Render::InstancedSceneSnapshot& scene,
                                                  const Render::InstancedSceneFrame&    frame )
    {
        DESERT_PROFILE_SCOPE( "SceneRendererImpl::SubmitInstancedScene" );
        // Index for index (MeshECSSystem writes both in one walk); a shorter frame array draws only its rows.
        const std::size_t count = std::min( scene.Rows.size(), frame.Rows.size() );
        for ( std::size_t i = 0; i < count; ++i )
        {
            const Render::InstancedSceneRow& row = scene.Rows[i];
            // An ISM's mesh is often a DynamicMesh (every primitive one, the Foliage tool's): the queue takes a
            // Mesh, never a downcast StaticMesh.
            if ( row.Mesh == nullptr || !row.Material || !row.Transforms || row.Transforms->empty() ||
                 !ReadyForDraw( *row.Mesh ) )
                continue;
            const Material* const drawn[] = { row.Material->GetParentMaterial(),
                                              row.DisplacedMaterial ? row.DisplacedMaterial->GetParentMaterial()
                                                                    : nullptr };
            NoteInstanceFieldDemand( *row.Mesh, row.Transforms, drawn );
            m_Systems.Mesh->SubmitInstancedRow( row, frame.Rows[i] );
        }
    }

    void SceneRendererImpl::SetOutlineSettings( const glm::vec3& color, float width, float smoothness,
                                                bool enabled )
    {
        // Between recordings (SetDebugView's note): the outline system reads these while the view records.
        BetweenRecordings(
             [this, color, width, smoothness, enabled]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::SetOutlineSettings" );
                 const auto& jumpFloodSystem = m_Systems.JumpFlood.get();
                 jumpFloodSystem->SetEnabled( enabled );
                 jumpFloodSystem->SetOutlineColor( color );
                 jumpFloodSystem->SetOutlineWidth( width );
                 jumpFloodSystem->SetOutlineSmoothness( smoothness );
             } );
    }

    void SceneRendererImpl::SetDebugView( const DebugViewState& state )
    {
        BetweenRecordings(
             [this, state]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::SetDebugView" );
                 m_DebugView = state;
             } );
    }

    void SceneRendererImpl::SetQuality( const Common::Scalability::ResolvedQuality& quality )
    {
        BetweenRecordings(
             [this, quality]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::SetQuality" );
                 m_Quality = quality;
             } );
    }

    void SceneRendererImpl::SetEnvironment( const std::shared_ptr<MaterialSkybox>& material, const SkyLook& look )
    {
        m_Systems.Skybox->PrepareMaterial( material, look );
    }

    void SceneRendererImpl::SetProceduralSky( bool enabled, const glm::vec3& sunDir, bool bakeNow,
                                              const SkySettings& sky, const SunLightFx& fx,
                                              const AtmosphereLight1& light1 )
    {
        m_SunLightFx = fx;
        m_Systems.Skybox->SetProceduralSky( enabled, sunDir, bakeNow, sky, fx, light1 );
    }

    const AtmosphereEnv& SceneRendererImpl::GetAtmosphere() const
    {
        return m_Systems.Skybox->GetAtmosphere();
    }

    CloudEnvironmentBake SceneRendererImpl::BuildCloudEnvironmentBake()
    {
        return m_Systems.VolumetricCloud->BuildEnvironmentBake();
    }

    bool SceneRendererImpl::DrawsVolumetricClouds() const
    {
        const auto& it = m_Systems.VolumetricCloud;
        return it && it->IsPresent();
    }

    bool SceneRendererImpl::IsCloudVolumeBaking() const
    {
        // `find` rather than `operator[]`, exactly as GetCloudShadowInput does it: this is a const observer
        // and must not insert an empty system into the map on the way to answering "is there one".
        const auto& it = m_Systems.VolumetricCloud;
        if ( !it )
            return false;

        const auto* clouds = it.get();
        return clouds && clouds->IsModellingVolumeBaking();
    }

    SkyLightState SceneRendererImpl::GetSkyLightState() const
    {
        const auto& it = m_Systems.Skybox;
        if ( !it )
            return SkyLightState::NoSky;

        const auto* sky = it.get();
        return sky ? sky->GetSkyLightState() : SkyLightState::NoSky;
    }

    bool SceneRendererImpl::SkyLightRecapturesFor( const glm::vec3& sunDir ) const
    {
        const auto& it = m_Systems.Skybox;
        if ( !it )
            return false;

        const auto* sky = it.get();
        return sky && sky->SkyLightRecapturesFor( sunDir );
    }

    float SceneRendererImpl::CloudVolumeBakeProgress() const
    {
        const auto& it = m_Systems.VolumetricCloud;
        if ( !it )
            return 0.0f;

        const auto* clouds = it.get();
        return clouds ? clouds->ModellingBakeProgress() : 0.0f;
    }

    std::optional<Environment> SceneRendererImpl::GetEnvironment()
    {
        return m_Systems.Skybox->GetEnvironment();
    }

    void SceneRendererImpl::BorrowEnvironment( std::optional<Environment> environment )
    {
        m_Systems.Skybox->BorrowEnvironment( std::move( environment ) );
    }

    void SceneRendererImpl::ShareGlobalDistanceField( DistanceField::GlobalDistanceField* field )
    {
        m_SharedGlobalDistanceField = field;
    }

    std::shared_ptr<Image2D> SceneRendererImpl::GetShadowCascadeCacheImage( const uint32_t cascade ) const
    {
        const std::scoped_lock lock( m_PublishedCascadesMutex );
        if ( cascade >= m_PublishedCascadeCaches.size() )
            return nullptr;
        return m_PublishedCascadeCaches[cascade];
    }

    uint32_t SceneRendererImpl::GetShadowCascadeCount() const
    {
        const std::scoped_lock lock( m_PublishedCascadesMutex );
        return static_cast<uint32_t>( m_PublishedCascadeCaches.size() );
    }

    void SceneRendererImpl::EnsureTemporalUpscaler( const TemporalMethod method )
    {
        const ResourceAttributionScope ledger = OpenViewLedgerScope();
        const TemporalMethod held = m_TemporalUpscaler ? m_TemporalUpscaler->Method() : TemporalMethod::None;
        if ( held != method )
            m_TemporalUpscaler = CreateTemporalUpscaler( method );
    }

#if DESERT_DEV_INSTRUMENTS
    void SceneRendererImpl::AddFrameDebugDraw( RDG::Builder& graph, FrameTextures& textures,
                                               const RDG::TextureRef display, const OverlayTargets& overlay )
    {
        // THE GAMEPLAY DEBUG DRAWING (Core/DebugDraw.hpp) OVER THE DISPLAY-REFERRED FINAL IMAGE (UE: the editor
        // primitives - ULineBatchComponent's lines, DrawDebugPoint's squares - composite after the tonemapper,
        // depth-tested against the scene). Drawn into the scene colour before the post chain, a line's colour was
        // scene light: the auto exposure and the tonemapper reshaped it, and its hue drifted as the exposure
        // adapted. Here the colour given is the colour on screen. A reflection capture's face shows the game
        // scene only, as for the extension passes.
        if ( !m_DebugDraw || m_ViewProfile.SceneCapture || !display.IsValid() )
            return;
        const std::shared_ptr<Framebuffer> displayTarget = GetDisplayFramebuffer();
        if ( !displayTarget )
            return;
        const glm::uvec2 extent{ displayTarget->GetFramebufferWidth(), displayTarget->GetFramebufferHeight() };
        if ( m_DebugDraw->HasLines() )
        {
            // The depth the items are tested against: the overlay set's (output extent) after the temporal
            // resolve; without one, the single-sample scene depth, which has the display's extent only when the
            // view renders at 100 %.
            RDG::TextureRef depth;
            if ( overlay.IsValid() && overlay.Extent == extent )
                depth = overlay.Depth;
            else if ( !overlay.IsValid() )
            {
                const std::shared_ptr<Image2D> sceneDepth = GetComputeSceneDepth();
                if ( sceneDepth && sceneDepth->GetWidth() == extent.x && sceneDepth->GetHeight() == extent.y )
                    depth = textures.Import( sceneDepth, "SceneDepth" );
            }
            if ( depth.IsValid() )
            {
                m_DebugDrawDepthRefused = false;
                AddDisplayOverlayRaster( graph, textures, m_DebugDraw->LinesPass(), display, depth, extent );
            }
            else if ( !std::exchange( m_DebugDrawDepthRefused, true ) )
                LOG_ERROR( "[DebugDraw] the debug lines and points are not drawn: no scene depth of the final "
                           "image's {}x{} to test them against (no temporal resolve and a render extent other "
                           "than the output's)",
                           extent.x, extent.y );
        }
        if ( m_DebugDraw->HasStrings() )
            AddDisplayOverlayRaster( graph, textures, m_DebugDraw->StringsPass(), display, {}, extent );
    }
#endif // DESERT_DEV_INSTRUMENTS

    SceneRendererImpl::OverlayTargets
    SceneRendererImpl::AddFrameTemporal( RDG::Builder& graph, FrameTextures& textures, const ViewFrame& frame,
                                         const RDG::TextureRef exposure, const RDG::TextureRef opaqueLuma )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::AntiAliasing );
        // The resolve of this frame: the temporal method's, the spatial upscale (below 100 % without one), and
        // above 100 % the fixed SSAA downsample after the temporal method, or alone without one
        // (TemporalUpscaler.hpp WHERE IT RUNS).
        const bool spatial     = IsSpatialUpscale( frame );
        const bool supersample = frame.Split.Mode == Common::Scalability::ScaleMode::Supersample;
        const bool temporal    = frame.Method != TemporalMethod::None && m_TemporalUpscaler != nullptr;
        // MR2: motion blur runs on the resolved colour at the end of this function (View/MotionBlur.hpp WHERE IT
        // RUNS), so a frame with motion blur and no resolve still comes here and builds the overlay target set:
        // the overlays draw onto the blurred colour, never under it. A multisampled scene target has no
        // single-sample overlay set (the refusal below), so MSAA frames have no motion blur - a rule of the
        // combination, not a fault: they never enter this function for it.
        const bool motionBlur = MotionBlurRuns( m_MotionBlurSettings, frame ) && m_TargetFramebuffer &&
                                m_TargetFramebuffer->GetSpecification().Samples == 1;
        // MR3: depth of field (View/DepthOfField.hpp) runs here too, on the resolved colour before motion blur
        // (UE: TAA -> DOF -> MotionBlur), under the same single-sample rule.
        const bool depthOfField = DepthOfFieldRuns( m_DepthOfFieldSettings, frame ) && m_TargetFramebuffer &&
                                  m_TargetFramebuffer->GetSpecification().Samples == 1;
        // GRASS-COVERAGE D9: FXAA / SMAA filter the scene colour at the render extent, before the spatial upscale
        // and the SSAA downsample (AMD FSR 1 Integration Guide: a spatial upscale takes an already antialiased
        // frame; UE: FXAA before PrimaryUpscale) - at 87 % they ran after the stretch, on twice the aliasing. A
        // frame with one comes here as motion blur's does. A temporal method's post AA is None (BeginScene), and
        // FXAA / SMAA always render one sample (ResolveAntiAliasingForPath).
        const bool postAA = m_AAMode == Common::Scalability::AntiAliasingMethod::FXAA ||
                            m_AAMode == Common::Scalability::AntiAliasingMethod::SMAA;
        if ( !m_TargetFramebuffer ||
             ( !spatial && !supersample && !temporal && !depthOfField && !motionBlur && !postAA ) )
            return {};
        // Every refusal below renders the frame WITHOUT the resolve and says so by name: an invalid set, so the
        // caller post-processes the scene colour and draws the overlays into the scene target.
        const auto withoutTemporal = [this]( const std::string& why ) -> OverlayTargets
        {
            LOG_ERROR( "[SceneRenderer] {}: rendered without the temporal resolve this frame: {}",
                       m_ViewResources.GetName(), why );
            return {};
        };
        const uint32_t samples = m_TargetFramebuffer->GetSpecification().Samples;
        if ( samples > 1 )
            return withoutTemporal( std::format( "the scene target has {} samples; the overlay target set after "
                                                 "the resolve is single-sample",
                                                 samples ) );
        if ( !m_PopulateSceneDepth )
            m_PopulateSceneDepth = std::make_unique<System::PopulateSceneDepthRenderer>();
        if ( const Common::BoolResultStr prepared = m_PopulateSceneDepth->Prepare(); !prepared )
            return withoutTemporal( prepared.GetError() );
        // Registered every frame the method runs: EndFrame reads which Current a fault lost. The spatial upscale
        // and the SSAA downsample have no history.
        const std::vector<HistoryRefs> histories =
             temporal ? m_ViewState.History().Register( graph ) : std::vector<HistoryRefs>{};
        // The upscaler's exposure as two operands (TemporalUpscalerInputs::ExposureScale); the tonemap owns its mode
        // and manual scale. The AutoExposure node runs in manual mode too, but only auto mode tonemaps by it.
        // Auto mode hands scale 1 (the adapted luminance maps to 1.0), not the composite's middle grey: at middle grey
        // the vendor resolves see a 5.5x darker frame and flash single blade pixels against the converged pose
        // (GRASS-AA-FINISH posepop d100 36 / q100 52.5 at middle grey, 1 / 10.5 at scale 1, scn-1210-173427 vs 175249);
        // the FSR motion flicker does not depend on it (GRASS-FSR-ROOT-KO2).
        const System::TonemapRenderer& tonemap  = *m_Systems.Tonemap;
        const bool                     fromNode = tonemap.IsAutoExposureEnabled() && exposure.IsValid();
        const float exposureScale = fromNode ? 1.0f
                                  : tonemap.IsAutoExposureEnabled() && m_LastExposure > 0.0f ? m_LastExposure
                                                                                              : tonemap.GetExposure();
        TemporalUpscalerInputs inputs{
             .SceneColor   = textures.Import( m_TargetFramebuffer->GetColorAttachmentImage( 0 ), "SceneColor" ),
             .SceneDepth   = textures.Depth( m_TargetFramebuffer, "SceneColor" ),
             .Velocity     = textures.Transients.Velocity,
             .ResponsiveAA = textures.Transients.ResponsiveAA,
             .Exposure             = fromNode ? exposure : textures.System.White,
             .ExposureScale        = exposureScale,
             .ThinGeometryCoverage = textures.Transients.ThinGeometryCoverage,
             .OpaqueLuma           = opaqueLuma,
             .Black                = textures.System.Black,
             // The surface guides of an upscaler that takes the lighting raw (deferred path only).
             .GBufferAlbedo = m_GBuffer ? textures.Colors( m_GBuffer, "GBuffer" )[0] : RDG::TextureRef{},
             .GBufferNormal = m_GBuffer ? textures.Colors( m_GBuffer, "GBuffer" )[1] : RDG::TextureRef{},
             .BrdfLut       = textures.Transients.BrdfLut,
             .ReflectionRay = textures.Transients.ReflectionRay,
             .PathGuides    = textures.Transients.PathGuides,
             .History              = histories,
             .PrevHistory          = temporal ? m_ViewState.UpscalerHistory() : nullptr,
             .Quality              = &m_Quality };
        if ( postAA )
        {
            // The colour the upscale, the downsample or the post chain starts from.
            const Common::ResultStr<RDG::TextureRef> antiAliased =
                 m_AAMode == Common::Scalability::AntiAliasingMethod::FXAA
                      ? AddFrameFXAA( graph, inputs.SceneColor )
                      : AddFrameSMAA( graph, textures, inputs.SceneColor );
            if ( !antiAliased )
                return withoutTemporal( antiAliased.GetError() );
            inputs.SceneColor = antiAliased.GetValue();
        }
        RDG::TextureRef resolvedColor;
        if ( spatial )
        {
            const Common::ResultStr<RDG::TextureRef> upscaled =
                 m_SpatialUpscale.AddPasses( graph, frame, inputs.SceneColor );
            if ( !upscaled )
                return withoutTemporal( upscaled.GetError() );
            resolvedColor = upscaled.GetValue();
        }
        else
        {
            resolvedColor = inputs.SceneColor;
            if ( temporal )
            {
                const Common::ResultStr<TemporalUpscalerOutputs> added =
                     m_TemporalUpscaler->AddPasses( graph, frame, inputs );
                if ( !added )
                    return withoutTemporal( added.GetError() );
                resolvedColor = added.GetValue().SceneColor;
                m_ViewState.SetUpscalerHistory( added.GetValue().NewHistory );
            }
            // Above 100 % the temporal output is at RenderExtent (the chain under TAA resolves on the render grid,
            // TsrResolveExtent); the downsample brings it to OutputExtent, where the overlay target set and the
            // post chain are.
            if ( supersample )
            {
                const Common::ResultStr<RDG::TextureRef> downsampled =
                     m_SupersampleResolve.AddPasses( graph, frame, resolvedColor );
                if ( !downsampled )
                    return withoutTemporal( downsampled.GetError() );
                resolvedColor = downsampled.GetValue();
            }
        }
        // The post sharpen (Resolution.Sharpness) on the resolved colour, outside the history.
        const int sharpness = m_Quality.As<int>( Common::Scalability::Parameter::UpscalerSharpness );
        if ( SharpenRuns( frame, sharpness ) )
        {
            const Common::ResultStr<RDG::TextureRef> sharpened =
                 m_Sharpen.AddPasses( graph, frame, resolvedColor, sharpness );
            if ( !sharpened )
                return withoutTemporal( sharpened.GetError() );
            resolvedColor = sharpened.GetValue();
        }
        // MR2: motion blur (UE PostProcessMotionBlur) after the resolve and before the overlays and the post
        // chain: Flatten -> TileMax -> NeighborMax -> Gather on the resolved (OutputExtent) colour, from the
        // render-extent velocity and depth. No nodes when Amount is 0, MotionBlurQuality is off or the frame has
        // no duration under a TargetFPS (MotionBlurRuns).
        // MR3: depth of field (UE Diaphragm DOF) after the resolve and before motion blur: Setup -> TileFlatten ->
        // TileDilate -> GatherForeground / GatherBackground -> Recombine on the resolved (OutputExtent) colour,
        // with the CoC from the render-extent scene depth. No nodes when the focal distance is 0,
        // DepthOfFieldQuality is off or the lens cannot focus there (DepthOfFieldRuns).
        if ( depthOfField )
        {
            const Common::ResultStr<RDG::TextureRef> defocused = m_DepthOfField->AddPasses(
                 graph, frame, m_DepthOfFieldSettings,
                 DepthOfFieldInputs{ .SceneColor = resolvedColor, .SceneDepth = inputs.SceneDepth } );
            if ( !defocused )
                return withoutTemporal( defocused.GetError() );
            resolvedColor = defocused.GetValue();
        }
        if ( motionBlur )
        {
            const Common::ResultStr<RDG::TextureRef> blurred =
                 m_MotionBlur->AddPasses( graph, frame, m_MotionBlurSettings,
                                          MotionBlurInputs{ .SceneColor = resolvedColor,
                                                            .SceneDepth = inputs.SceneDepth,
                                                            .Velocity   = inputs.Velocity } );
            if ( !blurred )
                return withoutTemporal( blurred.GetError() );
            resolvedColor = blurred.GetValue();
        }

        // THE OVERLAY TARGET SET (ViewTargetSet::Output): the resolved colour, and a velocity and a depth at the
        // output extent; "Scene: PopulateSceneDepth" fills the depth from the render-extent scene depth.
        OverlayTargets overlay;
        overlay.Color = resolvedColor;
        RDG::TextureDesc desc;
        desc.Size        = RDG::Extent3D{ frame.Split.Output.Width, frame.Split.Output.Height, 1 };
        overlay.Extent               = { frame.Split.Output.Width, frame.Split.Output.Height };
        desc.Format      = ViewTargetFormats::kVelocity;
        overlay.Velocity = graph.CreateTexture( desc, "Overlay.Velocity" );
        desc.Format          = ViewTargetFormats::kResponsiveAA;
        overlay.ResponsiveAA = graph.CreateTexture( desc, "Overlay.ResponsiveAA" );
        desc.Format                  = ViewTargetFormats::kThinGeometryCoverage;
        overlay.ThinGeometryCoverage = graph.CreateTexture( desc, "Overlay.ThinGeometryCoverage" );
        desc.Format      = ViewTargetFormats::kSceneDepth;
        overlay.Depth    = graph.CreateTexture( desc, "Overlay.SceneDepth" );
        const System::PopulateSceneDepthRenderer* populate = m_PopulateSceneDepth.get();
        graph.AddPass(
             "Scene: PopulateSceneDepth", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 populate->DeclareBindings( pass, inputs.SceneDepth );
                 pass.ColorTarget( 0, overlay.Velocity, RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) );
                 pass.DepthTarget( overlay.Depth, RDG::LoadOp::ClearDepth( Core::kDepthClear ), /*write*/ true );
             },
             [populate]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return populate->Record( context ); } );
        return overlay;
    }

    // The view reads the captures when its profile has them and its resolved reflection method is Captures or
    // above (ScreenSpace composes over them, UE's SSR-then-reflection-environment); Off reads the sky alone. The
    // scene asks before this frame's BeginScene, so a method change reaches the capture schedule one frame later.
    bool SceneRendererImpl::ReadsReflectionCaptures() const
    {
        // The profile admits captures for the view; the resolved method decides whether this view reflects them
        // (Off is the sky's environment only - ReflectionMethod). A path-traced view reads none: its reflections are
        // the tracer's own bounces (UE RenderPathTracing never samples a reflection capture), so it neither drives
        // the scene's captures nor holds a capture's start on their first fill (ReflectionCaptureRenderer::
        // FirstFillPending) - a fill its frame never measures (AddFrameReflectionCaptureUpdate is not on its path).
        return m_ViewProfile.ReflectionCaptures &&
               m_RenderMethods.Reflections.Effective != Common::Scalability::ReflectionMethod::Off &&
               !PathTraced( m_RenderMethods );
    }

    uint64_t SceneRendererImpl::GetEnvironmentIdentity()
    {
        return EnvironmentIdentity( GetEnvironment() );
    }

    std::shared_ptr<Image2D> SceneRendererImpl::GetSceneColorImage() const
    {
        return m_TargetFramebuffer ? m_TargetFramebuffer->GetColorAttachmentImage( 0 ) : nullptr;
    }

    std::shared_ptr<Image2D> SceneRendererImpl::GetHdrRenditionImage() const
    {
        const auto& it = m_Systems.Tonemap;
        if ( !it )
            return nullptr;
        return it->GetHdrRenditionImage();
    }

    void SceneRendererImpl::LogHdrRenditionPeak() const
    {
        // On an HDR output the captured PNG is the SDR rendition (Graphic::SetSdrCaptureRendition); the HDR
        // transform of the same frame is the tonemap's second target, and its peak is read here.
        if ( !SdrCaptureRenditionRequested() || !CurrentDisplayOutput().IsHDR() )
            return;
        const auto image = GetHdrRenditionImage();
        if ( !image )
        {
            LOG_ERROR( "[Display] the HDR output's capture has no HDR rendition (the view drew none): no peak" );
            return;
        }
        auto begun = image->BeginReadbackBytes();
        if ( !begun.IsSuccess() )
        {
            LOG_ERROR( "[Display] HDR rendition readback refused: {}", begun.GetError() );
            return;
        }
        Renderer::GetInstance().WaitDeviceIdle();
        const auto bytes = begun.GetValue()->ReadBytes();
        if ( !bytes.IsSuccess() )
        {
            LOG_ERROR( "[Display] HDR rendition readback failed: {}", bytes.GetError() );
            return;
        }
        const std::size_t pixels = static_cast<std::size_t>( image->GetWidth() ) * image->GetHeight();
        // The rendition holds SceneComposite's extended-sRGB encoding: the brightest code is the brightest light.
        const ScRGBPeak peak   = FindScRGBPeak( bytes.GetValue().data(), bytes.GetValue().size(), pixels );
        const float     linear = SrgbToLinearExtended( peak.Value );
        const float     paper  = CurrentDisplayOutput().PaperWhiteNits;
        LOG_INFO( "[Display] HDR rendition of the captured frame: peak {:.3f} x paper white ({:.0f} nits) at view "
                  "pixel ({}, {}) of {}x{}; headroom {:.3f}",
                  linear, linear * paper, peak.Pixel % image->GetWidth(), peak.Pixel / image->GetWidth(),
                  image->GetWidth(), image->GetHeight(), CurrentDisplayOutput().Headroom );
    }

    std::shared_ptr<Desert::Graphic::Framebuffer> SceneRendererImpl::GetDisplayFramebuffer() const
    {
        // The tonemap's output is the final image under every AA mode: FXAA and SMAA run before it, on the scene
        // colour at the render extent (AddFrameTemporal, GRASS-COVERAGE D9).
        if ( !m_Systems.Tonemap )
            return nullptr;
        return m_Systems.Tonemap->GetSystemFramebuffer();
    }

    const std::shared_ptr<Desert::Graphic::Image2D> SceneRendererImpl::GetFinalImage()
    {
        const std::shared_ptr<Framebuffer> display = GetDisplayFramebuffer();
        return display ? display->GetColorAttachmentImage() : nullptr;
    }

    void SceneRendererImpl::AddPointLight( const ShaderProtocols::PointLightPayload& pointLight,
                                           const LocalLightShadowSettings&           shadow,
                                           const System::LightFunctionProxy&         function )
    {
        m_PointLight.PointLights.push_back( pointLight );
        // The light's tile in this frame's light function atlas (-1 = none); the atlas slot is stamped before the
        // G-buffer, once the atlas has its size.
        m_PointLight.PointLights.back().LightFunctionTile =
             m_LightFunctions.Add( function, m_PointLight.PointLights.back() );
        // The IES profile's atlas: the collector named the row on its thread, the image is (re)built here, on
        // the main thread, so a profile added this frame shows this frame (Runtime::IesProfileService).
        if ( m_PointLight.PointLights.back().IesProfileRow >= 0 )
            m_PointLight.PointLights.back().IesAtlasTexture =
                 Runtime::ResourceRegistry::GetIesProfileService()->AtlasTexture();
        // A rect source integrates its specular against the GGX LTC tables (Mesh/RectLight.glslh), made on the
        // first rect light, here on the main thread (Runtime::RectLightLtcService).
        if ( m_PointLight.PointLights.back().RectHalfWidth > 0.0f )
            m_PointLight.PointLights.back().RectLtcTexture =
                 Runtime::ResourceRegistry::GetRectLightLtcService()->LtcTexture();
        m_PointLightShadows.push_back( shadow );
    }

    void SceneRendererImpl::AddDecal( const System::DecalProxy& decal )
    {
        m_Decals.Add( decal );
    }

    void SceneRendererImpl::AddSpotLight( const ShaderProtocols::SpotLightPayload& spotLight,
                                          const LocalLightShadowSettings&          shadow,
                                          const System::LightFunctionProxy&        function )
    {
        m_SpotLight.SpotLights.push_back( spotLight );
        m_SpotLight.SpotLights.back().LightFunctionTile =
             m_LightFunctions.Add( function, m_SpotLight.SpotLights.back() );
        // The IES profile's atlas: the collector named the row on its thread, the image is (re)built here, on
        // the main thread, so a profile added this frame shows this frame (Runtime::IesProfileService).
        if ( m_SpotLight.SpotLights.back().IesProfileRow >= 0 )
            m_SpotLight.SpotLights.back().IesAtlasTexture =
                 Runtime::ResourceRegistry::GetIesProfileService()->AtlasTexture();
        m_SpotLightShadows.push_back( shadow );
    }

    void SceneRendererImpl::AddHeterogeneousVolume( const HeterogeneousVolumeInstance& volume )
    {
        if ( m_HeterogeneousVolumes.capacity() < kHeterogeneousVolumeMaxVolumes )
            m_HeterogeneousVolumes.reserve( kHeterogeneousVolumeMaxVolumes );
        if ( m_HeterogeneousVolumes.size() < kHeterogeneousVolumeMaxVolumes )
            m_HeterogeneousVolumes.push_back( volume );
    }

    void SceneRendererImpl::AddLocalFogVolume( const LocalFogVolumeGpu& volume )
    {
        // Reserved once; the gatherer (HeightFogECSSystem) emits at most the cap, so the list never grows.
        if ( m_LocalFogVolumes.capacity() < kVolumetricFogMaxLocalVolumes )
            m_LocalFogVolumes.reserve( kVolumetricFogMaxLocalVolumes );
        if ( m_LocalFogVolumes.size() < kVolumetricFogMaxLocalVolumes )
            m_LocalFogVolumes.push_back( volume );
    }

    void SceneRendererImpl::TrackRenderSystem( const IRenderSystem* replaced, IRenderSystem* system ) noexcept
    {
        // Replacing a system keeps the place its predecessor held in the registration order: a pass re-registered
        // when a setting changes must not walk to the back of the queue and start drawing over neighbours it
        // used to draw under.
        const auto held = std::find( m_RenderSystemOrder.begin(), m_RenderSystemOrder.end(), replaced );
        if ( replaced != nullptr && held != m_RenderSystemOrder.end() )
        {
            *held = system;
            return;
        }
        m_RenderSystemOrder.push_back( system );
    }

    void SceneRendererImpl::SetHeightFog( bool present, const ECS::ExponentialHeightFogData& data,
                                          float fogHeightY )
    {
        m_Systems.HeightFog->SetFogSettings( present, data, fogHeightY );
        m_Systems.VolumetricFog->SetFogSettings( present, data, fogHeightY );
    }

    void SceneRendererImpl::SetVolumetricClouds( bool present, const ECS::VolumetricCloudData& data,
                                                 const glm::vec3& windOffset, const glm::vec3& windDirection,
                                                 const std::vector<HeroCloudInstance>& heroClouds )
    {
        m_Systems.VolumetricCloud->SetCloudSettings(
             present && m_ViewProfile.VolumetricClouds, data, windOffset, windDirection, m_CloudQuality,
             m_CloudFootprintSteps, m_CloudLightLocalSamples,
             heroClouds ); // a profile without clouds never allocates their targets
    }

    SceneResources::ContactShadowSettings SceneRendererImpl::GetContactShadowSettings( const ViewFrame& frame,
                                                                                       bool hasOpaqueDepth ) const
    {
        // The projection's [1][1] is 1 / tan(fovY / 2), signed by the Y flip. The view's PostProcess Contact
        // Shadows (m_RenderMethods.ContactShadows) gates the march for every light, as UE's r.ContactShadows does;
        // each light's ContactShadowLength then says how far it reaches (0 = none). The march's start cycles on the
        // view's noise frame: 0 for a view without temporal history (SceneResources::ViewNoiseFrame).
        return SceneResources::ContactShadowSettings{
             .Steps                  = hasOpaqueDepth && m_RenderMethods.ContactShadows ? m_ContactShadowSteps : 0,
             .TanHalfFovY            = 1.0f / std::max( std::abs( frame.Projection[1][1] ), 1e-6f ),
             .DitherFrame            = static_cast<uint32_t>( SceneResources::ViewNoiseFrame( frame ) ),
             .SunLength              = m_SunContactShadowLength,
             .SunInWorldSpace        = m_SunContactShadowLengthInWorldSpace,
             .SunCastingIntensity    = m_SunContactShadowCastingIntensity,
             .SunNonCastingIntensity = m_SunContactShadowNonCastingIntensity };
    }

    SceneResources::ShadowFilterSettings SceneRendererImpl::GetShadowFilterSettings() const
    {
        // The hand-over to the distance-field mask: the same predicate the frame records the pass by (a renderer
        // latched failed records none, binds System.White and hands over nothing).
        SceneResources::ShadowFilterSettings filter = m_ShadowFilter;
        filter.DistanceField                        = DistanceFieldShadowRuns() && !m_DistanceFieldShadowFailed;
        return filter;
    }

    CloudShadowInput SceneRendererImpl::GetCloudShadowInput() const
    {
        CloudShadowInput cloudShadow;

        // `find` rather than `operator[]`: this is a const observer and must not insert an empty system
        // into the map on the way to answering "is there one".
        const auto& it = m_Systems.VolumetricCloud;
        if ( !it )
            return cloudShadow;

        auto* clouds = it.get();
        if ( !clouds || !clouds->HasShadowMap() )
            return cloudShadow;

        const CloudShadowMapView& view = clouds->GetShadowMapView();

        cloudShadow.HasMap     = clouds->GetShadowMap() != nullptr;
        cloudShadow.WorldToMap = view.WorldToMap;
        cloudShadow.FarDepthKm = view.FarDepthKm;
        cloudShadow.Strength   = clouds->GetShadowStrength();
        // FROM THE VIEW AND NOT FROM THE CONSTANT, because the quality tier scales the map's extent and
        // the fade is a fixed WORLD width across it — a consumer reading a fixed UV would put the
        // gradient in the wrong place on every tier but one.
        cloudShadow.BorderFadeUv  = view.BorderFadeUv;
        cloudShadow.Enabled       = true;
        cloudShadow.MapGeneration = clouds->GetShadowMapContentGeneration();
        return cloudShadow;
    }

} // namespace Desert::Graphic