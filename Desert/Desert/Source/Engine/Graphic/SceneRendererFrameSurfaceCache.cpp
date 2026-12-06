// SceneRenderer's surface-cache node (GI-SURFACE-CACHE-2, GI-CARD-LOOKUP): the Lumen scene update, the card
// capture through the G-buffer view pass, the copy into the atlas, the direct lighting of the cards - in the lit
// frame, before the traced GI whose hits read it (GIHitRadiance) - and the three view modes that show it.
#include <Common/Core/DevInstruments.hpp>
#include <Engine/Assets/MeshCardRepresentation.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Core/Projection.hpp>
#include <Engine/Graphic/GlobalIllumination/SurfaceCacheRenderer.hpp>
#include <Engine/Graphic/Materials/Deferred/MaterialDeferredLighting.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/SceneRendererImpl.hpp>
#include <Engine/Graphic/RDG/GpuStat.hpp>
#include <Engine/Graphic/SceneRendererFrame.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/MeshRenderer.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Graphic/ViewTargetLayouts.hpp>

#include <algorithm>
#include <format>
#include <span>
#include <unordered_map>
#include <vector>

namespace Desert::Graphic
{
    bool SceneRendererImpl::SurfaceCacheRuns() const
    {
        // A reflection capture's face view runs no surface cache under any mode (its profile has no GI and no
        // traced reflections; the scene's cache is the viewports' to bring up).
        if ( m_ViewProfile.SceneCapture )
            return false;
        if ( m_RenderPath != Core::RenderPath::Deferred )
            return false;
        // The GI's cards only where the view runs the GI (RadianceCacheRuns asks the same of its profile): a
        // capture's six face views carry the scene's GI method but not the GI, and each brought up its own cards
        // and their global distance field (384 MiB apiece) - 7 fields for one capture, past 6 GB on Starter
        // (REFL-CAPTURE-NORM).
        if ( ( m_GIPipeline.SurfaceCache && m_ViewProfile.GlobalIllumination ) || ReflectionsTraced() )
            return true;
#if DESERT_DEV_INSTRUMENTS
        // Its views bring it up on their own (and light its cards) under any GI method.
        return IsSurfaceCacheView( m_DebugView.DeferredDebug );
#else
        return false;
#endif // DESERT_DEV_INSTRUMENTS
    }

    std::span<const GlobalIllumination::LocalLighting> SceneRendererImpl::GatherFrameLocalLighting()
    {
        // The lights as the surface cache's direct lighting reads them (PointLightsUB / SpotLightsUB: colour
        // times intensity over the range), each named by its kind and its SourceId (m_*LightShadows, index for
        // index; a light with none is SourceId 0, matched by order among those).
        m_FrameLocalLighting.clear();
        m_FrameLocalLighting.reserve( m_PointLight.PointLights.size() + m_SpotLight.SpotLights.size() );
        const auto sourceOf = []( const std::vector<LocalLightShadowSettings>& shadows, const size_t index )
        { return index < shadows.size() ? static_cast<uint64_t>( shadows[index].SourceId ) : 0ull; };
        for ( size_t i = 0; i < m_PointLight.PointLights.size(); ++i )
        {
            const ShaderProtocols::PointLightPayload& light = m_PointLight.PointLights[i];
            m_FrameLocalLighting.push_back( GlobalIllumination::LocalLighting{
                 .Key               = GlobalIllumination::kLocalLightingPoint | sourceOf( m_PointLightShadows, i ),
                 .PositionRange     = glm::vec4( light.Position, light.Radius ),
                 .Radiance          = glm::vec4( light.Color * light.Intensity, 0.0f ),
                 .DirectionCosOuter = glm::vec4( 0.0f, 0.0f, 0.0f, -1.0f ) } );
        }
        for ( size_t i = 0; i < m_SpotLight.SpotLights.size(); ++i )
        {
            const ShaderProtocols::SpotLightPayload& light = m_SpotLight.SpotLights[i];
            m_FrameLocalLighting.push_back( GlobalIllumination::LocalLighting{
                 .Key               = GlobalIllumination::kLocalLightingSpot | sourceOf( m_SpotLightShadows, i ),
                 .PositionRange     = glm::vec4( light.Position, light.Range ),
                 .Radiance          = glm::vec4( light.Color * light.Intensity, 0.0f ),
                 .DirectionCosOuter = glm::vec4( light.Direction, light.CosOuter ) } );
        }
        std::sort( m_FrameLocalLighting.begin(), m_FrameLocalLighting.end(),
                   []( const GlobalIllumination::LocalLighting& a, const GlobalIllumination::LocalLighting& b )
                   { return a.Key < b.Key; } );
        return m_FrameLocalLighting;
    }

