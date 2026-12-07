#include <Engine/Graphic/Systems/RayTracing/RayTracingSceneReads.hpp>
#include <Engine/Assets/Serialization/WorldParameters.hpp>
#include <span>
#include <Engine/Graphic/Systems/Scene/Mesh/MeshRenderer.hpp>
#include <Common/Core/DevInstruments.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Core/ShaderCompiler/ShadingModels/ShadingModelManifest.hpp>
#include <Engine/Graphic/SceneRendererImpl.hpp>
#include <Engine/Graphic/RDG/GpuStat.hpp>
#include <Engine/Graphic/VirtualGeometry/VirtualGeometryClusterView.hpp>
#include <Engine/Graphic/VirtualGeometry/VirtualMeshTable.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/Systems/Scene/Grass/GrassRenderer.hpp>
#include <Engine/Graphic/View/BladeEdgeComposite.hpp>

#include <Common/Core/Profiler.hpp>


#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <span>
#include <initializer_list>
#include <memory>
#include <string>
#include <span>
#include <string_view>
#include <optional>
#include <vector>
#include <Engine/Graphic/SceneRendererFrame.hpp>
#include <Engine/Graphic/ShaderProtocols/Camera.hpp>
#include <Engine/Graphic/Systems/Scene/SceneFXSystem.hpp>

