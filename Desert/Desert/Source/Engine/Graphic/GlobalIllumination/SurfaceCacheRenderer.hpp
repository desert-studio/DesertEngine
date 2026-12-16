#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Engine/Graphic/Clouds/CloudShadowPayload.hpp>
#include <Engine/Graphic/DistanceField/GlobalDistanceField.hpp>
#include <Engine/Graphic/FrameGraphRefs.hpp>
#include <Engine/Graphic/GlobalIllumination/GITracing.hpp>
#include <Engine/Graphic/GlobalIllumination/SurfaceCacheEmissiveLighting.hpp>
#include <Engine/Graphic/GlobalIllumination/SurfaceCacheScene.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/Materials/SceneResources.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RenderMethods.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/Systems/RayTracing/EmissiveLightsFrame.hpp>

#include <Common/Core/Entt.hpp>
#include <glm/glm.hpp>

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Desert::Graphic
{
    class ComputePipeline;
    enum class SurfaceCacheViewLayer : int; // Engine/Graphic/DebugViewState.hpp
    class Framebuffer;
    class GraphicsPipeline;
    class Image;
    class Image2D;
    class Shader;
} // namespace Desert::Graphic

namespace Desert::ShaderResources
{
    class StorageBuffer;
} // namespace Desert::ShaderResources

// THE SURFACE CACHE'S GPU HALF (GI-SURFACE-CACHE-2): the atlases, the capture atlas and the passes that fill and
// show them. UE: FLumenSceneData's atlases + LumenSceneCardCapture.cpp (the capture atlas, then
// CopyCardsToSurfaceCache) + the "Lumen Scene" / "Surface Cache" visualisations (LumenVisualize.cpp).
//
// THE CAPTURE IS THE G-BUFFER PASS, NOT A SHADER OF ITS OWN (UE LumenCardPixelShader writes the same material
// outputs): MeshRenderer draws the card's mesh through the card's orthographic camera with the surface's own
// view-pass G-buffer cell (MeshRenderer::CardCapturePassState) into this renderer's capture framebuffer, whose
// slots are the G-buffer's formats - the layout that pipeline is built against. AddCopyPass then moves each
// captured card's pages out of it into the atlas layers.
namespace Desert::Graphic::SurfaceCache
{
    // ONE PER SCENE (UE: FScene's FLumenSceneData - the Lumen scene is the scene's, a view owns no cards):
    // owned by Graphic::SceneRenderState (GetSurfaceCache), read by every view of that scene (the editor viewports,
    // PIE, which plays in the edited Scene). A reflection capture's face views run none (ViewProfile::SceneCapture).
    class SurfaceCacheRenderer
    {
    public:
        // @p owner: the ledger instance whose rows the cache's device objects are - the scene's
        // (Scene::GetLedgerInstance). Every call that creates one (Initialize, Configure, the programs and view
        // pipelines) opens its scope, whichever view asked first.
        explicit SurfaceCacheRenderer( ResourceOwnerInstance owner );
        SurfaceCacheRenderer( const SurfaceCacheRenderer& )            = delete;
        SurfaceCacheRenderer& operator=( const SurfaceCacheRenderer& ) = delete;

        // UE r.LumenScene.SurfaceCache.CardCaptureAtlas: the frame's captures share one atlas of this side; a
        // card that does not fit waits for the next frame (SurfaceCacheScene::Update packs it).
        static constexpr uint32_t kCaptureAtlasSize = 1024;
        // UE r.LumenScene.SurfaceCache.CardCapturesPerFrame (300): the cap on one frame's captures.
        static constexpr uint32_t kMaxCapturesPerFrame = 256;

        using ImportImage = std::function<RDG::TextureRef( const std::shared_ptr<Image>&, std::string_view )>;