    // A capture face never sees the scene's surface cache: it is raised by the viewports, and a baked capture
    // must not depend on whether one is open.
    SurfaceCache::SurfaceCacheRenderer* SceneRendererImpl::ReadSurfaceCache() const
    {
        const SurfaceCache::SurfaceCacheRenderer* const cache = BoundSurfaceCache();
        return cache != nullptr && cache->IsInitialized() ? m_FrameSurfaceCache : nullptr;
    }

    SurfaceCache::SurfaceCacheRenderer* SceneRendererImpl::BoundSurfaceCache() const
    {
        return m_ViewProfile.SceneCapture ? nullptr : m_FrameSurfaceCache;
    }

    const SurfaceCache::SurfaceCacheRenderer::FrameViews* SceneRendererImpl::SurfaceCacheFrameViews() const
    {
        const SurfaceCache::SurfaceCacheRenderer* const cache = BoundSurfaceCache();
        return cache != nullptr ? cache->ViewsOf( Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() )
                                : nullptr;
    }

    GlobalIllumination::Pipeline SceneRendererImpl::SurfaceCacheTracer() const
    {
        // THE CACHE'S, NOT THE VIEW'S: one scene's cards are lit once per frame for every view, with the tracer the
        // cache's owner resolved from the scene (SurfaceCacheRenderer::BeginFrame). Untraced (nothing to walk)
        // when the owner stated no views this frame - AddFrameSurfaceCache refuses that frame by name.
        const SurfaceCache::SurfaceCacheRenderer::FrameViews* const views = SurfaceCacheFrameViews();
        return views != nullptr ? views->Tracer : GlobalIllumination::Pipeline{};
    }

    bool SceneRendererImpl::SurfaceCacheUpdateTracesRayQuery() const
    {
        if ( !SurfaceCacheRuns() )
            return false;
        const SurfaceCache::SurfaceCacheRenderer* const cache = BoundSurfaceCache();
        if ( cache == nullptr ||
             cache->UpdatedIn( Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() ) )
            return false;
        const GlobalIllumination::Pipeline tracer = SurfaceCacheTracer();
        return tracer.Traced && tracer.Tracer == GlobalIllumination::Tracer::HardwareRayQuery;
    }

    GlobalIllumination::TracerFrame
    SceneRendererImpl::MakeTracerFrame( RDG::Builder& graph, const FrameTextures& textures,
                                        const GlobalIllumination::Pipeline& pipeline )
    {
        const FrameTransients&          t = textures.Transients;
        GlobalIllumination::TracerFrame tracer{ .Pipeline                      = pipeline,
                                                .GlobalDistanceField           = t.GlobalDistanceField,
                                                .GlobalDistanceFieldObjectGrid = t.GlobalDistanceFieldObjectGrid,
                                                .GlobalDistanceFieldVoxelLighting =
                                                     t.GlobalDistanceFieldVoxelLighting,
                                                .MeshDistanceFields = t.MeshDistanceFields };
        // The software walk's clipmap and near-field grid placement is its own record ("GITracerSoftwareUB").
        if ( GlobalIllumination::TracerReadsGlobalDistanceField( pipeline ) )
        {
            const GlobalIllumination::TracerSoftwarePayload payload{
                 .GlobalDistanceFieldLevels      = t.GlobalDistanceFieldLevels,
                 .MeshSDFGrid                    = t.MeshDistanceFields.NearFieldGridPlacement,
                 .GlobalDistanceFieldOccupiedBox = t.GlobalDistanceFieldOccupiedBox,
                 .GlobalDistanceFieldCeiling     = t.GlobalDistanceFieldCeiling != nullptr
                                                       ? *t.GlobalDistanceFieldCeiling
                                                       : DistanceField::GlobalDistanceFieldCeiling{} };
            tracer.GlobalDistanceFieldLevels =
                 graph.CreateBuffer( RDG::BufferDesc{ sizeof( payload ) }, "GI.Tracer.GlobalDistanceFieldLevels" );
            graph.QueueBufferUpload( tracer.GlobalDistanceFieldLevels, std::as_bytes( std::span( &payload, 1 ) ) );
        }
        // The ray-query walk's own records: this frame's TLAS and its segment records (RT-SCENE / RT-SHADOWS), and
        // the instance -> surface cache row table. Left invalid when the TLAS was not built: TracerFrameMissing
        // names it, the consumer refuses the frame.
        if ( pipeline.Traced && pipeline.Tracer == GlobalIllumination::Tracer::HardwareRayQuery )
        {
            const RayTracing::RayTracingSceneFrame& scene = m_RayTracingScene.GetFrame();
            if ( scene.Built )
            {
                tracer.Tlas                     = scene.Tlas;
                tracer.Metadata                 = scene.Metadata;
                tracer.InstanceSurfaceCacheRows = AddFrameInstanceSurfaceCacheRows( graph );
            }
        }
        return tracer;
    }