namespace Desert::Graphic
{
    namespace
    {
        // One raster node: the graph opens the render pass on @p targets (colour slot i with @p colors[i] -
        // FrameTextures::ColorLoads, so a slot with its own clear clears on its first writer - the depth with
        // @p depth, all stored), @p sampled are read by its fragment shaders, and @p body records the draws
        // with this node's PassContext (graph textures bound by name through RDG::PassBindings); its error is the
        // node's. NeverCull: the bodies also write per-frame material state later passes of the frame rely on.
        void AddRaster( RDG::Builder& graph, std::string_view name, const RasterTargets& targets,
                        std::span<const RDG::LoadOp> colors, const RDG::LoadOp& depth,
                        const std::vector<RDG::TextureRef>&                             sampled,
                        std::function<Common::BoolResultStr( const RDG::PassContext& )> body,
                        const std::function<void( RDG::PassBuilder& )>&                 declareBindings = {} )
        {
            graph.AddPass(
                 name, RDG::PassFlags::Raster | RDG::PassFlags::NeverCull,
                 [&]( RDG::PassBuilder& pass )
                 {
                     for ( const RDG::TextureRef read : sampled )
                         pass.Read( read, RDG::Access::SampledGraphics );
                     // An invalid colour is an unused slot (FrameTextures::Colors): no target, so the backend's
                     // render pass references it as VK_ATTACHMENT_UNUSED (CreateRdgRenderPass).
                     for ( uint32_t slot = 0; slot < targets.Colors.size(); ++slot )
                         if ( targets.Colors[slot].IsValid() )
                             pass.ColorTarget( slot, targets.Colors[slot], colors[slot] );
                     if ( targets.Depth.IsValid() )
                         pass.DepthTarget( targets.Depth, depth );
                     DeclareResolves( pass, targets.Resolves );
                     if ( declareBindings )
                     {
                         declareBindings( pass );
                     }
                 },
                 [body = std::move( body )]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return body( context ); } );
        }
    } // namespace

    void SceneRendererImpl::AddSystemRasters( RDG::Builder& graph, FrameTextures& textures,
                                              const std::span<SystemRasterPass> passes, const bool clearFirst,
                                              const OverlayTargets& overlay, const bool clearDepth )
    {
        // @p passes in the given order, each a raster node: its targets are its framebuffer WHOLE (TargetsOf:
        // every colour, the depth, and at MSAA the resolve images), its reads are what its Declare names. The
        // GRAPH opens the render pass and merges consecutive nodes on one framebuffer into one. With @p clearFirst
        // the first node on each framebuffer CLEARS it with the pass's own clear values (a cascade clears its
        // depth to 1) and the next ones on it LOAD (the sky clears the scene target, the geometry draws over it);
        // without it every node LOADS, so a CLEAR never wipes the depth a later overlay tests against. A pass
        // whose target or reads the graph cannot declare is refused with its error, never half-declared.
        // NeverCull: a pass body may change state outside the graph - per-frame material state - which no
        // declaration shows.
        // A pass on ONE LAYER of a graph depth array (TargetDepthArray) is a target of its own per layer: the
        // first node on each (array, layer) clears it as the first on a framebuffer does (the far shadow
        // cascades).
        const RenderPassSpecification defaults;
        std::shared_ptr<Framebuffer>  previous;
        std::optional<std::pair<RDG::TextureRef, uint32_t>> previousLayer;
        for ( SystemRasterPass& pass : passes )
        {
            // A system whose pipeline or target failed to build hands back a pass with no target (it logged why).
            if ( ( !pass.TargetFramebuffer && !pass.TargetDepthArray.IsValid() ) || !pass.ExecuteFunc )
                continue;
            const std::shared_ptr<Framebuffer>& target    = pass.TargetFramebuffer;
            const bool                          layered   = pass.TargetDepthArray.IsValid();
            const bool                          newTarget = layered
                                                                 ? !previousLayer || !( previousLayer->first == pass.TargetDepthArray ) ||
                                               previousLayer->second != pass.TargetLayer
                                                                 : target != previous;
            const bool                          clears    = clearFirst && newTarget;
            previous                                      = target;
            if ( layered )
                previousLayer.emplace( pass.TargetDepthArray, pass.TargetLayer );
            else
                previousLayer.reset();

            const glm::vec4   clearColor = pass.ClearColor.value_or( defaults.ClearColor.Color );
            const RDG::LoadOp color =
                 clears ? RDG::LoadOp::ClearColor( clearColor.r, clearColor.g, clearColor.b, clearColor.a )
                        : RDG::LoadOp::Load();
            const RDG::LoadOp depth =
                 clears && clearDepth
                      ? RDG::LoadOp::ClearDepth( pass.ClearDepth.value_or( defaults.ClearColor.DepthStencil.x ) )
                      : RDG::LoadOp::Load();
            AddPassNode( graph, textures, std::move( pass ), color, depth, overlay );
        }
    }

    void SceneRendererImpl::AddSystemRaster( RDG::Builder& graph, FrameTextures& textures, SystemRasterPass&& pass,
                                             const OverlayTargets& overlay )
    {
        AddSystemRasters( graph, textures, std::span<SystemRasterPass>( &pass, 1 ), false, overlay );
    }

    void SceneRendererImpl::AddFrameShadowDepths( RDG::Builder& graph, FrameTextures& textures )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Shadows );
        // The sun's cascades (MeshRenderer::ShadowCascadePasses): the static layers that went stale, each clearing
        // its cache (to 1: standard Z); each rebuilt map copied from its cache; the movable casters LOADING the
        // map over the copy. A cascade with none of the three keeps last frame's map.
        if ( auto* mesh = m_Systems.Mesh.get() )
        {
            // OnUpdate's frame decision: under "Shadows: Ray Traced Sun" the composite and the opaque programs
            // read the screen mask, and the cascades are drawn only for the blended programs that sample them.
            if ( m_FrameCascades )
                AddFrameSunCascades( graph, textures, *mesh );
            // The local lights' views LOAD the atlas: each clears and draws only its own tile, and a tile whose
            // light and casters stood still keeps last frame's depth (it has no pass at all).
            const std::span<SystemRasterPass> local = mesh->LocalShadowPasses();
            AddSystemRasters( graph, textures, local, false );
            // The rain occlusion's top-down depth, when its box moved or its casters changed (it clears its own
            // target); otherwise the map keeps the depth it was drawn with.
            if ( std::optional<SystemRasterPass> rain = mesh->RainOcclusionPass() )
                AddSystemRasters( graph, textures, std::span<SystemRasterPass>( &*rain, 1 ), true );
        }
    }

    void SceneRendererImpl::AddFrameSunCascades( RDG::Builder& graph, FrameTextures& textures,
                                                 System::MeshRenderer& mesh )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Shadows );
        {
            // The cascade array ImportSceneViewTextures acquired (layer c = cascade c).
            const RDG::TextureRef                          maps     = textures.Transients.ShadowCascades;
            System::MeshRenderer::ShadowCascadeFrame cascades = mesh.ShadowCascadePasses( maps );
            // A scrolled cascade first (UE's CSM scrolling): its layer cleared to the far plane (1, standard Z) and
            // the part of its cache the new placement still covers copied in, shifted.
            for ( const auto& scroll : cascades.Scrolls )
            {
                const RDG::TextureRef from = textures.Import( scroll.From, scroll.Name + ".Cache" );
                if ( !from.IsValid() )
                    continue;
                graph.AddPass(
                     scroll.Name, RDG::PassFlags::Copy,
                     [&]( RDG::PassBuilder& pass )
                     {
                         pass.Read( from, RDG::Access::CopySrc );
                         pass.Write( maps, RDG::Access::CopyDst, RDG::SubresourceRange::Layer( scroll.Layer ) );
                     },
                     [from, maps, layer = scroll.Layer, shift = scroll.Shift]( RDG::PassContext& context )
                          -> Common::BoolResultStr
                     {
                         return Renderer::ScrollGraphDepthIntoLayer( context, from, maps, layer, shift.x, shift.y,
                                                                     1.0f );
                     } );
            }
            AddSystemRasters( graph, textures, cascades.StaticPasses, true );
            // A patched cache (DEFORM-GRASS-2): LOAD, its footprint strip cleared and drawn in the pass.
            AddSystemRasters( graph, textures, cascades.PatchPasses, false );
            // ...its strips drawn over the shifted cache: LOAD, no clear may wipe the copy.
            AddSystemRasters( graph, textures, cascades.ScrollPasses, false );
            for ( const auto& copy : cascades.Copies )
            {
                const RDG::TextureRef cache = textures.Import( copy.From, copy.Name + ".Cache" );
                if ( !cache.IsValid() )
                    continue;
                if ( copy.ToCache )
                {
                    // A scrolled cascade's layer, its static depth whole again, back into its cache.
                    graph.AddPass(
                         copy.Name, RDG::PassFlags::Copy,
                         [&]( RDG::PassBuilder& pass )
                         {
                             pass.Read( maps, RDG::Access::CopySrc, RDG::SubresourceRange::Layer( copy.Layer ) );
                             pass.Write( cache, RDG::Access::CopyDst );
                         },
                         [cache, maps, layer = copy.Layer]( RDG::PassContext& context ) -> Common::BoolResultStr
                         { return Renderer::CopyGraphLayerToDepth( context, maps, layer, cache ); } );
                    continue;
                }
                graph.AddPass(
                     copy.Name, RDG::PassFlags::Copy,
                     [&]( RDG::PassBuilder& pass )
                     {
                         pass.Read( cache, RDG::Access::CopySrc );
                         pass.Write( maps, RDG::Access::CopyDst, RDG::SubresourceRange::Layer( copy.Layer ) );
                     },
                     // Only the rectangles a cascade's moved casters dirtied when it names them
                     // (CascadeCacheCopy::Regions); none named, the whole layer.
                     [cache, maps, layer = copy.Layer,
                      regions = copy.Regions]( RDG::PassContext& context ) -> Common::BoolResultStr
                     { return Renderer::CopyGraphDepthToLayer( context, cache, maps, layer, regions ); } );
            }
            AddSystemRasters( graph, textures, cascades.MovablePasses, false );
            // Each light's FAR CASCADE (UE's far shadow cascade), past the cascades in the same array: a layer
            // whose static casters, sun, bias or depth placement changed is cleared and drawn again; the rest keep
            // their depth.
            System::MeshRenderer::FarShadowFrame farShadow = mesh.FarShadowPasses( maps );
            AddSystemRasters( graph, textures, farShadow.RedrawPasses, true );
            // A far layer whose map only recentred (UE's CSM scrolling, FPS-FAR-SHADOW-SCROLL): copied out to a
            // scratch of the map's size (a layer cannot be copied onto itself shifted - its source and destination
            // texels overlap) and back in shifted, the uncovered texels at the far plane (1, standard Z); its
            // strip pass then LOADS the layer and draws the uncovered strips only.
            for ( const auto& scroll : farShadow.Scrolls )
            {
                const RDG::TextureRef scratch = graph.CreateTexture(
                     RDG::TextureDesc{ .Size   = { .Width = scroll.MapSize, .Height = scroll.MapSize },
                                       .Format = scroll.Format },
                     scroll.Name + ".ScrollScratch" );
                graph.AddPass(
                     scroll.Name + ".ToScratch", RDG::PassFlags::Copy,
                     [&]( RDG::PassBuilder& pass )
                     {
                         pass.Read( maps, RDG::Access::CopySrc, RDG::SubresourceRange::Layer( scroll.Layer ) );
                         pass.Write( scratch, RDG::Access::CopyDst );
                     },
                     [scratch, maps, layer = scroll.Layer]( RDG::PassContext& context ) -> Common::BoolResultStr
                     { return Renderer::CopyGraphLayerToDepth( context, maps, layer, scratch ); } );
                graph.AddPass(
                     scroll.Name + ".Scroll", RDG::PassFlags::Copy,
                     [&]( RDG::PassBuilder& pass )
                     {
                         pass.Read( scratch, RDG::Access::CopySrc );
                         pass.Write( maps, RDG::Access::CopyDst, RDG::SubresourceRange::Layer( scroll.Layer ) );
                     },
                     [scratch, maps, layer = scroll.Layer,
                      shift = scroll.Shift]( RDG::PassContext& context ) -> Common::BoolResultStr {
                         return Renderer::ScrollGraphDepthIntoLayer( context, scratch, maps, layer, shift.x,
                                                                     shift.y, 1.0f );
                     } );
            }
            // ...its strips drawn over the shifted layer: LOAD, no clear may wipe the copy.
            AddSystemRasters( graph, textures, farShadow.ScrollPasses, false );
        }
    }

    void SceneRendererImpl::AddFrameBasePass( RDG::Builder& graph, FrameTextures& textures )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::BasePass );
        // The scene target's opaque raster, one clearing sequence: on the forward path the sky first (it CLEARS
        // colour; the depth is its depth prepass's, LOADED), then the meshes, then the terrain, both LOADING and
        // sharing the depth (CloserOrEqual against the prepass, no write). On the deferred path the first node
        // CLEARS colour and depth and the sky is not here: it is drawn behind the G-buffer's depth once that
        // reached the scene target (AddFrameSkyBehindScene), so no texel geometry covers is shaded by it.
        const bool                    forward = m_RenderPath != Core::RenderPath::Deferred || !m_GBuffer;
        std::vector<SystemRasterPass> passes;
        if ( auto* sky = m_Systems.Skybox.get();
             sky != nullptr && forward )
            passes.push_back( sky->SkyPass() );
        if ( auto* mesh = m_Systems.Mesh.get() )
            passes.push_back( mesh->GeometryPass() );
        if ( auto* terrain = m_Systems.Terrain.get() )
            passes.push_back( terrain->GeometryPass() );
        AddSystemRasters( graph, textures, passes, true, {}, /*clearDepth*/ !forward );
    }

    void SceneRendererImpl::AddFrameSkyBehindScene( RDG::Builder& graph, FrameTextures& textures )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Atmosphere );
        // THE DEFERRED SKY (UE: the sky after the base pass, where the depth is the far plane): over the scene
        // target LOADED - its depth is the G-buffer's (AddFrameDepthResolve: every opaque draw, the forward
        // meshes' depth/normal prepass included) - at CloserOrEqual against depth 0, writing none. The composite
        // discards the texels without geometry and the forward meshes are drawn at their own depth, so the sky
        // and they never shade the same texel.
        if ( auto* sky = m_Systems.Skybox.get() )
            AddSystemRaster( graph, textures, sky->SkyBehindScenePass() );
    }

    void SceneRendererImpl::AddFrameSilhouette( RDG::Builder& graph, FrameTextures& textures )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::BasePass );
        // The outlined meshes' mask, cleared every frame so the Jump Flood outline has a fresh input.
        if ( auto* mesh = m_Systems.Mesh.get() )
        {
            SystemRasterPass silhouette = mesh->SilhouettePass();
            AddSystemRasters( graph, textures, std::span<SystemRasterPass>( &silhouette, 1 ), true );
        }
    }

    void SceneRendererImpl::AddFrameTranslucency( RDG::Builder& graph, FrameTextures& textures,
                                                  const ViewFrame& frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Translucency );
        // The translucency of the frame, in draw order - the order of these calls IS the order, there is no
        // numeric placement. The height fog's apply is NOT here: it fogs the OPAQUE scene and ran before the scene
        // copy and the first translucent draw; what is drawn here fogs itself at its own depth.
        // First the far field, the cloud composite: everything after it is nearer the camera and paints over it.
        // Then the particles, then the passes registered at the AfterTranslucency extension point (the editor
        // grid). All on the scene target: the graph merges them into one render pass.
        // The heterogeneous volumes' march and upsample (the scene depth is final here); their lighting cache was
        // declared with the froxels, or is declared now on a path that ran none. Nothing without a volume on screen.
        auto* smoke = m_Systems.HeterogeneousVolume.get();
        if ( smoke != nullptr && !m_HeterogeneousVolumes.empty() )
        {
            AddComputeNodes( graph, textures,
                             smoke->DeclareLightingNodes( graph.GetFrameArena(), textures.GraphRefs(), frame,
                                                          GatherVolumeSunInput( 1.0f ), LocalShadowsAreVirtual(),
                                                          m_HeterogeneousVolumes ) );
            AddComputeNodes( graph, textures,
                             smoke->DeclareViewNodes( graph.GetFrameArena(), textures.GraphRefs(), frame ) );
        }
        AddSystemRaster( graph, textures,
                         m_Systems.VolumetricCloud
                              ->CompositePass() );
        // The smoke over the clouds (it is nearer than the sky), under the particles and the translucency after it.
        if ( smoke != nullptr && !m_HeterogeneousVolumes.empty() )
            AddSystemRaster( graph, textures, smoke->CompositePass() );
        if ( auto* particles = m_Systems.Particle.get();
             particles != nullptr && !m_ViewProfile.SceneCapture )
        {
            // The lit cells' light first (UE fills the translucency lighting volume before the translucency):
            // asked here, where the frame's every sprite draw record exists, so a lit sprite always has it.
            AddFrameTranslucencyLightingVolume( graph, textures, frame );
            AddSystemRaster( graph, textures, particles->DrawPass() );
        }
        // The falling rain over the particles (a sheet of thin streaks nearer than most of them).
        if ( !m_ViewProfile.SceneCapture )
            AddFrameRainStreaks( graph, textures, frame );
        AddExtensionPoint( graph, textures, RDG::ExtensionPoint::AfterTranslucency, {} );
    }

    void SceneRendererImpl::AddFrameRainStreaks( RDG::Builder& graph, FrameTextures& textures,
                                                 const ViewFrame& frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Translucency );
        auto* rain = m_Systems.RainStreaks.get();
        if ( rain == nullptr || !rain->IsReady() || m_DebugView.HidesAtmosphere() )
            return;
        // The world's rows (UploadWorldParameters' values this frame), by key: RainDrops / RainDropShape are Vectors.
        constexpr uint32_t kRainDropsKey     = Assets::Serialization::WorldParameterKey( "RainDrops" );
        constexpr uint32_t kRainDropShapeKey = Assets::Serialization::WorldParameterKey( "RainDropShape" );
        glm::vec4          drops{ 0.0f };
        glm::vec4          shape{ 0.0f };
        for ( const auto& value : m_WorldParameterValues )
        {
            if ( value.Key == kRainDropsKey )
                drops = value.Value;
            else if ( value.Key == kRainDropShapeKey )
                shape = value.Value;
        }
        // UE Niagara SpawnCountScale: the Effects group's spawn-count scale thins the rain like every emitter.
        const float spawnScale =
             static_cast<float>( m_Quality.As<int>( Common::Scalability::Parameter::EffectsSpawnCountScalePercent ) ) /
             100.0f;
        System::RainStreaksFrameInputs inputs;
        inputs.Drops = System::RainStreakRenderer::DropCount( GetWorldParameterScalar( "RainIntensity" ), drops,
                                                              spawnScale );
        if ( inputs.Drops == 0 || m_WorldParameterBytes.empty() )
            return;
        // The same table and occlusion the wet surfaces read this frame (two small uploads, as the RT passes make).
        const RayTracing::RayTracingSceneReadsInputs reads = AddFrameRayTracingSceneReads( graph, textures );
        inputs.WorldParameters  = reads.WorldParameters;
        inputs.RainOcclusionMap = reads.RainOcclusionMap;
        inputs.RainOcclusion    = reads.RainOcclusion;
        System::RainStreaksUniforms uniforms;
        uniforms.ViewProjection = frame.JitteredViewProjection;
        uniforms.Camera         = glm::vec4( frame.CameraPosition, static_cast<float>( frame.TimeSeconds ) );
        // The SceneWind block's directional air (ParticleRenderer MakeParticleSceneWind) and its gust fronts.
        uniforms.Wind   = glm::vec4( frame.WindVelocityXZ.x, 0.0f, frame.WindVelocityXZ.y, frame.PreExposure );
        uniforms.Gust   = frame.WindGust;
        uniforms.Light  = glm::vec4( shape.z, 0.0f, 0.0f, 0.0f );
        inputs.Uniforms = graph.CreateBuffer( RDG::BufferDesc{ sizeof( uniforms ) }, "Weather.RainStreaksUB" );
        graph.QueueBufferUpload( inputs.Uniforms,
                                 std::as_bytes( std::span<const System::RainStreaksUniforms>( &uniforms, 1 ) ) );
        AddSystemRaster( graph, textures, rain->DrawPass( inputs ) );
    }

    void SceneRendererImpl::AddExtensionPoint( RDG::Builder& graph, FrameTextures& textures,
                                               const RDG::ExtensionPoint point, const OverlayTargets& overlay )
    {
        // Outside a BeginScene/EndScene bracket there is no scene, so no extension passes; without a scene target
        // there is nothing for them to draw over.
        if ( !m_FrameExtensions || !m_TargetFramebuffer )
            return;
        // A reflection capture's face view draws the game scene only: the editor's grid, gizmos and UI are not
        // what a reflection shows.
        if ( m_ViewProfile.SceneCapture )
            return;
        // The UI point draws on the display-referred final image (GetDisplayFramebuffer), after the post chain;
        // every other point on the scene target (or its OUTPUT-extent overlay set).
        const std::shared_ptr<Framebuffer> target =
             point == RDG::ExtensionPoint::UI ? GetDisplayFramebuffer() : m_TargetFramebuffer;
        if ( !target )
            return;
        m_FrameExtensions->ForEachAt(
             point,
             [&]( const ExtensionPass& extension )
             {
                 // The context is made when the graph calls the pass (Declare while it is built, Execute when it
                 // runs), from this renderer's state then: the camera, the target a resize may have recreated.
                 const bool display = point == RDG::ExtensionPoint::UI;
                 const auto context = [this, display]( const FrameGraphRefs& refs )
                 {
                     const std::shared_ptr<Framebuffer> drawn =
                          display ? GetDisplayFramebuffer() : m_TargetFramebuffer;
                     ExtensionPassContext ctx;
                     ctx.Camera       = GetMainCamera();
                     ctx.Target       = drawn.get();
                     ctx.Depth        = drawn && drawn->GetDepthAttachmentCount() > 0
                                             ? drawn->GetDepthAttachmentImage().get()
                                             : nullptr;
                     ctx.ScenePlaying = IsScenePlaying();
                     ctx.Renderer     = this;
                     ctx.Graph        = refs;
                     return ctx;
                 };
                 // The pass's functions are COPIED into the node: the scene may replace the registration while the
                 // graph built this frame still holds the node. The node's bodies are bound to the graph's arena,
                 // so a copied std::function pair that does not fit the inline buffer spills into it.
                 Common::Memory::FrameArena& arena = graph.GetFrameArena();
                 SystemRasterPass            node;
                 node.Name              = extension.Name;
                 node.TargetFramebuffer = target;
                 node.ExecuteFunc       = NodeRecord(
                      arena, [context, execute = extension.Execute](
                                  RDG::PassContext& pass, const FrameGraphRefs& refs ) -> Common::BoolResultStr
                      { return execute( context( refs ), pass ); } );
                 if ( extension.Declare )
                     node.Declare = SystemRasterPass::DeclareFunc(
                          arena, [context, declare = extension.Declare]( RenderPassDeclaration& declared,
                                                                         const FrameGraphRefs&  refs )
                          { declare( declared, context( refs ) ); } );
                 AddPassNode( graph, textures, std::move( node ), RDG::LoadOp::Load(), RDG::LoadOp::Load(),
                              overlay );
             } );
    }

    void SceneRendererImpl::AddPassNode( RDG::Builder& graph, FrameTextures& textures, SystemRasterPass&& pass,
                                         const RDG::LoadOp& color, const RDG::LoadOp& depth,
                                         const OverlayTargets& overlay )
    {
        const std::shared_ptr<Framebuffer>& target = pass.TargetFramebuffer;
        // A pass on one layer of a graph depth array declares that layer alone; one on a framebuffer, all of it.
        const bool                   layered = pass.TargetDepthArray.IsValid();
        std::optional<RasterTargets> targets;
        if ( layered )
        {
            targets.emplace();
            targets->Depth = pass.TargetDepthArray;
        }
        else
            targets = TargetsOf( textures, target, pass.Name, pass.Name );
        if ( !targets )
            return;
        // After the temporal resolve the scene target is the RENDER-extent pre-resolve scene: the overlay
        // draws into the OUTPUT-extent overlay set instead - every attachment replaced, so the render pass has
        // one extent (colour 0 the resolved colour, the velocity slot the overlay velocity, the depth the one
        // PopulateSceneDepth filled, the responsive-AA and thin-geometry-coverage slots overlay textures - never
        // read; one sample, so no resolves).
        if ( overlay.IsValid() && target == m_TargetFramebuffer )
        {
            if ( targets->Colors.size() != kSceneTargetThinGeometryCoverageSlot + 1 )
            {
                LOG_ERROR( "[SceneRenderer] pass '{}' refused: the scene target has {} colours, the overlay set "
                           "replaces exactly colour 0, the velocity, responsive-AA and thin-geometry-coverage slots",
                           pass.Name, targets->Colors.size() );
                return;
            }
            targets->Colors[0]                            = overlay.Color;
            targets->Colors[kSceneTargetVelocitySlot]     = overlay.Velocity;
            targets->Colors[kSceneTargetResponsiveAASlot] = overlay.ResponsiveAA;
            targets->Colors[kSceneTargetThinGeometryCoverageSlot] = overlay.ThinGeometryCoverage;
            targets->Depth                            = overlay.Depth;
            targets->Resolves                         = {};
        }
        RenderPassDeclaration declared( graph.GetFrameArena() );
        // The render area the node draws at: the overlay set's OUTPUT extent when it replaced the scene target,
        // the target framebuffer's otherwise (a layered depth pass lays out nothing in pixels: (0, 0)).
        if ( overlay.IsValid() && target == m_TargetFramebuffer )
            declared.SetTargetExtent( overlay.Extent );
        else if ( !layered && target )
            declared.SetTargetExtent( { target->GetFramebufferWidth(), target->GetFramebufferHeight() } );
        if ( pass.Declare )
            pass.Declare( declared, textures.GraphRefs() );
        Common::Memory::ArenaVector<RDG::TextureRef> images(
             Common::Memory::ArenaAllocator<RDG::TextureRef>( graph.GetFrameArena() ) );
        if ( !ResolveDeclared( textures, declared, pass.Name, images ) )
            return;

        const Common::Memory::ArenaVector<RDG::LoadOp> colors = textures.ColorLoads( *targets, color );
        graph.AddPass(
             pass.Name,
             RDG::PassFlags::Raster | RDG::PassFlags::NeverCull |
                  ( pass.NeverParallel ? RDG::PassFlags::NeverParallel : RDG::PassFlags::None ),
             [&]( RDG::PassBuilder& node )
             {
                 DeclareOn( node, images, declared );
                 for ( uint32_t slot = 0; slot < targets->Colors.size(); ++slot )
                     node.ColorTarget( slot, targets->Colors[slot], colors[slot] );
                 if ( targets->Depth.IsValid() )
                     node.DepthTarget( targets->Depth, depth, !pass.DepthReadOnly,
                                       layered ? pass.TargetLayer : RDG::kAllRemaining );
                 DeclareResolves( node, targets->Resolves );
             },
             // CPU-RDG-ALLOC: the body MOVED into the closure, which AddPass places in the graph's arena; Reset
             // destroys the closure (and the body's captures) before it rewinds that arena.
             [execute = std::move( pass.ExecuteFunc ), refs = textures.GraphRefs()](
                  RDG::PassContext& context ) -> Common::BoolResultStr { return execute( context, refs ); } );
    }

    void SceneRendererImpl::AddDisplayOverlayRaster( RDG::Builder& graph, FrameTextures& textures,
                                                     SystemRasterPass&& pass, const RDG::TextureRef display,
                                                     const RDG::TextureRef depth, const glm::uvec2 extent )
    {
        if ( !pass.ExecuteFunc || !display.IsValid() )
            return;
        RenderPassDeclaration declared( graph.GetFrameArena() );
        declared.SetTargetExtent( extent );
        if ( pass.Declare )
            pass.Declare( declared, textures.GraphRefs() );
        Common::Memory::ArenaVector<RDG::TextureRef> images(
             Common::Memory::ArenaAllocator<RDG::TextureRef>( graph.GetFrameArena() ) );
        if ( !ResolveDeclared( textures, declared, pass.Name, images ) )
            return;
        graph.AddPass(
             pass.Name,
             RDG::PassFlags::Raster | RDG::PassFlags::NeverCull |
                  ( pass.NeverParallel ? RDG::PassFlags::NeverParallel : RDG::PassFlags::None ),
             [&]( RDG::PassBuilder& node )
             {
                 DeclareOn( node, images, declared );
                 node.ColorTarget( 0, display, RDG::LoadOp::Load() );
                 if ( depth.IsValid() )
                     node.DepthTarget( depth, RDG::LoadOp::Load(), /*write*/ false );
             },
             [execute = std::move( pass.ExecuteFunc ), refs = textures.GraphRefs()](
                  RDG::PassContext& context ) -> Common::BoolResultStr { return execute( context, refs ); } );
    }

    RDG::TextureRef SceneRendererImpl::AddFrameForwardDepthPrepass( RDG::Builder& graph, FrameTextures& textures )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::BasePass );
        // THE FORWARD PATH'S DEPTH PREPASS (UE: the forward renderer's full DepthPass; FDepthPassMeshProcessor):
        // into the scene target's depth ALONE - no colour attachment, no shading. The meshes' node CLEARS it and
        // draws every opaque mesh the base pass shades (static, instanced, skinned, the opaque generics through
        // their DepthNormal program - MeshRenderer::DeclareDepthPrepassDraws); the terrain's LOADS it. The base
        // pass (AddFrameBasePass) then clears only colour, tests CloserOrEqual and writes no depth, and the
        // virtual shadow map marks the local lights' pages from this depth.
        const auto targets = TargetsOf( textures, m_TargetFramebuffer, "SceneColor", "Forward: Depth Prepass" );
        if ( !targets || !targets->Depth.IsValid() )
            return {};
        RasterTargets depthOnly;
        depthOnly.Depth = targets->Depth;
        // NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast): the keys name these exact types
        auto* const meshes  = m_Systems.Mesh.get();
        auto* const terrain = m_Systems.Terrain.get();
        // NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
        // The meshes' node CLEARS (it is the first writer of the frame's scene depth); without a mesh renderer the
        // terrain's node does.
        if ( meshes != nullptr )
            AddRaster(
                 graph, "Forward: Depth Prepass", depthOnly, {}, RDG::LoadOp::ClearDepth( Core::kDepthClear ), {},
                 [meshes]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshes->RenderDepthPrepassManual( context ); },
                 [meshes, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
                 { meshes->DeclareDepthPrepassDraws( pass, view ); } );
        if ( terrain != nullptr )
            AddRaster(
                 graph, "Forward: Terrain Depth Prepass", depthOnly, {},
                 meshes != nullptr ? RDG::LoadOp::Load() : RDG::LoadOp::ClearDepth( Core::kDepthClear ), {},
                 [terrain]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return terrain->RenderDepthManual( context ); },
                 [terrain]( RDG::PassBuilder& pass ) { terrain->DeclareDepthDraws( pass ); } );
        return depthOnly.Depth;
    }

    void SceneRendererImpl::AddFrameDecals( RDG::Builder& graph, FrameTextures& textures,
                                            const RDG::TextureRef sceneDepth )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::BasePass );
        // No decal in this view: no node and no DBuffer - the view inputs bind System.Black (transmittance 1),
        // and every G-buffer writer keeps its exact bits (Common/DBuffer.glslh DesertApplyDBuffer).
        if ( !m_Decals.HasDraws() )
            return;
        // The DBuffer at the prepass depth's own extent: every decal texel is a G-buffer texel.
        const auto depthDesc = graph.GetTextureDesc( sceneDepth );
        if ( !depthDesc )
        {
            LOG_ERROR( "[SceneRenderer] {}: 'Deferred: Decals' refused, the prepass depth has no description: {}",
                       m_ViewResources.GetName(), depthDesc.GetError() );
            return;
        }
        RDG::TextureDesc desc;
        desc.Size   = RDG::Extent3D{ depthDesc.GetValue().Size.Width, depthDesc.GetValue().Size.Height, 1 };
        desc.Format = ViewTargetFormats::kDBufferA;
        const RDG::TextureRef dbufferA = graph.CreateTexture( desc, "DBufferA" );
        desc.Format                    = ViewTargetFormats::kDBufferB;
        const RDG::TextureRef dbufferB = graph.CreateTexture( desc, "DBufferB" );
        desc.Format                    = ViewTargetFormats::kDBufferC;
        const RDG::TextureRef dbufferC = graph.CreateTexture( desc, "DBufferC" );

        // UE RenderDBuffer: the boxes over the full early-Z, no depth attachment (the fragment reconstructs the
        // receiver from @p sceneDepth). The DBuffer's own clears, not textures.ColorLoads: those are the
        // G-buffer's slots. (0, 0, 0, 1) = nothing written, transmittance 1 (Common/DBuffer.glslh).
        RasterTargets dbuffer;
        dbuffer.Colors             = { dbufferA, dbufferB, dbufferC };
        const RDG::LoadOp    clear = RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 1.0f );
        const RDG::LoadOp    clears[] = { clear, clear, clear };
        const RDG::BufferRef rows  = m_Decals.UploadRows( graph );
        AddRaster(
             graph, "Deferred: Decals", dbuffer, clears, RDG::LoadOp::Load(), {},
             [decals = &m_Decals]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return decals->Render( context ); },
             [decals = &m_Decals, sceneDepth, rows]( RDG::PassBuilder& pass )
             { decals->Declare( pass, sceneDepth, rows ); } );
        textures.Transients.DBufferA = dbufferA;
        textures.Transients.DBufferB = dbufferB;
        textures.Transients.DBufferC = dbufferC;
    }

    bool SceneRendererImpl::AddFrameGBuffer( RDG::Builder& graph, FrameTextures& textures,
                                             System::MeshRenderer*                         meshRenderer,
                                             const VirtualGeometry::VisibilityBufferFrame& grassVisibility )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::BasePass );
        const auto targets = TargetsOf( textures, m_GBuffer, "GBuffer", "Deferred: GBuffer" );
        if ( !targets || meshRenderer == nullptr )
            return false;
        // ZERO, not the default 0.1 grey: empty texels need a zero normal, the lighting pass tells geometry from
        // sky by dot(normal, normal).
        // The shading word target (slot 2, RG32_UINT) takes the same clear: the bits of 0.0f are uint 0, which is
        // the contract's clear value (Unlit, receives sun shadows).
        static_assert( Core::ShadingModels::kShadingWordClearValue == 0u,
                       "the G-buffer clear writes 0.0f bits into the uint shading word" );
        RasterTargets depthOnly;
        depthOnly.Depth = targets->Depth;
        // THE GROUND IN THE SAME EARLY-Z PASS (UE: the depth pass draws the landscape, an opaque occluder, under
        // every r.EarlyZPass mode that runs one; TERRAIN-GBUFFER-COST-1): the camera's tiles through
        // TerrainDepth.shader whenever the frame runs an early-Z pass (TerrainRenderer::PrepassesGBuffer).
        // "TerrainGBuffer" then tests EQUAL, writes none and does not repeat the hole discard (its
        // DESERT_TERRAIN_DEPTH_EQUAL permutation, early fragment tests), so the ground under the grass and the
        // meshes is rejected before its layers are fetched - with its own depth write, its pixel shader's hole
        // discard left early-Z to the driver and every covered texel was shaded. The meshes' G-buffer tests it
        // too. FIRST, and it clears the depth (GPU-MASKED-PREPASS; UE's depth pass draws the opaque occluders
        // before the masked draws): the alpha-tested grass and foliage of the mesh pass below then fail the early
        // depth test where the ground or a hill hides them instead of running their clip on every layer. The depth
        // the two passes leave is the nearest fragment whatever their order, so the picture does not move.
        RDG::LoadOp meshDepthLoad = RDG::LoadOp::ClearDepth( Core::kDepthClear );
        auto* const terrain       = m_Systems.Terrain.get();
        if ( terrain != nullptr && terrain->PrepassesGBuffer() )
        {
            AddRaster(
                 graph, "Deferred: Terrain Depth Prepass", depthOnly, {}, meshDepthLoad, {},
                 [terrain]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return terrain->RenderDepthManual( context ); },
                 [terrain]( RDG::PassBuilder& pass ) { terrain->DeclareDepthDraws( pass ); } );
            meshDepthLoad = RDG::LoadOp::Load();
        }
        // THE LARGE OPAQUE OCCLUDERS FIRST (FPS-PREPASS-OCCLUDERS; UE r.EarlyZPass with
        // r.MinScreenRadiusForDepthPrepass): under the masked early-Z pass, the GPU-driven opaque instances large on
        // screen (the occluder view of the G-buffer cull) write their depth through their (path x Depth) cells, so
        // the alpha-tested grass and foliage of the pass below fail early-Z behind the barn, the trunks and the
        // rocks instead of running their clip. The G-buffer draws those meshes as ever (CloserOrEqual + write over
        // the same depth from the same vertex stage), so the picture does not move.
        if ( meshRenderer->DrawsEarlyZOccluders() )
        {
            AddRaster(
                 graph, "Deferred: Occluder Depth Prepass", depthOnly, {}, meshDepthLoad, {},
                 [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshRenderer->RenderOccluderDepthManual( context ); },
                 [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
                 { meshRenderer->DeclareOccluderDepthDraws( pass, view ); } );
            meshDepthLoad = RDG::LoadOp::Load();
        }
        // THE MASKED DEPTH PREPASS (UE: the depth pass with masked materials, r.EarlyZPass): the G-buffer's depth
        // alone, cleared here unless the ground's pass above did; the meshes EarlyZPass admits write their
        // (masked: clipped) depth, the GPU-culled bins first (MeshDrawList::RecordBinnedFirst), and the G-buffer
        // below LOADs it and draws those meshes EQUAL without depth writes
        // (MeshRenderer::DeclareMaskedDepthDraws).
        AddRaster(
             graph, "Deferred: Masked Depth Prepass", depthOnly, {}, meshDepthLoad, {},
             [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderMaskedDepthManual( context ); },
             [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
             { meshRenderer->DeclareMaskedDepthDraws( pass, view ); } );
        // THE GRASS VISIBILITY BUFFER'S DEPTH BEFORE THE DECALS (FPS-GRASS-VISBUF-DECALS; UE: Nanite emits its
        // depth before RenderDBuffer, so a decal lands on Nanite geometry as on any opaque mesh). A view that
        // draws decals runs the full early-Z (OnUpdate: EarlyZPassMode::All), so this depth already holds every
        // opaque occluder and the ground: phase 1's raster tests it, "Grass: Visibility Depth" writes the blades'
        // depth, and "Deferred: Decals" below reconstructs its receivers from it - the resolve folds the DBuffer
        // in like the G-buffer cells (Pass_VisibilityResolve.glslh). The base pass, the ground and the particles
        // after it then test the blades' depth (EQUAL / LESS as ever), and the resolve's CloserOrEqual keeps what
        // lies in front of a blade.
        // THE BLADES' DEPTH BEFORE THE GROUND'S BASE PASS (FPS-HZB-CULL; UE: Nanite's depth precedes the base
        // pass, so the landscape's DepthEqual base pass shades no texel a Nanite blade covers). Whenever the
        // ground prepassed its depth ("Deferred: Terrain Depth Prepass" above), this depth holds the ground, the
        // large opaque occluders ("Deferred: Occluder Depth Prepass") and the masked meshes, so phase 1's raster
        // keeps its occlusion by every one of them, and "TerrainGBuffer" (DESERT_TERRAIN_DEPTH_EQUAL, early
        // fragment tests) then rejects every ground texel under a blade before its layers are fetched - with the
        // raster after it, the ground shaded the whole field under the grass and the resolve overwrote it. The
        // final depth is the nearest fragment in either order and the resolve keeps what lies in front of a blade,
        // so the picture does not move; the meshes' G-buffer and the ground stay one render pass. Only a view
        // whose ground did not prepass (early-Z off, or no ground) and that has no decal keeps the raster after
        // the base pass (SceneRendererImpl::OnUpdate): there the depth would lack the ground and the opaque
        // meshes.
        const bool groundPrepassed   = terrain != nullptr && terrain->PrepassesGBuffer();
        const bool grassBeforeDecals = grassVisibility.IsValid() && ( m_Decals.HasDraws() || groundPrepassed );
        if ( grassBeforeDecals )
            AddFrameGrassVisibility( graph, textures, meshRenderer, grassVisibility, false );
        AddFrameDecals( graph, textures, targets->Depth );
        // The view's inputs below are taken AFTER "Deferred: Decals": the G-buffer reads the DBuffer it wrote.
        AddRaster(
             graph, "Deferred: GBuffer", *targets,
             textures.ColorLoads( *targets, RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) ),
             RDG::LoadOp::Load(), {},
             [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderGBufferManual( context ); },
             [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
             { meshRenderer->DeclareGBufferDraws( pass, view ); } );
        return grassBeforeDecals;
    }

    void SceneRendererImpl::AddFrameGBufferPostOcclusion( RDG::Builder& graph, FrameTextures& textures,
                                                          System::MeshRenderer* meshRenderer )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::BasePass );
        // LOAD: "Deferred: GBuffer" and "TerrainGBuffer" wrote it; only the main view's phase-2 bins are drawn.
        const auto targets = TargetsOf( textures, m_GBuffer, "GBuffer", "Deferred: GBuffer Post-Occlusion" );
        if ( !targets || meshRenderer == nullptr )
            return;
        // THE SECOND PHASE'S DEPTH PASS (UE two-pass occlusion: each phase's depth pass, then its base pass
        // EQUAL): the G-buffer's depth LOADed, the phase-2 bins and post-cut clusters the early-Z split pairs
        // write their depth through their depth twins; the G-buffer pass below draws them EQUAL, without writes or
        // clip.
        if ( meshRenderer->DrawsEarlyZ() )
        {
            RasterTargets depthOnly;
            depthOnly.Depth = targets->Depth;
            AddRaster(
                 graph, "Deferred: Depth Prepass Post-Occlusion", depthOnly, {}, RDG::LoadOp::Load(), {},
                 [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshRenderer->RenderEarlyZPostOcclusionManual( context ); },
                 [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
                 { meshRenderer->DeclareEarlyZPostOcclusionDraws( pass, view ); } );
        }
        AddRaster(
             graph, "Deferred: GBuffer Post-Occlusion", *targets,
             textures.ColorLoads( *targets, RDG::LoadOp::Load() ), RDG::LoadOp::Load(), {},
             [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderGBufferPostOcclusionManual( context ); },
             [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
             { meshRenderer->DeclareGBufferPostOcclusionDraws( pass, view ); } );
    }

    void SceneRendererImpl::AddFrameGrassVisibility( RDG::Builder& graph, FrameTextures& textures,
                                                     System::MeshRenderer*                         meshRenderer,
                                                     const VirtualGeometry::VisibilityBufferFrame& visibility,
                                                     const bool                                    postOcclusion )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Foliage );
        // THE GRASS VISIBILITY BUFFER (GRASS-VIS; UE 5 Nanite: the raster into VisBuffer64, then the material
        // pass). The raster LOADs the G-buffer's depth (the early-Z's - the ground, the large occluders, the
        // masked meshes; every opaque mesh in a view with decals - before "Deferred: Decals" and the base pass
        // whenever the ground prepassed or a decal is drawn, AddFrameGBuffer; else the opaque scene, the terrain
        // and the particles after the base pass), tests it and writes none: a blade fragment that survives its
        // mask atomic-maxes its word, so the nearest wins whatever order the draws ran in and no overdraw is
        // shaded. GRASS-VIS-23 (UE Nanite EmitDepthTargets): after phase 1's raster "Grass: Visibility Depth"
        // writes the words' depth WITHOUT the material, so the HZB phase 2 tests sees the grass; the material runs
        // once, after phase 2 (AddFrameGrassVisibilityResolve)
        // - before, the phase-1 words were resolved twice (FPS-FIELD-BARN scn-1031-101332: Resolve 1.64 + Resolve
        // Post 1.67 ms).
        const auto targets = TargetsOf( textures, m_GBuffer, "GBuffer", "Grass: Visibility Raster" );
        if ( !targets || meshRenderer == nullptr )
            return;
        // VG-SW-RASTER R2 (UE Nanite EmitDepthTargets, whatever rastered the words): a frame whose words hold only
        // the virtual geometry's SW clusters (no grass section drawn through the buffer) still writes their depth
        // after phase 1, so the base pass tests against them and the HZB phase 2 tests sees them.
        if ( !meshRenderer->DrawsGrassVisibility() )
        {
            if ( postOcclusion || !visibility.HasVirtualGeometryRows() )
                return;
            RasterTargets vgDepthOnly;
            vgDepthOnly.Depth = targets->Depth;
            AddRaster(
                 graph, "VirtualGeometry: Visibility Depth", vgDepthOnly, {}, RDG::LoadOp::Load(), {},
                 [this]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return m_GrassVisibility.RecordDepth( context ); },
                 [this, words = visibility.Words]( RDG::PassBuilder& pass )
                 { m_GrassVisibility.DeclareDepthBindings( pass, words ); } );
            return;
        }
        RasterTargets depthOnly;
        depthOnly.Depth = targets->Depth;
        const SceneViewInputs view = SceneViewInputsOf( textures.GraphRefs() );
        // FPS-GRASS-RASTER-VS: the blade strips are placed from this phase's setup records
        // (Vertex_GrassBlade.glslh, AddFrameGrassBladeSetup ran before), read through the cells' bound
        // GrassBladeSetupRecords block (FPS-GRASS-BLADE-SETUP-BIND): each raster declares the read.
        const RDG::BufferRef bladeSetup =
             m_Systems.Grass != nullptr ? m_Systems.Grass->BladeSetupRef() : RDG::BufferRef{};
        using Slice = System::MeshRenderer::GrassRasterSlice;
        // FPS-GRASS-VIS-2, THE OCCLUDERS FIRST (MeshRenderer::GrassRasterSlice): phase 1 rasters the sections'
        // nearest buckets, writes the words' depth ("Grass: Visibility Depth Near", the pass below's twin), then
        // rasters the rest against it - a far fragment behind a near blade dies in early-Z, not in its fragment
        // stage; the words, and so the frame, are the ones one raster would have left.
        if ( !postOcclusion )
        {
            AddRaster(
                 graph, "Grass: Visibility Raster Near", depthOnly, {}, RDG::LoadOp::Load(), {},
                 [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshRenderer->RenderGrassVisibilityRasterManual( context, false, Slice::Near ); },
                 [meshRenderer, view, words = visibility.Words, bladeSetup]( RDG::PassBuilder& pass )
                 {
                     if ( bladeSetup.IsValid() )
                         pass.Read( bladeSetup, RDG::Access::StorageRead );
                     meshRenderer->DeclareGrassVisibilityRasterDraws( pass, view, words, false, Slice::Near );
                 } );
            AddRaster(
                 graph, "Grass: Visibility Depth Near", depthOnly, {}, RDG::LoadOp::Load(), {},
                 [this]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return m_GrassVisibility.RecordDepth( context ); },
                 [this, words = visibility.Words]( RDG::PassBuilder& pass )
                 { m_GrassVisibility.DeclareDepthBindings( pass, words ); } );
            // FPS-GRASS-RASTER-3: the mid buckets against the near depth, then their depth too - the one-segment
            // far blades (most of the field) rasterize behind both (MeshRenderer::GrassRasterSlice).
            AddRaster(
                 graph, "Grass: Visibility Raster Mid", depthOnly, {}, RDG::LoadOp::Load(), {},
                 [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshRenderer->RenderGrassVisibilityRasterManual( context, false, Slice::Mid ); },
                 [meshRenderer, view, words = visibility.Words, bladeSetup]( RDG::PassBuilder& pass )
                 {
                     if ( bladeSetup.IsValid() )
                         pass.Read( bladeSetup, RDG::Access::StorageRead );
                     meshRenderer->DeclareGrassVisibilityRasterDraws( pass, view, words, false, Slice::Mid );
                 } );
            AddRaster(
                 graph, "Grass: Visibility Depth Mid", depthOnly, {}, RDG::LoadOp::Load(), {},
                 [this]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return m_GrassVisibility.RecordDepth( context ); },
                 [this, words = visibility.Words]( RDG::PassBuilder& pass )
                 { m_GrassVisibility.DeclareDepthBindings( pass, words ); } );
            // FPS-GRASS-RASTER-COST: the far ring against the near and mid depth, then its depth too - the
            // farthest buckets (the one-segment blades past it, the small bucket) rasterize behind all three.
            AddRaster(
                 graph, "Grass: Visibility Raster Far", depthOnly, {}, RDG::LoadOp::Load(), {},
                 [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshRenderer->RenderGrassVisibilityRasterManual( context, false, Slice::Far ); },
                 [meshRenderer, view, words = visibility.Words, bladeSetup]( RDG::PassBuilder& pass )
                 {
                     if ( bladeSetup.IsValid() )
                         pass.Read( bladeSetup, RDG::Access::StorageRead );
                     meshRenderer->DeclareGrassVisibilityRasterDraws( pass, view, words, false, Slice::Far );
                 } );
            AddRaster(
                 graph, "Grass: Visibility Depth Far", depthOnly, {}, RDG::LoadOp::Load(), {},
                 [this]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return m_GrassVisibility.RecordDepth( context ); },
                 [this, words = visibility.Words]( RDG::PassBuilder& pass )
                 { m_GrassVisibility.DeclareDepthBindings( pass, words ); } );
        }
        // GRASS-VIS phase 2 (@p postOcclusion): the same two nodes over phase 2's records, after this frame's HZB;
        // the words still hold phase 1's winners, and the G-buffer depth they resolved rejects what lies behind.
        const Slice slice = postOcclusion ? Slice::All : Slice::Rest;
        AddRaster(
             graph, postOcclusion ? "Grass: Visibility Raster Post-Occlusion" : "Grass: Visibility Raster", depthOnly,
             {}, RDG::LoadOp::Load(), {},
             [meshRenderer, postOcclusion, slice]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderGrassVisibilityRasterManual( context, postOcclusion, slice ); },
             [meshRenderer, view, words = visibility.Words, postOcclusion, slice, bladeSetup]( RDG::PassBuilder& pass )
             {
                 if ( bladeSetup.IsValid() )
                     pass.Read( bladeSetup, RDG::Access::StorageRead );
                 meshRenderer->DeclareGrassVisibilityRasterDraws( pass, view, words, postOcclusion, slice );
             } );
        if ( postOcclusion )
            return;
        AddRaster(
             graph, "Grass: Visibility Depth", depthOnly, {}, RDG::LoadOp::Load(), {},
             [this]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return m_GrassVisibility.RecordDepth( context ); },
             [this, words = visibility.Words]( RDG::PassBuilder& pass )
             { m_GrassVisibility.DeclareDepthBindings( pass, words ); } );
    }

    void
    SceneRendererImpl::AddFrameGrassVisibilityResolve( RDG::Builder& graph, FrameTextures& textures,
                                                       System::MeshRenderer*                         meshRenderer,
                                                       const VirtualGeometry::VisibilityBufferFrame& visibility )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Foliage );
        // Two triangles per screen tile per blade section over the camera's list, the tiles that hold none of the
        // section's rows collapsed in its vertex stage (FPS-GRASS-RESOLVE; UE 5 Nanite material tile culling):
        // "Grass: Visibility Classify" reads every word once after phase 2's raster and writes the tiles' records
        // and the draws' instance count. Phase 2 appended its slots to the
        // same ids (GrassGenerate PostOcclusion), so phase 1's draws name every word's row. The G-buffer depth
        // holds the phase-1 words' depth ("Grass: Visibility Depth") and phase 2's meshes; the resolve writes each
        // word's own depth CloserOrEqual, so a phase-2 mesh in front keeps its texel.
        const auto targets = TargetsOf( textures, m_GBuffer, "GBuffer", "Grass: Visibility Resolve" );
        // VG-SW-RASTER R2: the classify, the material depth and the depth pass run for the grass's sections, the
        // VG's SW rows, or both; each resolve below only for the rows it owns.
        if ( !targets || meshRenderer == nullptr ||
             ( !meshRenderer->DrawsGrassVisibility() && !visibility.HasVirtualGeometryRows() ) )
            return;
        // GRASS-VIS-MESH-2: the blades and the mesh grass resolve in passes of their own, so the profile states
        // each one's price ("Grass: Mesh Visibility Resolve" is what the mesh grass pays instead of the masked depth
        // prepass + EQUAL G-buffer pair); a frame without a section of one path adds no pass for it.
        struct ResolvePass
        {
            const char*    Name;
            MeshVertexPath Path;
        };
        // FPS-GRASS-RESOLVE-2 (Ghost of Tsushima, GDC 2021): every drawn blade evaluated once - its curve now and
        // one wind step before, width, card and strip level - by each phase's "Grass: Blade Setup" before its
        // raster (AddFrameGrassBladeSetup); the blade resolve reads those records. A refused records buffer leaves
        // the shape's Lists.y 0 and binds none, and the raster places no blade: logged, never a silent stand-in.
        const RDG::BufferRef bladeSetup =
             m_Systems.Grass != nullptr ? m_Systems.Grass->BladeSetupRef() : RDG::BufferRef{};
        m_GrassVisibility.AddClassify( graph, visibility );
        // FPS-GRASS-RESOLVE (UE 5 Nanite EmitMaterialDepth + the material pass's depth EQUAL): the material depth
        // of each won pixel's section, tested EQUAL by every resolve on its own depth target, so the hardware
        // drops another section's pixels and a pixel a nearer mesh holds before the fragment stage; then the
        // phase-2 words' depth into the G-buffer depth (the resolves write no depth), CloserOrEqual as they did.
        RasterTargets depthOnly;
        depthOnly.Depth = targets->Depth;
        const RDG::TextureRef materialDepth =
             m_GrassVisibility.AddMaterialDepth( graph, visibility, targets->Depth );
        if ( !materialDepth.IsValid() )
            return;
        AddRaster(
             graph, "Grass: Visibility Depth Post-Occlusion", depthOnly, {}, RDG::LoadOp::Load(), {},
             [this]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return m_GrassVisibility.RecordDepth( context ); },
             [this, words = visibility.Words]( RDG::PassBuilder& pass )
             { m_GrassVisibility.DeclareDepthBindings( pass, words ); } );
        RasterTargets resolveTargets = *targets;
        resolveTargets.Depth         = materialDepth;
        constexpr std::array<ResolvePass, 2> kResolvePasses{
             ResolvePass{ "Grass: Visibility Resolve", MeshVertexPath::GrassBlade },
             ResolvePass{ "Grass: Mesh Visibility Resolve", MeshVertexPath::Instanced } };
        // GRASS-FLICKER-FINAL: both grass resolves carry "Grass.BladeEdge" as their last colour slot (output
        // location 6, Shaders Common/BladeEdgeCoverage.glslh; GrassBladeResolveLayout): a blade writes its hull, a
        // masked card its clip line, an unmasked card kBladeEdgeNone. The target is declared once, ahead of the
        // first grass resolve the frame adds, at the extent the grass resolves at, and read by "Grass: Edge
        // Composite" before the frame's anti-aliasing (FrameTransients::BladeEdge; View/BladeEdgeComposite.hpp).
        // A frame that adds no grass resolve has no such target and no composite. The virtual geometry resolve
        // below keeps resolveTargets, without it.
        const bool drawsGrass = std::ranges::any_of( kResolvePasses, [meshRenderer]( const ResolvePass& resolve )
                                                     { return meshRenderer->DrawsGrassVisibility( resolve.Path ); } );
        RasterTargets grassTargets;
        bool          edgeDeclared = false;
        if ( drawsGrass )
        {
            const Common::ResultStr<RDG::TextureDesc> extentOf = graph.GetTextureDesc( materialDepth );
            if ( extentOf )
            {
                textures.Transients.BladeEdge = CreateBladeEdgeTarget( graph, extentOf.GetValue().Size );
                // The clear to kBladeEdgeNone is a node of its own and both resolves LOAD the slot: were the clear
                // a resolve's, a fault of that resolve would leave the target without contents and cull the
                // composite - and with it the scene colour of everything after (RDG/RDGFault.hpp). This way a
                // faulted resolve leaves "no grass owns any pixel", which the composite passes through unchanged.
                RasterTargets clearTargets;
                clearTargets.Colors.push_back( textures.Transients.BladeEdge );
                const std::array<RDG::LoadOp, 1> clearLoads{
                     RDG::LoadOp{ RDG::LoadAction::Clear, kBladeEdgeNoneClear } };
                AddRaster( graph, "Grass: Blade Edge Clear", clearTargets, clearLoads, RDG::LoadOp::Load(), {},
                           []( const RDG::PassContext& ) -> Common::BoolResultStr { return BOOLSUCCESS; } );
                grassTargets = resolveTargets;
                grassTargets.Colors.push_back( textures.Transients.BladeEdge );
                edgeDeclared = true;
            }
            else
                LOG_ERROR( "[SceneRenderer] the grass visibility resolves are not recorded: the extent of their "
                           "depth target is unknown, so 'Grass.BladeEdge' cannot be declared: {}",
                           extentOf.GetError() );
        }
        for ( const ResolvePass& resolve : kResolvePasses )
        {
            if ( !edgeDeclared || !meshRenderer->DrawsGrassVisibility( resolve.Path ) )
                continue;
            const MeshVertexPath path = resolve.Path;
            AddRaster(
                 graph, resolve.Name, grassTargets, textures.ColorLoads( grassTargets, RDG::LoadOp::Load() ),
                 RDG::LoadOp::Load(), {},
                 [meshRenderer, path]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshRenderer->RenderGrassVisibilityResolveManual( context, path ); },
                 [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() ), words = visibility.Words,
                  args = visibility.ResolveArgs, path, bladeSetup]( RDG::PassBuilder& pass )
                 {
                     // The setup records, read through bound blocks (GpuInstancedRenderData::SetupRecords): a
                     // blade's through GrassBladeSetupRecords at its raster-stream row
                     // (FPS-GRASS-BLADE-SETUP-BIND), a mesh instance's through GrassMeshSetup at
                     // GrassMeshVisibilityData Slots.z (FPS-GRASS-MESH-SETUP-5).
                     if ( bladeSetup.IsValid() )
                         pass.Read( bladeSetup, RDG::Access::StorageRead );
                     meshRenderer->DeclareGrassVisibilityResolveDraws( pass, view, words, args, path );
                 } );
        }
        // VG-SW-RASTER R1 (UE 5 Nanite's material pass over VisBuffer64): the software raster's words, shaded per
        // G-buffer IndirectGroup through its `.VisibilityResolve.Binned.VirtualGeometry` cell on the same material
        // depth (VgMaterialDepth stamped each VG pixel with its group's value), EQUAL. Their depth is already in
        // the G-buffer depth ("Grass: Visibility Depth" of every word).
        if ( !visibility.HasVirtualGeometryRows() )
            return;
        const System::MeshRenderer::VirtualGeometryResolveInputs vgInputs{
             .Visibility      = visibility.Words,
             .ResolveArgs     = visibility.ResolveArgs,
             .VisibleClusters = visibility.VgVisibleClusters,
             .Clusters        = visibility.VgGroups.Clusters,
             .Dags            = visibility.VgGroups.Dags,
             .PrimitiveDraws  = visibility.VgGroups.PrimitiveDraws,
             .FirstRow        = visibility.VgFirstRow,
             .RowCount        = visibility.VgRowCount };
        AddRaster(
             graph, "VirtualGeometry: Visibility Resolve", resolveTargets,
             textures.ColorLoads( *targets, RDG::LoadOp::Load() ), RDG::LoadOp::Load(), {},
             [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderVirtualGeometryVisibilityResolve( context ); },
             [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() ), vgInputs]( RDG::PassBuilder& pass )
             { meshRenderer->DeclareVirtualGeometryVisibilityResolve( pass, view, vgInputs ); } );
    }

    void SceneRendererImpl::AddFrameGrassPostOcclusion( RDG::Builder& graph, FrameTextures& textures,
                                                        System::MeshRenderer* meshRenderer, const ViewFrame& frame,
                                                        const VirtualGeometry::VisibilityBufferFrame& visibility )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Foliage );
        // GRASS-VIS phase 2 (UE two-phase occlusion): the grass last frame's HZB held back from the camera, tested
        // against this frame's furthest HZB of the phase-1 depth (built by AddFrameDrawBinsPostOcclusion), then
        // drawn into the same G-buffer: the visibility buffer's sections by a second raster and resolve, the rest
        // by their cells. None built this frame (GRASS-VIS-6): the candidates are drawn untested - phase 1 kept
        // them out on last frame's depth alone, so dropping them would lose grass on the frame's own say-so.
        auto* grass = m_Systems.Grass.get();
        if ( grass == nullptr || meshRenderer == nullptr || m_ViewProfile.SceneCapture )
            return;
        const std::optional<glm::uvec2> hzbSize = m_FrameFurthestHzb.IsValid()
                                                       ? FrameHzbSize( graph, textures )
                                                       : std::optional<glm::uvec2>{};
        const RDG::TextureRef hzb = hzbSize ? m_FrameFurthestHzb : RDG::TextureRef{};
        const glm::uvec3      extent =
             hzbSize ? glm::uvec3( *hzbSize,
                                   static_cast<uint32_t>( std::bit_width( std::max( hzbSize->x, hzbSize->y ) ) ) )
                     : glm::uvec3( 0u );
        if ( !grass->AddFramePostOcclusion( graph, hzb, frame.ViewProjection, extent ) )
            return;
        if ( const auto targets = TargetsOf( textures, m_GBuffer, "GBuffer", "Grass: GBuffer Post-Occlusion" ) )
        {
            // PHASE 2'S GRASS DEPTH PASS (GRASS-VIS-13; UE two-pass occlusion with r.EarlyZPass: the grass HISM by
            // the rule of every mesh): the G-buffer's depth LOADed, the phase-2 sections EarlyZAdmits write their
            // clipped depth; "Grass: GBuffer Post-Occlusion" draws them EQUAL, without writes or clip. A node of its
            // own, not "Deferred: Depth Prepass Post-Occlusion": that one runs before AddFramePostOcclusion above
            // wrote phase 2's records, and only when the bins test this frame's HZB.
            if ( meshRenderer->DrawsEarlyZ() )
            {
                RasterTargets depthOnly;
                depthOnly.Depth = targets->Depth;
                AddRaster(
                     graph, "Grass: Depth Prepass Post-Occlusion", depthOnly, {}, RDG::LoadOp::Load(), {},
                     [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
                     { return meshRenderer->RenderGrassDepthPostOcclusionManual( context ); },
                     [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
                     { meshRenderer->DeclareGrassDepthPostOcclusionDraws( pass, view ); } );
            }
            AddRaster(
                 graph, "Grass: GBuffer Post-Occlusion", *targets,
                 textures.ColorLoads( *targets, RDG::LoadOp::Load() ), RDG::LoadOp::Load(), {},
                 [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return meshRenderer->RenderGrassGBufferPostOcclusionManual( context ); },
                 [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
                 { meshRenderer->DeclareGrassGBufferPostOcclusionDraws( pass, view ); } );
        }
        if ( visibility.IsValid() )
            AddFrameGrassVisibility( graph, textures, meshRenderer, visibility, true );
    }

    void SceneRendererImpl::AddFrameTerrainGBuffer( RDG::Builder& graph, FrameTextures& textures )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Landscape );
        // Its own row, so the ground's G-buffer cost reads as a pass line (the forward path's is the
        // graph's "TerrainPass"). LOAD: the meshes' G-buffer node cleared it; the graph merges the two into
        // one render pass.
        const auto targets = TargetsOf( textures, m_GBuffer, "GBuffer", "TerrainGBuffer" );
        if ( !targets )
            return;
        // NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast): the key names this exact type
        auto* terrain = m_Systems.Terrain.get();
        AddRaster(
             graph, "TerrainGBuffer", *targets, textures.ColorLoads( *targets, RDG::LoadOp::Load() ),
             RDG::LoadOp::Load(), {}, [terrain]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return terrain->RenderGBufferManual( context ); },
             // The view's inputs as they stand AFTER "Deferred: Decals" (AddFrameGBuffer): the DBuffer it wrote.
             [terrain, view = SceneViewInputsOf( textures.GraphRefs() )]( RDG::PassBuilder& pass )
             {
                 DESERT_PROFILE_SCOPE( "Terrain: GBuffer setup" );
                 terrain->DeclareGBufferDraws( pass, view );
             } );
        // NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)
    }

    void SceneRendererImpl::AddFrameForwardDepthNormal( RDG::Builder& graph, FrameTextures& textures,
                                                        System::MeshRenderer* meshRenderer )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::BasePass );
        // The generic queue's opaque draws are shaded forward over the composite, but the screen passes that run
        // before it (the ray-traced sun trace above all, which reads G-buffer depth + normal) must see them: their
        // depth and normal go into the G-buffer here, UE's depth prepass for what the base pass does not draw.
        // LOAD on the static/terrain G-buffer; each program writes only the normal slot (reflection masks the
        // others), and AddFrameDepthResolve then copies this depth to the scene target.
        const auto targets = TargetsOf( textures, m_GBuffer, "GBuffer", "Deferred: Forward Depth/Normal" );
        if ( !targets || meshRenderer == nullptr )
            return;
        AddRaster(
             graph, "Deferred: Forward Depth/Normal", *targets,
             textures.ColorLoads( *targets, RDG::LoadOp::Load() ), RDG::LoadOp::Load(), {},
             [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderForwardDepthNormalManual( context ); },
             [meshRenderer, view = SceneViewInputsOf( textures.GraphRefs() ),
              rayTracedSun = SunShadowIsScreenMask(), localShadowMasks = LocalShadowsAreScreenMask(),
              virtualLocal = LocalShadowsAreVirtual()]( RDG::PassBuilder& pass ) {
                 meshRenderer->DeclareForwardDepthNormalDraws( pass, view, rayTracedSun, localShadowMasks,
                                                               virtualLocal );
             } );
    }

    void SceneRendererImpl::AddFrameGeneric( RDG::Builder& graph, FrameTextures& textures,
                                             System::MeshRenderer* meshRenderer,
                                             const RDG::TextureRef sunShadowMask,
                                             const RDG::TextureRef localShadowMasks )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Lighting );
        const auto targets = TargetsOf( textures, m_TargetFramebuffer, "SceneColor", "Deferred: Generic" );
        if ( !targets || meshRenderer == nullptr )
            return;
        // The frame's draw list, built in the setup with one binding block per material (the scene/view inputs -
        // cascades, environment cubes, BRDF LUT, cloud shadow map - bound where its shader has slots for them).
        SceneViewInputs view = SceneViewInputsOf( textures.GraphRefs() );
        // Under the frame's ray-traced sun the RT permutations read the mask; a trace pass that could not be
        // declared (AddFrameRayTracedSunShadow logged it) leaves the sun unshadowed, as in the composite.
        if ( SunShadowIsScreenMask() )
            view.SunShadowMask = sunShadowMask.IsValid() ? sunShadowMask : textures.GraphRefs().System.White;
        // Under ray-traced local shadows the opaque programs read the masks in place of the atlas (the prepass chose
        // the same permutation by LocalShadowsAreScreenMask). The masks exist whenever the frame traced them
        // (AddFrameRayTracedLocalShadows packs at least one layer); a pack that failed (logged there) leaves them
        // invalid and the draws on the atlas program - no stand-in array is read in place of a missing mask.
        if ( LocalShadowsAreScreenMask() )
            view.LocalShadowMasks = localShadowMasks;
        AddRaster(
             graph, "Deferred: Generic", *targets, textures.ColorLoads( *targets, RDG::LoadOp::Load() ),
             RDG::LoadOp::Load(), {}, [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderGenericManual( context ); },
             [meshRenderer, view]( RDG::PassBuilder& pass ) { meshRenderer->DeclareGenericDraws( pass, view ); } );
    }

    bool SceneRendererImpl::RefractionIsHardwareTraced() const
    {
        using namespace Common::Scalability;
        return QualityState::Resolved().As<int>( Parameter::TranslucencyRefraction ) ==
                    static_cast<int>( System::TranslucencyRefractionMethod::HardwareTraced ) &&
               m_RenderPath == Core::RenderPath::Deferred && m_GBuffer && !PathTraced( m_RenderMethods ) &&
               m_ViewProfile.ScreenSpaceReflections;
    }

    bool SceneRendererImpl::TranslucentFrontLayerRequired() const
    {
        // The layer's reflections are on only where they can run: the view traces the screen with one of the
        // three screen-trace methods (the SSR renderer's, SceneRenderer.cpp `ssr`); a preview, thumbnail or
        // Captures view draws no layer nobody reads.
        using Common::Scalability::ReflectionMethod;
        const ReflectionMethod method = m_RenderMethods.Reflections.Effective;
        const bool             screenTrace =
             m_ViewProfile.ScreenSpaceReflections &&
             ( method == ReflectionMethod::ScreenSpace || method == ReflectionMethod::SoftwareTraced ||
               method == ReflectionMethod::HardwareTraced );
        return ( screenTrace && TranslucentFrontLayerReflections() ) || RefractionIsHardwareTraced();
    }

    bool SceneRendererImpl::ViewRayTracingSceneRequired() const
    {
        return RayTracing::RayTracingSceneRequired( m_RenderMethods ) || RefractionIsHardwareTraced();
    }

    RDG::TextureRef SceneRendererImpl::AddFrameRayTracedRefraction( RDG::Builder& graph, FrameTextures& textures,
                                                                    const std::vector<RDG::TextureRef>& gbuffer,
                                                                    const FrameFrontLayer&              frontLayer,
                                                                    const RDG::TextureRef               sceneCopy,
                                                                    const ViewFrame&                    frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Translucency );
        using namespace Common::Scalability;
        // The front layer and the TLAS were asked for by the same predicate (TranslucentFrontLayerRequired,
        // ViewRayTracingSceneRequired); a device without a ray tracing pipeline never resolves HardwareTraced.
        if ( !RefractionIsHardwareTraced() )
        {
            m_ReportedRayTracedRefraction.clear();
            return {};
        }
        // Every refusal is said once per reason; the view stays ScreenSpace (the glass bends the scene copy).
        const auto refuse = [this]( const std::string& why ) -> RDG::TextureRef
        {
            if ( why != m_ReportedRayTracedRefraction )
            {
                m_ReportedRayTracedRefraction = why;
                LOG_ERROR( "[SceneRenderer] Translucency.Refraction HardwareTraced: {} - the glass refracts the "
                           "scene copy (ScreenSpace)",
                           why );
            }
            return {};
        };
        // No translucent surface visible this frame: nothing to refract through.
        if ( !frontLayer.Depth.IsValid() || !frontLayer.Normal.IsValid() )
            return {};
        if ( !sceneCopy.IsValid() )
            return refuse( "a hit the view sees is lit from this frame's scene copy, which this frame did not make" );
        // One hit lighting path on every tier: hits lit in place, whatever Reflections.HitLighting says. The pass
        // traces a ray tracing pipeline over the hit group table.
        const GlobalIllumination::Pipeline tracer = System::RayTracedTranslucencyTracer();
        if ( const Common::BoolResultStr built = BuildReflectionHitGroups(); !built )
            return refuse( built.GetError() );
        if ( const Common::BoolResultStr made =
                  m_RayTracedTranslucency.EnsurePipeline( tracer, m_ReflectionHitGroups.Templates );
             !made )
            return refuse( made.GetError() );
        auto reads = MakeHitLitReads( graph, textures, tracer, true, gbuffer, frame );
        if ( !reads )
            return refuse( reads.GetError() );
        const auto desc = graph.GetTextureDesc( gbuffer[0] ); // MakeHitLitReads checked the G-buffer's size
        if ( !desc )
            return refuse( desc.GetError() );

        const ShaderProtocols::Camera cameraBlock = ShaderProtocols::MakeCameraUB( frame );
        const RDG::BufferRef          camera      = graph.CreateBuffer( RDG::BufferDesc{ sizeof( cameraBlock ) },
                                                                        "Translucency.RayTracedRefraction.CameraUB" );
        graph.QueueBufferUpload( camera, std::as_bytes( std::span<const ShaderProtocols::Camera>( &cameraBlock, 1 ) ) );

        const uint32_t                            fullWidth  = desc.GetValue().Size.Width;
        const uint32_t                            fullHeight = desc.GetValue().Size.Height;
        const System::RayTracedTranslucencyInputs inputs{
             .FrontLayer  = { .Normal = frontLayer.Normal, .Depth = frontLayer.Depth },
             .Camera      = camera,
             .OpaqueDepth = textures.Depth( m_GBuffer, "GBuffer" ),
             .HitLighting = reads.ExtractValue(),
             .SceneCopy   = sceneCopy,
             .FullWidth   = fullWidth,
             .FullHeight  = fullHeight,
             .Width       = System::RayTracedTranslucencyLaunchSize( fullWidth ),
             .Height      = System::RayTracedTranslucencyLaunchSize( fullHeight ) };
        const ShaderPush::RayTracedTranslucencyPush push{
             .InvJitteredViewProjection = frame.InvJitteredViewProjection,
             .CameraPosition            = glm::vec4( frame.CameraPosition, frame.PreExposure ),
             .MaxRayDistance            = System::kRayTracedTranslucencyMaxRayDistance,
             .MaxRoughness              = System::kRayTracedTranslucencyMaxRoughness,
             .MaxInterfaces             = static_cast<uint32_t>(
                  QualityState::Resolved().As<int>( Parameter::TranslucencyRefractionMaxInterfaces ) ),
             .FrameIndex = static_cast<uint32_t>( SceneResources::ViewNoiseFrame( frame ) ),
             .Composite  = static_cast<uint32_t>(
                  QualityState::Resolved().As<int>( Parameter::TranslucencyRefractionComposite ) ) };
        auto traced = m_RayTracedTranslucency.AddPass( graph, inputs, push );
        if ( !traced )
            return refuse( traced.GetError() );
        m_ReportedRayTracedRefraction.clear();
        return traced.ExtractValue().Radiance;
    }

    void SceneRendererImpl::AddFrameGlass( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef sceneCopy,
                                           System::MeshRenderer* meshRenderer, const FrameFrontLayer& frontLayer )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Translucency );
        if ( !sceneCopy.IsValid() || meshRenderer == nullptr )
            return;
        const auto targets = TargetsOf( textures, m_TargetFramebuffer, "SceneColor", "Deferred: Glass" );
        if ( !targets )
            return;
        // The glass samples the scene copy for its refraction and the scene/view inputs its shader has slots for:
        // its binding block, declared here (the block entries are the node's reads), resolved in the body.
        const SceneViewInputs view = SceneViewInputsOf( textures.GraphRefs() );
        // No front layer this frame: the graph's black texture for both, which the glass reads as "the sky alone".
        const RDG::TextureRef                              black = textures.GraphRefs().System.Black;
        const System::MeshRenderer::GlassFrontLayer glassFront{
             .Reflection = frontLayer.Reflection.IsValid() ? frontLayer.Reflection : black,
             .Depth      = frontLayer.Depth.IsValid() ? frontLayer.Depth : black,
             // No traced refraction: transparent black (a = 0: the glass bends the scene copy, the ScreenSpace
             // tier); `black` is opaque, its a = 1 would read as a traced answer of black.
             .Refraction = frontLayer.Refraction.IsValid() ? frontLayer.Refraction
                                                           : textures.GraphRefs().System.TransparentBlack };
        AddRaster(
             graph, "Deferred: Glass", *targets, textures.ColorLoads( *targets, RDG::LoadOp::Load() ),
             RDG::LoadOp::Load(), {}, [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderGlassManual( context ); },
             [meshRenderer, sceneCopy, view, glassFront]( RDG::PassBuilder& pass )
             { meshRenderer->DeclareGlassBindings( pass, sceneCopy, view, glassFront ); } );
    }

    void SceneRendererImpl::AddFrameWater( RDG::Builder& graph, FrameTextures& textures, RDG::TextureRef sceneCopy,
                                           const FrameFrontLayer& frontLayer )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::Water );
        auto* water = m_Systems.Water.get();
        if ( water == nullptr || ( !water->HasDraws() && !water->HasUnderwater() ) || !sceneCopy.IsValid() )
            return;
        const auto targets = TargetsOf( textures, m_TargetFramebuffer, "SceneColor", "Deferred: Water" );
        if ( !targets )
            return;
        // LOAD colour and depth: the water is depth-tested against the composited opaque scene and writes its own
        // depth, so the glass, the clouds and the particles after it see the surface (the clouds through their
        // composite's depth test when they were marched early against the G-buffer depth, CloudComposite.shader).
        // It samples the opaque scene's copy (refraction) and the G-buffer depth (SceneViewInputs::SceneDepth: the
        // bottom, a different image from the scene target's depth it writes - UE's
        // SceneDepthWithoutSingleLayerWater). It fogs itself at its own depth (the opaque fog ran before it;
        // Mesh/Surface/SceneFog.glslh, bound by name through BindSceneViewInputs).
        const SceneViewInputs view = SceneViewInputsOf( textures.GraphRefs() );
        // The surface cell's scene blocks (camera, sun, sky cubes, sky look), as the mesh draws get them.
        auto* meshRenderer = m_Systems.Mesh.get();
        if ( meshRenderer == nullptr )
            return;
        const SceneFrameBinding frame = meshRenderer->CaptureFrameState( GetViewFrame() );
        // No front layer this frame: the graph's black texture for both (as the glass), "no trace".
        const RDG::TextureRef black           = textures.GraphRefs().System.Black;
        const RDG::TextureRef frontReflection = frontLayer.Reflection.IsValid() ? frontLayer.Reflection : black;
        const RDG::TextureRef frontDepth      = frontLayer.Depth.IsValid() ? frontLayer.Depth : black;
        // THE UNDERWATER VOLUME (WATER-UNDERWATER) first: over the opaque scene where the near plane is under the
        // water, reading the copy (the target as it is) and the G-buffer depth; the surface is drawn over it.
        if ( water->HasUnderwater() )
        {
            const RDG::BufferRef underwaterUB = water->UploadUnderwater( graph, frame );
            AddRaster(
                 graph, "Deferred: Underwater", *targets, textures.ColorLoads( *targets, RDG::LoadOp::Load() ),
                 RDG::LoadOp::Load(), {}, [water]( const RDG::PassContext& context ) -> Common::BoolResultStr
                 { return water->RenderUnderwaterManual( context ); },
                 [water, sceneCopy, view, underwaterUB]( RDG::PassBuilder& pass )
                 { water->DeclareUnderwater( pass, sceneCopy, view, underwaterUB ); } );
        }
        if ( !water->HasDraws() )
            return;
        const System::WaterFrameRefs waterRefs = FrameWater( graph, textures );
        if ( !waterRefs.IsValid() )
            return;
        AddRaster(
             graph, "Deferred: Water", *targets, textures.ColorLoads( *targets, RDG::LoadOp::Load() ),
             RDG::LoadOp::Load(), {}, [water]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return water->RenderManual( context ); },
             [water, sceneCopy, waterRefs, frontReflection, frontDepth, view, frame]( RDG::PassBuilder& pass )
             { water->DeclareDraws( pass, sceneCopy, waterRefs, frontReflection, frontDepth, view, frame ); } );
    }

    System::WaterFrameRefs SceneRendererImpl::FrameWater( RDG::Builder& graph, FrameTextures& textures )
    {
        auto* const            water = m_Systems.Water.get();
        const ViewFrame* const frame = GetViewFrame();
        if ( water == nullptr || frame == nullptr )
            return {};
        if ( const System::WaterFrameRefs recorded = water->RecordedFrame( graph ); recorded.IsValid() )
            return recorded;
        // Every one left sampled by the water's graphics stages for the next frame.
        const auto imported = [&]( const std::shared_ptr<Image2D>& image, const char* name, const RDG::Access access )
        { return image != nullptr ? textures.Import( image, name, access ) : RDG::TextureRef{}; };
        System::WaterFrameImports imports;
        imports.River = imported( water->GetRiverFlow(), "Water.River", RDG::Access::SampledGraphics );
        if ( water->FrameWavesAreFFT() )
            imports.Spectrum = imported( water->GetFFTInitialSpectrum(), "Water.H0", RDG::Access::SampledCompute );
        imports.FoamHistory = imported( water->GetFoamHistory(), "Water.FoamHistory", RDG::Access::SampledGraphics );
        imports.FoamTarget  = imported( water->GetFoamTarget(), "Water.Foam", RDG::Access::SampledGraphics );
        imports.Black       = textures.GraphRefs().System.Black;
        return water->AddFramePasses( graph, imports, static_cast<float>( frame->TimeSeconds ) );
    }