        // The captured layers this renderer owns (SurfaceCache::Layer Depth..Subsurface).
        static constexpr std::array<Layer, 6> kCapturedLayers{ Layer::Depth,  Layer::Albedo,   Layer::Opacity,
                                                               Layer::Normal, Layer::Emissive, Layer::Subsurface };
        // The Emissive layer's slot in kCapturedLayers (and so in m_Layers).
        static constexpr std::size_t kEmissiveLayerSlot = []
        {
            for ( std::size_t i = 0; i < kCapturedLayers.size(); ++i )
                if ( kCapturedLayers[i] == Layer::Emissive )
                    return i;
            return kCapturedLayers.size();
        }();
        static_assert( kEmissiveLayerSlot < kCapturedLayers.size(), "the Emissive layer is a captured layer" );
        // The lit layers: the direct lighting (GI-SURFACE-CACHE-4), the indirect lighting off the world radiance
        // cache (GI-CARD-LOOKUP) and their combine. The radiosity count arrives with the radiosity probes.
        static constexpr std::array<Layer, 3> kLitLayers{ Layer::DirectLighting, Layer::IndirectLighting,
                                                          Layer::FinalLighting };

        // The frame's records as graph buffers, uploaded once and read by every pass of the frame.
        struct FrameBuffers
        {
            RDG::BufferRef Cards;
            RDG::BufferRef Pages;
            RDG::BufferRef MeshCards;
            RDG::BufferRef InstanceRows;  // contract B3: the instance table
            RDG::BufferRef LightingPages; // the pages relit this frame (SceneFrame::LightingPages)
            // The lighting tiles of those pages (AddLightingTilesPass, the async compute path only): the
            // consumers' indirect dispatch + the tile count, and the tile words
            // (Common/SurfaceCacheLightingTiles.glslh). Invalid on the raster path.
            RDG::BufferRef LightingTileArgs;
            RDG::BufferRef LightingTiles;
        };
        // What the card lighting is lit by: THE SAME inputs the deferred composite reads this frame (its scene
        // view inputs - cascades, cloud map, local shadow atlas -, the view's light buffers, the composite's
        // ShadowUB and cloud values, the sun), plus what a texel off screen needs: the world light grid of those
        // light buffers (Lights.WorldGridParams / WorldGridCells, "LightGridWorld") for its light list, and the
        // active GI tracer of the frame for the shadow the view's maps do not hold (GITraceVisibility).
        struct DirectLightingInputs
        {
            SceneViewInputs                 View;
            ViewLightBuffers                Lights;
            SceneResources::ShadowUBData    Shadow{};
            CloudShadowUniforms             Cloud;
            glm::vec4                       LightDir{ 0.0f, -1.0f, 0.0f, 0.0f };
            glm::vec4                       LightColor{ 0.0f };
            // Atmosphere light 1 (the moon): direction its light travels, colour/intensity (0: none).
            glm::vec4                       Light1Dir{ 0.0f, -1.0f, 0.0f, 0.0f };
            glm::vec4                       Light1Color{ 0.0f };
            GlobalIllumination::TracerFrame Tracer;
            // The scene's emissive triangles as lights (GI-EMISSIVE-LIGHTS; RayTracing::EmissiveLightsFrame, the
            // path tracer's one list): required (Valid) under either GI tracer, whose emissive lighting pass
            // (GI-TEMPORAL, EmissiveLighting::kPassName) samples them into its layer ahead of the direct lighting;
            // the list is built from the scene's meshes, a TLAS only adds its hit lookup.
            RayTracing::EmissiveLightsFrame Emissive;
            // The indirect lighting runs this frame (AddIndirectLightingPass after the radiance cache update): a
            // page's FinalLighting keeps the IndirectLighting it last received; otherwise it is direct only.
            bool IndirectLighting = false;
            // The local lights' shadows the cards are lit through: the updating view's frame value
            // (SceneRenderer::LocalLightsReadVirtualPages, the one its page passes were built by): true = the
            // lights read View.Vsm through the DESERT_LOCAL_SHADOW_VSM program, false = the atlas's view table
            // (Lights.ShadowViews).
            bool VirtualLocalShadows = false;
            // GPU-GI-CRITPATH (Scalability GlobalIllumination.SurfaceCacheAsyncRadiosity): true = the pass is
            // compute on the async compute queue over the frame's lighting tiles (FrameBuffers::LightingTiles,
            // UE LumenSceneDirectLighting on async compute), the first of the radiance cache -> surface cache ->
            // screen probes segment; false = the raster pass on the graphics queue (the A/B's old path).
            bool Async = true;
        };
        // What the radiosity (UE LumenRadiosity) is traced and integrated with: the frame's tracer and the GI ray
        // contract's reads - the same a radiance cache probe traces with (WorldRadianceCache::
        // RadianceCacheUpdateInputs: GI frame record, lights, world light grid, sky cube, G-buffer, the cards a
        // hit reads first) - and the world radiance cache of this frame (GlobalIllumination::RadianceCacheFrame's
        // read section): the bounce of a hit no card holds, and the far side of a leaf.
        struct IndirectLightingInputs
        {
            RDG::BufferRef  Params;
            RDG::BufferRef  Indirection;
            RDG::BufferRef  Probes;
            RDG::TextureRef Irradiance;
            RDG::TextureRef Depth;