    RDG::BufferRef SceneRendererImpl::AddFrameInstanceSurfaceCacheRows( RDG::Builder& graph )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::GlobalIllumination );
        if ( m_TracedFrameShared.InstanceSurfaceCacheRows.IsValid() )
            return m_TracedFrameShared.InstanceSurfaceCacheRows;
        SurfaceCache::SurfaceCacheRenderer* const cache = ReadSurfaceCache();
        if ( cache == nullptr || !m_RayTracingScene.GetFrame().Built )
            return {};
        // UE GetMeshCardsIndexFromSceneInstanceIndex: a hit's scene instance -> its cards. Here the TLAS custom
        // index is the primitive's GPU-scene row (RayTracingInstance::CustomIndex), and the surface cache knows
        // an instance by its placement (mesh, world: SurfaceCacheScene::PlacementKey) - the key the global
        // distance field's object grid uses for the same rows. A row with no surface cache instance (a skinned
        // mesh, a landscape tile, a mesh the cache does not hold) reads kNoInstance: the hit is lit in place.
        const std::unordered_map<uint64_t, uint32_t>           rows = cache->GetScene().RowsByPlacement();
        const std::span<const RayTracing::RayTracingPrimitive> primitives = m_RayTracingScene.GetPrimitives();
        uint32_t                                               count      = 1u; // a graph buffer cannot be empty
        // A primitive with no GPU-scene row (kNoGpuSceneRow: the GPU-instanced grass) has no entry: its hits read
        // past the table, GI_NO_INSTANCE.
        for ( const RayTracing::RayTracingPrimitive& primitive : primitives )
            if ( primitive.GpuSceneRow <= RayTracing::kMaxGpuSceneRow )
                count = std::max( count, primitive.GpuSceneRow + 1u );
        std::vector<uint32_t> table( count, SurfaceCache::kNoInstance );
        for ( const RayTracing::RayTracingPrimitive& primitive : primitives )
        {
            if ( primitive.SourceMesh == nullptr || primitive.GpuSceneRow > RayTracing::kMaxGpuSceneRow )
                continue;
            const auto it = rows.find(
                 SurfaceCache::SurfaceCacheScene::PlacementKey( primitive.SourceMesh, primitive.World ) );
            if ( it != rows.end() )
                table[primitive.GpuSceneRow] = it->second;
        }
        const RDG::BufferRef buffer = graph.CreateBuffer( RDG::BufferDesc{ table.size() * sizeof( uint32_t ) },
                                                          "GI.Tracer.InstanceSurfaceCacheRows" );
        graph.QueueBufferUpload( buffer, std::as_bytes( std::span<const uint32_t>( table ) ) );
        m_TracedFrameShared.InstanceSurfaceCacheRows = buffer;
        return buffer;
    }

    void SceneRendererImpl::AddFrameSurfaceCache( RDG::Builder& graph, FrameTextures& textures,
                                                  const ViewFrame& frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::GlobalIllumination );
        m_SurfaceCacheFrame.reset();
        if ( !SurfaceCacheRuns() )
            return;
        const auto& it = m_Systems.Mesh;
        auto* const meshRenderer =
             it.get();
        if ( meshRenderer == nullptr )
        {
            LOG_ERROR( "[SceneRenderer] Surface Cache: no MeshSystem" );
            return;
        }
        // The cache this view reads: its scene's (Graphic::SceneRenderState::GetSurfaceCache, one for every view of
        // the scene: UE's Lumen scene is FScene's); initialised by the first view that brings it up.
        SurfaceCache::SurfaceCacheRenderer* const cache = BoundSurfaceCache();
        if ( cache == nullptr )
        {
            LOG_ERROR( "[SceneRenderer] Surface Cache: no scene bound (AddFrameSurfaceCache outside BeginScene)" );
            return;
        }
        const uint64_t engineFrame = Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
        // The frame's views, budget and card tracer: the cache owner's (Scene::OnUpdate, a reflection capture),
        // stated before the frame's first view opened.
        const SurfaceCache::SurfaceCacheRenderer::FrameViews* const frameViews = cache->ViewsOf( engineFrame );
        if ( frameViews == nullptr )
        {
            LOG_ERROR( "[SceneRenderer] Surface Cache: its owner stated no views for frame {} "
                       "(SurfaceCacheRenderer::BeginFrame)",
                       engineFrame );
            return;
        }
        // THE FRAME'S FIRST VIEW UPDATES THE CACHE (SurfaceCacheRenderer::UpdateScene) from what the owner stated
        // for every view (its origins, budget and card tracer); a later view of the same frame reads that update
        // and records nothing that writes the atlases, so it neither re-cuts the budget nor asks for the program.
        const bool updatesCache = !cache->UpdatedIn( engineFrame );
        if ( !cache->IsInitialized() )
        {
            if ( const auto initialized = cache->Initialize(); !initialized )
            {
                // The cards light every traced GI method's hits and the traced reflections' hits.
                RefuseProgramMethods( GlobalIllumination::kCacheGIMethods, "SurfaceCache",
                                      initialized.GetError() );
                RefuseProgramMethods( kTracedReflectionMethods, "SurfaceCache", initialized.GetError() );
                return;
            }
        }
        // The cards' direct lighting for this frame's tracer (its shadow rays), asked before anything is
        // recorded. The hardware permutation serves HardwareTraced GI alone: refused, GI walks down to the
        // software tracer and the cards are relit by it. The software permutation lights the cards for every
        // other reader - the software-traced GI methods and, whenever GI is not hardware traced, the traced
        // reflections' hits (SurfaceCacheTracer) - so it refuses those too.
        if ( updatesCache )
        {
            const GlobalIllumination::Pipeline cardTracer = frameViews->Tracer;
            // The cards are lit through the local shadows this view built: its frame's one page decision
            // (LocalLightsReadVirtualPages) picks the lighting program, so the program and the view's pages agree.
            if ( const auto program = cache->EnsureLightingProgram( cardTracer, LocalLightsReadVirtualPages(),
                                                                    m_SurfaceCacheAsyncRadiosity );
                 !program )
            {
                // The cache resolves its next tracer without it; the view lowers its own GI off it.
                cache->RefuseLightingTracer( cardTracer, program.GetError() );
                RefuseProgramMethods( GlobalIllumination::TraceProgramGIMethods( cardTracer, false ),
                                      "SurfaceCacheDirectLighting", program.GetError() );
                if ( cardTracer.Tracer != GlobalIllumination::Tracer::HardwareRayQuery )
                    RefuseProgramMethods( kTracedReflectionMethods, "SurfaceCacheDirectLighting",
                                          program.GetError() );
                return;
            }
            // The machine's budget (Scalability GlobalIllumination group, stated with the frame's views), every
            // frame: a quality change re-cuts it.
            if ( const auto configured = cache->Configure( frameViews->Budget ); !configured )
            {
                LOG_ERROR( "[SceneRenderer] Surface Cache: {}", configured.GetError() );
                return;
            }
        }

        // THE LUMEN SCENE: every static, instanced, generic and skinned mesh of the frame with cards, whole - the
        // cache holds what is off-screen too (a traced ray leaves the frustum), seen from every view of the frame.
        // Updated at most once per engine frame (SurfaceCacheRenderer::UpdateScene): a cache another view
        // already updated this frame is read - its records uploaded into this graph, its atlases imported - and
        // nothing that writes the atlases (capture, copy, direct and indirect lighting) is recorded again.
        std::vector<SurfaceCache::SceneGroup> groups;
        meshRenderer->GatherSurfaceCacheInstances( groups );
        // The traces' seeds are the updating view's noise frame (ViewFrame::NoiseIndex, ungated: the cache filters its
        // own history, so a view without temporal AA still walks its seeds), never the clock.
        auto update = cache->UpdateScene( groups, engineFrame,
                                          static_cast<uint32_t>( frame.NoiseIndex & 0xFFFFFFFFu ),
                                          GetFrameLightingHistoryKey(), GatherFrameLocalLighting(),
                                          frame.HistoryReset == HistoryResetReason::CameraCut );
        if ( !update )
        {
            LOG_ERROR( "[SceneRenderer] Surface Cache: {}", update.GetError() );
            return;
        }
        SurfaceCache::SurfaceCacheRenderer::SceneUpdate taken   = update.ExtractValue();
        const bool                                      updated = taken.Updated;
        SurfaceCache::SceneFrame                        scene   = std::move( taken.Scene );

        const auto import = [&textures]( const std::shared_ptr<Image>& image, const std::string_view name )
        { return textures.Import( image, name ); };

        // THE CAPTURE: the cards picked this frame, each drawn by MeshRenderer into its rectangle of the capture
        // atlas through its surface's own view-pass G-buffer cell (albedo, normal, emissive; reversed-Z depth
        // cleared to 0).
        if ( updated && !scene.Captures.empty() )
        {
            const std::string passName =
                 std::format( "SurfaceCache: Card Capture ({} cards)", scene.Captures.size() );
            const auto targets =
                 TargetsOf( textures, cache->GetCaptureBuffer(), "SurfaceCacheCapture", passName );
            if ( !targets || targets->Colors.size() < 4 || !targets->Depth.IsValid() )
            {
                LOG_ERROR( "[SceneRenderer] Surface Cache: the capture atlas cannot be declared" );
                return;
            }
            const std::vector<SurfaceCache::CardCapture>& captures = scene.Captures;
            // The G-buffer layout's velocity and thin-geometry-coverage slots: written by the cell (its pipeline is
            // built against GBufferLayout's six colours), read by nobody here.
            RDG::TextureDesc velocityDesc;
            velocityDesc.Size              = { SurfaceCache::SurfaceCacheRenderer::kCaptureAtlasSize,
                                               SurfaceCache::SurfaceCacheRenderer::kCaptureAtlasSize, 1 };
            velocityDesc.Format            = ViewTargetFormats::kVelocity;
            const RDG::TextureRef velocity = graph.CreateTexture( velocityDesc, "SurfaceCacheCapture.Velocity" );
            RDG::TextureDesc coverageDesc  = velocityDesc;
            coverageDesc.Format            = ViewTargetFormats::kThinGeometryCoverage;
            const RDG::TextureRef coverage =
                 graph.CreateTexture( coverageDesc, "SurfaceCacheCapture.ThinGeometryCoverage" );
            // The cell's one scene input (the rain occlusion map of the wetness), as the scene's G-buffer pass.
            // A card is captured in the atlas's own space: the view's DBuffer (screen-space, this frame's
            // decals) must not land on it by atlas coordinates. System.Black = no DBuffer: the cell skips the read
            // (Common/DBuffer.glslh DesertViewHasDBuffer; UE: captures never apply decals).
            SceneViewInputs captureView = SceneViewInputsOf( textures.GraphRefs() );
            captureView.DBufferA        = textures.GraphRefs().System.Black;
            captureView.DBufferB        = textures.GraphRefs().System.Black;
            captureView.DBufferC        = textures.GraphRefs().System.Black;
            graph.AddPass(
                 passName, RDG::PassFlags::Raster | RDG::PassFlags::NeverCull,
                 [&]( RDG::PassBuilder& pass )
                 {
                     meshRenderer->DeclareCardCaptureDraws( pass, captures, captureView );
                     // An invalid colour is the unused shading-word slot: no target.
                     for ( uint32_t slot = 0; slot < targets->Colors.size(); ++slot )
                         if ( targets->Colors[slot].IsValid() )
                             pass.ColorTarget( slot, targets->Colors[slot],
                                               RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) );
                     pass.ColorTarget( kGBufferVelocitySlot, velocity,
                                       RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) );
                     pass.ColorTarget( kGBufferThinGeometryCoverageSlot, coverage,
                                       RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) );
                     pass.DepthTarget( targets->Depth, RDG::LoadOp::ClearDepth( Core::kDepthClear ), true );
                 },
                 [meshRenderer]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshRenderer->RenderCardCaptureManual( context ); } );
            if ( !targets->Colors[2].IsValid() )
            {
                LOG_ERROR( "[SceneRenderer] Surface Cache: the capture atlas has no shading word (the subsurface "
                           "colour of a card)" );
                return;
            }
            const SurfaceCache::SurfaceCacheRenderer::CaptureTextures capture{ .Albedo      = targets->Colors[0],
                                                                               .Normal      = targets->Colors[1],
                                                                               .ShadingWord = targets->Colors[2],
                                                                               .Emissive    = targets->Colors[3],
                                                                               .Depth       = targets->Depth };
            if ( const auto copied = cache->AddCopyPass( graph, import, capture, scene ); !copied )
            {
                LOG_ERROR( "[SceneRenderer] Surface Cache: {}", copied.GetError() );
                return;
            }
        }

        // THE DIRECT LIGHTING (UE LumenSceneDirectLighting): the frame's relit pages, lit by exactly what the
        // deferred composite read this frame - its scene view inputs (cascades, cloud map, local shadow atlas),
        // the view's light buffers (AddFrameLightGrid), the composite's ShadowUB and cloud values, the frame sun.
        auto uploaded = cache->UploadRecords( graph, scene );
        if ( !uploaded )
        {
            LOG_ERROR( "[SceneRenderer] Surface Cache: {}", uploaded.GetError() );
            return;
        }
        SurfaceCache::SurfaceCacheRenderer::FrameBuffers records = uploaded.ExtractValue();
        // GPU-GI-CRITPATH: on the async path the direct lighting, the radiosity trace and the integration run over
        // one list of the relit pages' lighting tiles (UE LumenSceneDirectLighting's card tiles), listed here.
        if ( updated && m_SurfaceCacheAsyncRadiosity )
            if ( const auto tiles = cache->AddLightingTilesPass( graph, import, scene, records ); !tiles )
            {
                LOG_ERROR( "[SceneRenderer] Surface Cache: {}", tiles.GetError() );
                return;
            }
        // The scene's one emissive triangle list (the path tracer's, built from the scene's meshes), once per graph:
        // the cards' direct lighting samples it when this view updates them, and the radiance cache's probes read it
        // from the record in every view (GI-TEMPORAL2 D4, RadianceCacheUpdateInputs::Emissive).
        auto emissiveList = AddFrameEmissiveLights( graph );
        if ( !emissiveList )
        {
            LOG_ERROR( "[SceneRenderer] Surface Cache: the emissive lights: {}", emissiveList.GetError() );
            return;
        }
        const RayTracing::EmissiveLightsFrame emissive = emissiveList.GetValue();
        if ( updated )
        {
            const FrameGraphRefs                                     refs = textures.GraphRefs();
            SurfaceCache::SurfaceCacheRenderer::DirectLightingInputs lighting;
            lighting.View   = SceneViewInputsOf( refs );
            lighting.Lights = refs.Transients.Lights;
            // The card texels read every directional light's cascades (the cascade arm): under a screen-mask
            // sun with no cascade reader this frame the sun's slot publishes no cascade (DropDirectionalShadow;
            // with no other slot casting, the view's cascades are the far-plane stand-in, AddFrameNoSunCascades)
            // and the tracer's rays shadow the cards; the moon's slot keeps its cascades.
            DeferredShadowInput shadow;
            shadow.Sun = DeferredCascadeShadow{ .Lights = meshRenderer->DirectionalShadows() };
            // A card texel has no screen depth to march: the block states the view's contact settings with no
            // steps (GetContactShadowSettings), so the cache reads the same ShadowUB layout with the march off.
            shadow.Contact      = GetContactShadowSettings( frame, false );
            shadow.Filter       = GetShadowFilterSettings();
            lighting.Shadow     = PackDeferredShadow( shadow );
            lighting.Cloud      = CloudShadowPackUniforms( GetCloudShadowInput() );
            const FrameSun sun  = GetFrameSun();
            lighting.LightDir   = sun.Direction;
            lighting.LightColor = sun.ColorIntensity;
            // Atmosphere light 1 (the moon), lit as the deferred composite lights it: its own cascades.
            const FrameSun light1 = GetFrameLight1();
            lighting.Light1Dir    = light1.Direction;
            lighting.Light1Color  = light1.ColorIntensity;
            // The shadow rays of the texels the view's maps do not hold: the active GI tracer's visibility.
            lighting.Tracer = MakeTracerFrame( graph, textures, SurfaceCacheTracer() );
            // The emissive surfaces as lights (GI-EMISSIVE-LIGHTS): either tracer's program samples the list.
            lighting.Emissive = emissive;
            // The traced GI relights the pages' indirect term after its radiance cache update (AddFrameTracedGI).
            lighting.IndirectLighting = RadianceCacheRuns();
            lighting.VirtualLocalShadows = LocalLightsReadVirtualPages();
            lighting.Async               = m_SurfaceCacheAsyncRadiosity;
            if ( const auto lit = cache->AddDirectLightingPass( graph, import, scene, records, lighting );
                 !lit )
            {
                LOG_ERROR( "[SceneRenderer] Surface Cache: {}", lit.GetError() );
                return;
            }
        }

        // Said when the scene settles or grows, not per frame.
        const SurfaceCache::SceneRecords& sceneRecords = *scene.Records;
        const uint64_t census = ( static_cast<uint64_t>( sceneRecords.Cards.size() ) << 32 ) | sceneRecords.CapturedCards;
        if ( scene.Captures.empty() && census != m_SurfaceCacheLoggedCensus )
        {
            m_SurfaceCacheLoggedCensus = census;
            LOG_INFO( "[SurfaceCache] settled: {} instance(s), {} card(s), {} resident, {} captured, {} at high "
                      "resolution, {} page(s)",
                      sceneRecords.MeshCards.size(), sceneRecords.Cards.size(), sceneRecords.ResidentCards, sceneRecords.CapturedCards,
                      sceneRecords.HighResCards, sceneRecords.Pages.size() );
            // The card build's coverage report over the meshes loaded so far (MeshCardRepresentation.hpp).
            LOG_INFO( "[SurfaceCache] card coverage: {}",
                      Assets::FormatMeshCardsCoverage( Assets::MeshCardsCoverageSummary(), 12 ) );
            if ( scene.MissingMinimumCards != 0 )
            {
                LOG_WARN(
                     "[SurfaceCache] the atlas cannot hold the smallest resolution of {} of {} card(s): raise "
                     "GlobalIllumination.SurfaceCacheAtlasSize of this quality; their hits are lit in place",
                     scene.MissingMinimumCards, sceneRecords.Cards.size() );
            }
        }

        SurfaceCacheFrameRecord record;
        record.Scene   = std::move( scene );
        record.Buffers = records;
        record.Hits    = cache->HitReads( import, records );
        record.Updated = updated;
        // What the radiance cache's probe hits take their emission from (GI_HIT_EXCLUDES_EMISSION): the list, and
        // the cards' Emissive layer a card hit subtracts (the atlas layer "SurfaceCache.Emissive").
        record.Emissive      = emissive;
        record.EmissiveLayer = cache->EmissiveLayer( import );
        m_SurfaceCacheFrame.emplace( std::move( record ) );
    }