#if DESERT_DEV_INSTRUMENTS
    void SceneRendererImpl::AddFrameOverdraw( RDG::Builder& graph, FrameTextures& textures )
    {
        auto* meshRenderer = m_Systems.Mesh.get();
        if ( meshRenderer == nullptr || !meshRenderer->EnsureOverdrawPass() )
            return;
        const auto accum =
             TargetsOf( textures, meshRenderer->GetOverdrawFramebuffer(), "Overdraw", "Debug: Overdraw" );
        const auto scene = TargetsOf( textures, m_TargetFramebuffer, "SceneColor", "Debug: Overdraw Resolve" );
        if ( !accum || !scene || accum->Colors.empty() )
            return;
        AddRaster(
             graph, "Debug: Overdraw", *accum,
             textures.ColorLoads( *accum, RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) ),
             RDG::LoadOp::ClearDepth( Core::kDepthClear ), {},
             [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RenderOverdrawAccumManual( context ); },
             [meshRenderer]( RDG::PassBuilder& pass ) { meshRenderer->DeclareOverdrawDraws( pass ); } );
        // The accumulation is read through the resolve's block (its OverdrawTexture entry is the node's read).
        AddRaster(
             graph, "Debug: Overdraw Resolve", *scene, textures.ColorLoads( *scene, RDG::LoadOp::Load() ),
             RDG::LoadOp::Load(), {}, [meshRenderer]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return meshRenderer->RecordOverdrawResolve( context ); },
             [meshRenderer, overdraw = accum->Colors[0]]( RDG::PassBuilder& pass )
             { meshRenderer->DeclareOverdrawResolve( pass, overdraw ); } );
    }
    void SceneRendererImpl::AddFrameVirtualGeometryClusters( RDG::Builder& graph, FrameTextures& textures )
    {
        // This frame's cluster cut (AddFrameVirtualGeometry): nothing to draw without one.
        const ViewFrame* view = GetViewFrame();
        if ( view == nullptr || !m_FrameVirtualGeometry || !m_FrameDrawBins )
            return;
        if ( !m_VirtualGeometryClusterView )
            m_VirtualGeometryClusterView = std::make_unique<VirtualGeometry::ClusterView>();
        if ( !m_VirtualGeometryClusterView->Ensure() )
            return;
        const VirtualGeometry::VirtualMeshBuffers buffers =
             VirtualGeometry::VirtualMeshTable::Get().Import( graph );
        const auto scene =
             TargetsOf( textures, m_TargetFramebuffer, "SceneColor", "Debug: Virtual Geometry Clusters" );
        if ( !scene )
            return;
        const FrameDrawBins&                   bins = *m_FrameDrawBins;
        const FrameVirtualGeometry&            cut  = *m_FrameVirtualGeometry;
        const VirtualGeometry::ClusterViewDraw draw{ .Clusters       = buffers.Clusters,
                                                     .Dags           = buffers.Dags,
                                                     .Primitives     = bins.Scene.Primitives,
                                                     .Instances      = bins.Scene.Instances,
                                                     .PrimitiveDraws = bins.Upload.Passes[cut.Pass].PrimitiveDraws,
                                                     .DrawSlots      = bins.Upload.Passes[cut.Pass].DrawSlots,
                                                     .SubmeshTransforms = bins.Upload.SubmeshTransforms,
                                                     .VisibleClusters   = cut.VisibleClusters,
                                                     .RasterArgs        = cut.RasterArgs,
                                                     .VisibleCapacity   = cut.VisibleCapacity,
                                                     .ViewProjection    = view->JitteredViewProjection };
        // LOAD colour and depth: the clusters are depth-tested against the composited scene and write no depth.
        VirtualGeometry::ClusterView* const clusterView = m_VirtualGeometryClusterView.get();
        AddRaster(
             graph, "Debug: Virtual Geometry Clusters", *scene, textures.ColorLoads( *scene, RDG::LoadOp::Load() ),
             RDG::LoadOp::Load(), {}, [clusterView]( const RDG::PassContext& context ) -> Common::BoolResultStr
             { return clusterView->Record( context ); },
             [clusterView, draw]( RDG::PassBuilder& pass ) { clusterView->Declare( pass, draw ); } );
    }
#endif // DESERT_DEV_INSTRUMENTS
} // namespace Desert::Graphic