            GlobalIllumination::TracerFrame       Tracer;
            GlobalIllumination::SurfaceCacheFrame Hits;
            RDG::BufferRef                        GIFrame;
            RDG::BufferRef                        PointLights;
            RDG::BufferRef                        SpotLights;
            // The light function atlas the rows' tiles name (ViewLightBuffers::LightFunctionAtlas); invalid = none.
            RDG::TextureRef                       LightFunctionAtlas;
            RDG::BufferRef                        WorldGridParams;
            RDG::BufferRef                        WorldGridCells;
            RDG::TextureRef                       EnvSpecular;
            RDG::TextureRef                       GBufferDepth;
            RDG::TextureRef                       GBufferA;
            RDG::TextureRef                       GBufferEmissive;
            RDG::TextureRef                       GBufferShadingWord;
            // GPU-GI-CRITPATH (Scalability GlobalIllumination.SurfaceCacheAsyncRadiosity): true = the radiosity
            // trace and the integration run as compute on the async compute queue, in the segment of the radiance
            // cache's update they read and the screen probes' trace that reads their FinalLighting (UE: Lumen
            // scene lighting on async compute), so the graphics queue neither waits on the cache before them nor
            // the async queue on them; false = the raster passes on the graphics queue (the A/B's old path).
            bool Async = true;
        };

        // Shaders, the copy pipeline and the capture framebuffer. A renderer may be made before it is initialised
        // (a reflection capture makes its faces' one cache with the faces; the first face that brings the cache up
        // initialises it), so its holders ask IsInitialized rather than whether it exists.
        [[nodiscard]] Common::BoolResultStr Initialize();
        // The capture framebuffer is the last thing Initialize assigns: true only once everything is.
        [[nodiscard]] bool IsInitialized() const
        {
            return m_CaptureBuffer != nullptr;
        }
        // THE FRAME'S VIEWS, stated by the cache's owner once per engine frame BEFORE any view of the frame opens
        // (Core::Scene::OnUpdate for the scene's cache, ReflectionCaptureRenderer for a capture point's): what the
        // frame's one update is cut from, whichever view runs it (UE: the Lumen scene update gathers every view
        // origin of the family and reads the r.LumenScene settings, never one view's).
        struct FrameViews
        {
            uint64_t Frame = 0;
            // Every view's origin: the cards' distances, so their resolutions and capture order (SurfaceCacheScene::
            // Update). Never empty when stated.
            std::vector<glm::vec3> Origins;
            // The machine's budget (Scalability GlobalIllumination group, QualityState::Resolved).
            SurfaceCacheBudget Budget;
            // The tracer the cards are lit with (their shadow rays): the scene's GI method - its unbound post
            // process settings under the machine's ceiling and the device - when traced, else the software walk
            // every device runs. The updating view records the lighting with it and builds what it reads.
            GlobalIllumination::Pipeline Tracer;
        };
        // States @p origins of engine frame @p engineFrame and resolves the budget and the card tracer from the
        // scene: @p scenePost, its unbound post-process volumes (ResolveViewSettings without a view position, read
        // off the registry by the caller on the game thread), and @p deferred (the scene's rendering path) under
        // the machine's quality and the device catalogue, minus the tracers whose lighting program did not build
        // here (RefuseLightingTracer). RENDER-OWNED (CPU-ONE-SYNC): the views in flight read m_FrameViews and
        // m_Refusals, so Scene::OnUpdate runs this as a render command (RenderTask::Enqueue), in order behind
        // them; a capture face calls it with nothing in flight (RenderTask::CheckRenderStateWrite names any other
        // call).
        void BeginFrame( uint64_t engineFrame, std::vector<glm::vec3> origins,
                         const Core::PostProcessSettings& scenePost, bool deferred );
        // The views stated for @p engineFrame; null when BeginFrame did not run in it.
        [[nodiscard]] const FrameViews* ViewsOf( uint64_t engineFrame ) const
        {
            return m_FrameViews && m_FrameViews->Frame == engineFrame ? &*m_FrameViews : nullptr;
        }
        // @p tracer's lighting program did not build (EnsureLightingProgram failed): the GI methods it serves are
        // refused (for @p reason) for the cache's tracer from the next BeginFrame on (the view refuses them for its own GI).
        void RefuseLightingTracer( const GlobalIllumination::Pipeline& tracer, std::string_view reason );