#if DESERT_DEV_INSTRUMENTS
    void SceneRendererImpl::AddFrameSurfaceCacheView( RDG::Builder& graph, FrameTextures& textures,
                                                      const ViewFrame& frame, const RDG::TextureRef target )
    {
        const DeferredDebugMode mode      = m_DebugView.DeferredDebug;
        const bool              atlasView = mode == DeferredDebugMode::SurfaceCacheAtlas;
        const auto              layer     = SurfaceCacheSceneViewLayer( mode );
        // Like the G-buffer view modes, Deferred only: on Forward the mode draws the lit frame.
        if ( ( !atlasView && !layer ) || m_RenderPath != Core::RenderPath::Deferred )
            return;
        SurfaceCache::SurfaceCacheRenderer* const cache = ReadSurfaceCache();
        if ( cache == nullptr || !m_SurfaceCacheFrame || !target.IsValid() )
        {
            LOG_ERROR( "[SceneRenderer] Debug: Surface Cache not drawn: {}",
                       !target.IsValid() ? "the frame has no post input"
                                         : "the surface cache was not brought up this frame" );
            return;
        }
        const auto import = [&textures]( const std::shared_ptr<Image>& image, const std::string_view name )
        { return textures.Import( image, name ); };
        const SurfaceCacheFrameRecord& record = *m_SurfaceCacheFrame;
        const auto                     drawn =
             atlasView ? cache->AddAtlasViewPass( graph, import, target )
                       : cache->AddSceneViewPass( graph, import, target, record.Scene, record.Buffers, *layer,
                                                  frame.ViewProjection, frame.CameraPosition, frame.PreExposure );
        if ( !drawn )
            LOG_ERROR( "[SceneRenderer] Debug: Surface Cache: {}", drawn.GetError() );
        // The record's graph buffers die with this graph.
        m_SurfaceCacheFrame.reset();
    }