        // The frame's budget (FrameViews::Budget); a new atlas side recreates the layers and drops every capture.
        // Asked by the view that updates the cache this frame (UpdatedIn false).
        [[nodiscard]] Common::BoolResultStr Configure( const SurfaceCacheBudget& budget );
        // Whether UpdateScene already ran in @p engineFrame: a later view of the frame reads that update.
        [[nodiscard]] bool UpdatedIn( uint64_t engineFrame ) const
        {
            return m_FrameUpdate && m_FrameUpdate->Frame == engineFrame;
        }
        // Whether the atlases exist (Configure ran with a budget): the cache's resident instance, counted by the
        // editor state ("views.surfaceCaches").
        [[nodiscard]] bool IsConfigured() const
        {
            return m_AtlasSize != 0;
        }

        // What a view's frame of the cache works from: the scene's records (SurfaceCacheScene::Update) and whether
        // this call updated the cache - true: the view records the frame's capture, copy, direct and indirect
        // lighting into its graph; false: the frame's update already ran in an earlier graph, the view uploads
        // the same records and reads the same atlases, recording nothing that writes them.
        struct SceneUpdate
        {
            SceneFrame Scene;
            bool       Updated = false;
        };
        // Brings the scene up to @p instances seen from every origin of the frame's views (BeginFrame, required in
        // @p engineFrame), once per @p engineFrame (UPDATED AT MOST ONCE PER ENGINE FRAME, as
        // GlobalDistanceField::AddUpdatePasses): the first call of a frame updates the scene and its caller
        // records the passes that write the atlases; every later one in the same frame - another view of the
        // scene - hands back the frame's records with Updated false and reads the same atlases (UE: one Lumen
        // scene update per scene render, read by all its views). A second update in the frame would capture and
        // relight over what the frame's earlier graph reads.
        // @p lighting is the frame's lighting history key (lights and sky): a significant change from the key the
        // lit pages were last fully relit under (GlobalIllumination::InvalidatesLightingHistory) relights every
        // visible page this frame. @p localLighting is the frame's point and spot lights (ascending Key,
        // SceneRenderer::GatherFrameLocalLighting): one that changed significantly since its region was last relit
        // (GlobalIllumination::UpdateLocalLightingHistory) relights every visible page its region - before and
        // after the change - reaches, this frame; a frame where no light changed relights only the budget's.
        [[nodiscard]] Common::ResultStr<SceneUpdate>
        UpdateScene( std::span<const SceneGroup> groups, uint64_t engineFrame, uint32_t noiseIndex,
                     const GlobalIllumination::LightingHistoryKey&      lighting,
                     std::span<const GlobalIllumination::LocalLighting> localLighting, bool cameraCut );
        // The scene's tables (rows by placement, the row of an instance). Its frame update is UpdateScene's.
        [[nodiscard]] const SurfaceCacheScene& GetScene() const
        {
            return m_Scene;
        }
        [[nodiscard]] const std::shared_ptr<Framebuffer>& GetCaptureBuffer() const
        {
            return m_CaptureBuffer;
        }

        // The capture framebuffer's graph textures (TargetsOf of GetCaptureBuffer): albedo, normal, the shading
        // word (its model and payload: the subsurface colour), emissive and depth of the frame's capture atlas.
        struct CaptureTextures
        {
            RDG::TextureRef Albedo;
            RDG::TextureRef Normal;
            RDG::TextureRef ShadingWord;
            RDG::TextureRef Emissive;
            RDG::TextureRef Depth;
        };
        // UE CopyCardsToSurfaceCache: one 8 x 8 group per tile of every page of the frame's captures.
        [[nodiscard]] Common::BoolResultStr AddCopyPass( RDG::Builder& graph, const ImportImage& import,
                                                         const CaptureTextures& capture, const SceneFrame& frame );
        // The records' tables as graph imports of the persistent device tables (m_RecordTables), written only
        // when @p frame's records are another set than the one they hold; LightingPages uploaded every frame.
        [[nodiscard]] Common::ResultStr<FrameBuffers> UploadRecords( RDG::Builder& graph, const SceneFrame& frame );
        // What a traced hit reads of this frame's cache (GIHitRadiance): @p buffers and the atlas layers.
        [[nodiscard]] GlobalIllumination::SurfaceCacheFrame HitReads( const ImportImage&  import,
                                                                      const FrameBuffers& buffers ) const;
        // The captured Emissive layer as a graph import, under the layer's own Tag ("SurfaceCache.Emissive"): what
        // a radiance cache probe's card hit subtracts when its emission comes from the listed emitters
        // (GI-TEMPORAL2 D). Not configured: no layer, as HitReads (SurfaceCacheFrameMissing names it).
        [[nodiscard]] RDG::TextureRef EmissiveLayer( const ImportImage& import ) const
        {
            if ( m_AtlasSize == 0 )
                return {};
            const std::shared_ptr<Image2D>& layer = m_Layers[kEmissiveLayerSlot];
            return import( layer, layer->GetImageSpecification().Tag );
        }
        // UE LumenSceneDirectLighting's card tiles (SpliceCardPagesIntoTiles): the 8x8 tiles of the frame's
        // LightingPages that hold a captured texel, listed on the async compute queue into @p buffers'
        // LightingTileArgs / LightingTiles, which the three async lighting passes dispatch over. The async path
        // only (Scalability GlobalIllumination.SurfaceCacheAsyncRadiosity); nothing to list, nothing is added.
        [[nodiscard]] Common::BoolResultStr AddLightingTilesPass( RDG::Builder& graph, const ImportImage& import,
                                                                  const SceneFrame& frame, FrameBuffers& buffers );
        // UE LumenSceneDirectLighting: the frame's LightingPages relit into DirectLighting and FinalLighting.
        // Recorded first, on the same queue (GI-TEMPORAL): the emissive lighting pass (EmissiveLighting::kPassName),
        // the emissive triangles' estimate blended into its own layer's history, which the direct lighting reads.
        [[nodiscard]] Common::BoolResultStr AddDirectLightingPass( RDG::Builder& graph, const ImportImage& import,
                                                                   const SceneFrame&           frame,
                                                                   const FrameBuffers&         buffers,
                                                                   const DirectLightingInputs& inputs );
        // UE LumenRadiosity: the frame's LightingPages trace their radiosity probes (SurfaceCacheRadiosityTrace.shader,
        // into the radiosity trace atlas with its history), then integrate them into IndirectLighting and recombine
        // FinalLighting (SurfaceCacheIndirectLighting.shader). After the radiance cache's update.
        [[nodiscard]] Common::BoolResultStr
        AddIndirectLightingPass( RDG::Builder& graph, const ImportImage& import, const SceneFrame& frame,
                                 const FrameBuffers& buffers, const IndirectLightingInputs& inputs );
        // "Surface Cache Atlas": the four captured layers, a quadrant each (albedo, normal, depth, opacity).
        [[nodiscard]] Common::BoolResultStr AddAtlasViewPass( RDG::Builder& graph, const ImportImage& import,
                                                              RDG::TextureRef target );
        // "Lumen Scene": the scene drawn from its cards alone - every captured card's surface (its depth layer
        // placed back into the world) shaded with the cache layer @p layer, depth-tested against the other cards.
        // Albedo is shown as is; the four radiance layers (FinalLighting, DirectLighting, IndirectLighting,
        // RadiosityTrace) raw, scaled by the view's @p preExposure as scene colour is (UE LumenVisualize.usf reads
        // the layer's atlas the same way). A layer outside the enumeration is refused by name.
        [[nodiscard]] Common::BoolResultStr AddSceneViewPass( RDG::Builder& graph, const ImportImage& import,
                                                              RDG::TextureRef target, const SceneFrame& frame,
                                                              const FrameBuffers& buffers, SurfaceCacheViewLayer layer,
                                                              const glm::mat4& viewProjection,
                                                              const glm::vec3& cameraPosition, float preExposure );