#endif // DESERT_DEV_INSTRUMENTS

    Common::BoolResultStr SceneRendererImpl::AddFrameRadianceCacheFinish( RDG::Builder&         graph,
                                                                          FrameTextures&        textures,
                                                                          const TracedGIUpdate& update )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::GlobalIllumination );
        // An update after its readers (FPS-ASYNC-WAIT) is filtered by AddFrameRadianceCacheDeferredUpdate; the
        // radiosity below reads the cache as the last update left it, like every other reader of this frame.
        if ( !update.UpdateAfterReaders )
            if ( const auto filtered = m_RadianceCache->AddFilterPass( graph ); !filtered )
                return filtered;
        const GlobalIllumination::RadianceCacheUpdateInputs& inputs = update.Inputs;
        const auto import = [&textures]( const std::shared_ptr<Image>& image, const std::string_view name )
        { return textures.Import( image, name ); };
        // The cards' radiosity (UE LumenRadiosity, this frame's tracer): the frame's relit pages - by the view
        // that updated the cache this frame (a lent cache already updated this frame is read, not relit).
        SurfaceCache::SurfaceCacheRenderer* const surfaceCache = ReadSurfaceCache();
        if ( surfaceCache != nullptr && m_SurfaceCacheFrame && m_SurfaceCacheFrame->Updated )
        {
            const GlobalIllumination::RadianceCacheFrame& rc = update.Cache;
            if ( const auto lit = surfaceCache->AddIndirectLightingPass(
                      graph, import, m_SurfaceCacheFrame->Scene, m_SurfaceCacheFrame->Buffers,
                      { .Params          = rc.Params,
                        .Indirection     = rc.Indirection,
                        .Probes          = rc.Probes,
                        .Irradiance      = rc.Irradiance,
                        .Depth           = rc.Depth,
                        .Tracer          = inputs.Tracer,
                        .Hits            = inputs.SurfaceCache,
                        .GIFrame         = inputs.GIFrame,
                        .PointLights     = inputs.PointLights,
                        .SpotLights      = inputs.SpotLights,
                        .LightFunctionAtlas = inputs.LightFunctionAtlas,
                        .WorldGridParams = inputs.WorldGridParams,
                        .WorldGridCells  = inputs.WorldGridCells,
                        .EnvSpecular     = inputs.EnvSpecular,
                        .GBufferDepth    = inputs.GBufferDepth,
                        .GBufferA        = inputs.GBufferA,
                        .GBufferEmissive = inputs.GBufferEmissive,
                        .GBufferShadingWord = inputs.GBufferShadingWord,
                        .Async           = m_SurfaceCacheAsyncRadiosity } );
                 !lit )
            {
                if ( m_TracedGICardLightingRefusal.Claim( lit.GetError() ) )
                    LOG_ERROR( "[SceneRenderer] Surface Cache: {}", lit.GetError() );
            }
            else
                m_TracedGICardLightingRefusal.Clear();
        }
        return BOOLSUCCESS;
    }

    void SceneRendererImpl::AddFrameRadianceCacheDeferredUpdate( RDG::Builder& graph, FrameTextures& textures )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::GlobalIllumination );
        std::optional<TracedGIUpdate> update = std::move( m_FrameRadianceCacheUpdate );
        m_FrameRadianceCacheUpdate.reset();
        if ( !update || !update->UpdateAfterReaders || !m_RadianceCache )
            return;
        const auto import = [&textures]( const std::shared_ptr<Image>& image, const std::string_view name )
        { return textures.Import( image, name ); };
        // Mark .. Trace and the Filter of this frame, after every reader declared above read the last update:
        // the async run forks after the last of them and joins at the graph end, beside the frame's tail.
        const auto  cache = m_RadianceCache->AddUpdatePasses( graph, import, m_RadianceCacheInputs, update->Inputs,
                                                              &*update->UpdateAfterReaders );
        std::string refused;
        if ( !cache )
            refused = cache.GetError();
        else if ( const Common::BoolResultStr filtered = m_RadianceCache->AddFilterPass( graph ); !filtered )
            refused = filtered.GetError();
        if ( !refused.empty() && m_TracedGIRefusal.Claim( std::format(
                                      "RadianceCache: not updated after its readers: {}", refused ) ) )
            LOG_ERROR( "[SceneRenderer] {}", m_TracedGIRefusal.Last() );
    }
} // namespace Desert::Graphic