        // The direct lighting's program and pipeline for @p tracer's permutation (its shadow rays), built on the
        // first call for that tracer. Asked by the view before the frame's passes, so a permutation that does not
        // build refuses the methods it serves by name (SceneRenderer::AddFrameSurfaceCache, ProgramRefusals).
        // @p virtualLocalShadows: Shadows.Method VirtualMaps - the DESERT_LOCAL_SHADOW_VSM permutation, whose
        // point/spot lights read the view's virtual shadow map (SceneViewInputs::Vsm) in place of the atlas.
        // @p async: the compute program of the async path (SurfaceCacheDirectLightingAsync.shader, Scalability
        // GlobalIllumination.SurfaceCacheAsyncRadiosity), else the raster one.
        [[nodiscard]] Common::BoolResultStr EnsureLightingProgram( const GlobalIllumination::Pipeline& tracer,
                                                                   bool virtualLocalShadows, bool async );
        // The radiosity trace's program and pipeline for @p tracer's permutation, built on the first call for it:
        // the raster one, or with @p async the compute one (SurfaceCacheRadiosityTraceAsync.shader).
        [[nodiscard]] Common::BoolResultStr EnsureRadiosityProgram( const GlobalIllumination::Pipeline& tracer,
                                                                    bool                                async );
        // The emissive lighting's program and pipeline for @p tracer's permutation (its shadow rays), built on the
        // first call for it: the raster one (EmissiveLighting::kShaderName), or with @p async the compute one
        // (kAsyncShaderName). EnsureLightingProgram asks it, so a permutation that does not build refuses the
        // methods it serves as the direct lighting's does.
        [[nodiscard]] Common::BoolResultStr EnsureEmissiveProgram( const GlobalIllumination::Pipeline& tracer,
                                                                   bool                                async );
        // Every variant EnsureLightingProgram, EnsureEmissiveProgram and EnsureRadiosityProgram can acquire
        // (GlobalIllumination::TracerProgramVariants of SurfaceCacheDirectLighting, SurfaceCacheDirectLightingAsync,
        // SurfaceCacheEmissiveLighting, SurfaceCacheEmissiveLightingAsync, SurfaceCacheRadiosityTrace and
        // SurfaceCacheRadiosityTraceAsync), cooked by the package (PackageCook CookShaderVariants).
        [[nodiscard]] static std::vector<Core::CookedProgramVariant> ProgramVariants();

    private:
        // The emissive lighting pass over the frame's LightingPages (AddDirectLightingPass records it first; its
        // checks and programs are that pass's): the estimate blended into m_EmissiveLighting.
        void AddEmissiveLightingPass( RDG::Builder& graph, const ImportImage& import, const SceneFrame& frame,
                                      const FrameBuffers& buffers, const DirectLightingInputs& inputs );
        [[nodiscard]] Common::ResultStr<std::shared_ptr<GraphicsPipeline>>
        ViewPipeline( std::map<std::pair<int, uint32_t>, std::shared_ptr<GraphicsPipeline>>& cache,
                      const std::shared_ptr<Shader>& shader, Core::Formats::ImageFormat format, uint32_t samples,
                      bool depth, std::string_view name );

        SurfaceCacheScene m_Scene;
        // THE RECORDS' DEVICE TABLES (SCENE-CACHE-6; UE FLumenSceneData's card / page buffers live across frames
        // and are written when the scene's cards change): Cards, Pages, MeshCards, InstanceRows. Written when the
        // frame's records are another set than m_UploadedRecords - SceneFrame::Records is a shared_ptr<const>
        // made again only on an event (SurfaceCacheScene::Update, THE GPU RECORDS), and the one written is held
        // so its address cannot come back as another set's. Each table is its rows' size exactly (the shaders
        // bound a row by the table's length, SurfaceCacheSampling.glslh): another size makes a new buffer.
        struct RecordTable
        {
            std::string                                     Name;
            std::shared_ptr<ShaderResources::StorageBuffer> Buffer;
            RDG::ExternalBuffer                             Import;
            uint64_t                                        Bytes = 0;
        };
        std::array<RecordTable, 4>          m_RecordTables;
        std::shared_ptr<const SceneRecords> m_UploadedRecords;
        template <typename T>
        [[nodiscard]] Common::ResultStr<RDG::BufferRef> UploadRecordTable( RDG::Builder& graph, RecordTable& table,
                                                                           const std::vector<T>& rows, bool write );
        // THE FRAME'S UPDATE (once per frame): the engine frame it ran in and the records a later call of that
        // frame hands back without updating anything.
        struct FrameUpdate
        {
            uint64_t   Frame = 0;
            // The updating view's noise frame (SceneResources::ViewNoiseFrame): the seed of the emissive
            // lighting and radiosity traces; Frame stays the update's clock (once per engine frame).
            uint32_t   NoiseIndex = 0;
            SceneFrame Scene;
        };
        ResourceOwnerInstance     m_LedgerInstance; // see the constructor
        std::optional<FrameUpdate> m_FrameUpdate;
        std::optional<FrameViews>  m_FrameViews; // BeginFrame's, the latest frame
        // The tracers whose lighting program did not build (RefuseLightingTracer): BeginFrame resolves under them.
        ProgramRefusals m_Refusals;
        // The lighting history key (lights and sky) of the last full relight (empty until the first update).
        std::optional<GlobalIllumination::LightingHistoryKey>                 m_LitBy;
        // Each local light as its region was last relit (ascending Key; UpdateLocalLightingHistory), the next
        // frame's history being made and the regions to relight this frame - kept, so a frame allocates nothing.
        std::vector<GlobalIllumination::LocalLighting>                        m_LocalLitBy;
        std::vector<GlobalIllumination::LocalLighting>                        m_LocalLitByNext;
        std::vector<glm::vec4>                                                m_LocalRelightRegions;
        uint32_t                                                              m_AtlasSize = 0;
        std::array<std::shared_ptr<Image2D>, kCapturedLayers.size()>          m_Layers;
        std::array<std::shared_ptr<Image2D>, 3>                               m_LitLayers;
        // The radiosity probes' traced radiance, one hemisphere stratum per atlas texel (UE
        // RadiosityTraceRadianceAtlas, PF_FloatR11G11B10), blended with its history.
        std::shared_ptr<Image2D> m_RadiosityTrace;
        // The lighting history key (lights and sky) changed this frame (a full relight): the radiosity keeps no
        // history.
        bool                     m_ResetRadiosity = true;
        // THE EMISSIVE LIGHTING LAYER (GI-TEMPORAL, EmissiveLighting::kLayerName; RGBA16F, the atlas' side): the
        // emissive triangles' light on each texel, accumulated over relights. One writer (the emissive lighting
        // pass), one reader (the direct lighting). Its history is dropped on an event: a new layer (Configure),
        // the full relight that resets the radiosity, and another emissive list (m_EmissiveKey).
        std::shared_ptr<Image2D> m_EmissiveLighting;
        // The emissive passes still to run without history (push EmissiveFrame.y = 1): one for an event whose full
        // relight is in the same frame, two for another emissive list (its full relight is the next frame's).
        uint32_t                 m_EmissiveResetPasses = 1u;
        // The emissive list the layer's history was accumulated under (EmissiveLightsFrame::StaticParams,
        // DynamicParams; not EmissiveLightsFrame::Hash, which also hashes the dynamic rows' poses and the TLAS
        // order and would drop the history every frame); empty until the first pass.
        std::optional<std::pair<glm::uvec4, glm::uvec4>> m_EmissiveKey;
        std::shared_ptr<Framebuffer>                                          m_CaptureBuffer;
        std::shared_ptr<Shader>                                               m_CopyShader;
        std::shared_ptr<ComputePipeline>                                      m_CopyPipeline;
        mutable ShaderBindingLayoutCache                                      m_CopyLayout;
        std::shared_ptr<Shader>                                               m_AtlasViewShader;
        mutable ShaderBindingLayoutCache                                      m_AtlasViewLayout;
        std::shared_ptr<Shader>                                               m_SceneViewShader;
        mutable ShaderBindingLayoutCache                                      m_SceneViewLayout;
        std::shared_ptr<Shader>                                               m_LightingShader;
        mutable ShaderBindingLayoutCache                                      m_LightingLayout;
        std::shared_ptr<GraphicsPipeline>                                     m_LightingPipeline;
        GlobalIllumination::Pipeline                                          m_LightingProgramFor{};
        bool                                                                  m_LightingProgramVsm = false;
        // The async compute path's direct lighting (EnsureLightingProgram with async) and its tile list
        // (SurfaceCacheLightingTiles.shader, built by Initialize).
        std::shared_ptr<Shader>                                               m_LightingAsyncShader;
        mutable ShaderBindingLayoutCache                                      m_LightingAsyncLayout;
        std::shared_ptr<ComputePipeline>                                      m_LightingAsyncPipeline;
        GlobalIllumination::Pipeline                                          m_LightingAsyncProgramFor{};
        bool                                                                  m_LightingAsyncProgramVsm = false;
        std::shared_ptr<Shader>                                               m_TilesShader;
        mutable ShaderBindingLayoutCache                                      m_TilesLayout;
        std::shared_ptr<ComputePipeline>                                      m_TilesPipeline;
        std::shared_ptr<Shader>                                               m_IndirectShader;
        mutable ShaderBindingLayoutCache                                      m_IndirectLayout;
        std::shared_ptr<GraphicsPipeline>                                     m_IndirectPipeline;
        std::shared_ptr<Shader>                                               m_RadiosityShader;
        mutable ShaderBindingLayoutCache                                      m_RadiosityLayout;
        std::shared_ptr<GraphicsPipeline>                                     m_RadiosityPipeline;
        GlobalIllumination::Pipeline                                          m_RadiosityProgramFor{};
        // The async compute path (IndirectLightingInputs::Async): the integration, built by Initialize, and the
        // radiosity trace per tracer, by EnsureRadiosityProgram.
        std::shared_ptr<Shader>                                               m_IndirectAsyncShader;
        mutable ShaderBindingLayoutCache                                      m_IndirectAsyncLayout;
        std::shared_ptr<ComputePipeline>                                      m_IndirectAsyncPipeline;
        std::shared_ptr<Shader>                                               m_RadiosityAsyncShader;
        mutable ShaderBindingLayoutCache                                      m_RadiosityAsyncLayout;
        std::shared_ptr<ComputePipeline>                                      m_RadiosityAsyncPipeline;
        GlobalIllumination::Pipeline                                          m_RadiosityAsyncProgramFor{};
        // The emissive lighting (EnsureEmissiveProgram): the raster program and its compute twin, per tracer.
        std::shared_ptr<Shader>                                               m_EmissiveShader;
        mutable ShaderBindingLayoutCache                                      m_EmissiveLayout;
        std::shared_ptr<GraphicsPipeline>                                     m_EmissivePipeline;
        GlobalIllumination::Pipeline                                          m_EmissiveProgramFor{};
        std::shared_ptr<Shader>                                               m_EmissiveAsyncShader;
        mutable ShaderBindingLayoutCache                                      m_EmissiveAsyncLayout;
        std::shared_ptr<ComputePipeline>                                      m_EmissiveAsyncPipeline;
        GlobalIllumination::Pipeline                                          m_EmissiveAsyncProgramFor{};
        std::map<std::pair<int, uint32_t>, std::shared_ptr<GraphicsPipeline>> m_AtlasViewPipelines;
        std::map<std::pair<int, uint32_t>, std::shared_ptr<GraphicsPipeline>> m_SceneViewPipelines;
    };
} // namespace Desert::Graphic::SurfaceCache
