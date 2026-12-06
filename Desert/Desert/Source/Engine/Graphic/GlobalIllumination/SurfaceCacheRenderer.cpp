#include <Engine/Graphic/GlobalIllumination/SurfaceCacheRenderer.hpp>

#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Core/Projection.hpp>
#include <Engine/Core/RenderTask.hpp>
#include <Engine/Graphic/DebugViewState.hpp>
#include <Engine/Graphic/Framebuffer.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/ShaderProtocols/PointLight.hpp>
#include <Engine/Graphic/ShaderProtocols/SpotLight.hpp>
#include <Engine/Graphic/Systems/Scene/Deferred/DeferredLightingRenderer.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/ViewSettings.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/ShaderResources/StorageBuffer.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <span>
#include <utility>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

namespace
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SurfaceCacheCopyShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, CaptureAlbedoTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, CaptureNormalTexture );
        DESERT_SHADER_PARAMETER( Texture, CaptureEmissiveTexture );
        DESERT_SHADER_PARAMETER( Texture, CaptureDepthTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCardPageCopies );
        DESERT_SHADER_PARAMETER( Texture, CaptureShadingWordTexture );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SurfaceCacheAtlasViewShaderParameters
    {
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SurfaceCacheSceneViewShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCardBuffer );
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCardPageBuffer );
        DESERT_SHADER_PARAMETER( Texture, AtlasColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, AtlasDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, AtlasOpacityTexture );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SurfaceCacheDirectLightingShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCardBuffer );
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCardPageBuffer );
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceLightingPages );
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCacheShadowUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCacheCloudShadowUB );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, AtlasIndirectLightingTexture );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SurfaceCacheIndirectLightingShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCardBuffer );
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceCardPageBuffer );
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceLightingPages );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheIndirectionUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheProbesUB );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheIrradianceTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, AtlasDirectLightingTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, RadiosityTraceTexture );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp). The cards a hit reads (and the
    // probes stand on) are GlobalIllumination::DeclareSurfaceCacheReads', the tracer's DeclareTracerReads'.
    struct SurfaceCacheRadiosityTraceShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, SurfaceLightingPages );
        DESERT_SHADER_PARAMETER( Texture, AtlasNormalTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, GIFrameUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, PointLightsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, SpotLightsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridWorldCellsUB );
        DESERT_SHADER_PARAMETER( Texture, EnvironmentSpecularTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferATexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferEmissiveTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWordTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheParamsUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheIndirectionUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, RadianceCacheProbesUB );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheIrradianceTexture );
        DESERT_SHADER_PARAMETER( Texture, RadianceCacheDepthTexture );
    };
} // namespace

namespace Desert::Graphic::SurfaceCache
{
    namespace
    {
        constexpr std::array<std::string_view, SurfaceCacheRenderer::kCapturedLayers.size()> kLayerNames{
             "SurfaceCache.Depth",  "SurfaceCache.Albedo",   "SurfaceCache.Opacity",
             "SurfaceCache.Normal", "SurfaceCache.Emissive", "SurfaceCache.Subsurface" };
        // The shader names of the atlas layers, in kCapturedLayers order (Programs/SurfaceCache/*.shader).
        constexpr std::array<std::string_view, SurfaceCacheRenderer::kCapturedLayers.size()> kLayerImages{
             "AtlasDepthTexture",  "AtlasAlbedoTexture",   "AtlasOpacityTexture",
             "AtlasNormalTexture", "AtlasEmissiveTexture", "AtlasSubsurfaceTexture" };
        constexpr auto kLayerStorage  = RDG::ParametersOf<RDG::ShaderResourceKind::StorageTexture>( kLayerImages );
        constexpr auto kLayerTextures = RDG::ParametersOf<RDG::ShaderResourceKind::Texture>( kLayerImages );
        constexpr uint32_t kCopyGroup = 8; // Programs/SurfaceCache/SurfaceCacheCardCopy.shader LocalSize

        constexpr std::array<std::string_view, 3> kLitLayerNames{
             "SurfaceCache.DirectLighting", "SurfaceCache.IndirectLighting", "SurfaceCache.FinalLighting" };


        // Programs/SurfaceCache/SurfaceCacheEmissiveLighting(Async).shader's emissive triangle blocks and the list's
        // selection grid (GI-TEMPORAL2, Common/EmissiveCardLighting.glslh: bindings 40..47).
        struct SurfaceCacheEmissiveLightsShaderParameters
        {
            DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveSegmentsUB );
            DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveLookupUB );
            DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveTrianglesUB );
            DESERT_SHADER_PARAMETER( StorageBuffer, EmissivePowerUB );
            DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveDynamicSegmentsUB );
            DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveDynamicTrianglesUB );
            DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveDynamicPowerUB );
            DESERT_SHADER_PARAMETER( StorageBuffer, EmissiveGridUB );
        };
        // Programs/SurfaceCache/SurfaceCacheRadiosityTrace.shader's card emission a hit leaves out (hardware
        // tracer, GI_HIT_EXCLUDES_EMISSION).
        constexpr RDG::TextureParameter kRadiosityExcludedEmissive{ "SurfaceCacheEmissiveTexture" };

        // The emissive lighting layer by the names its programs bind it (SurfaceCacheEmissiveLighting.hpp): the
        // direct lighting samples it, the async emissive pass stores it.
        constexpr RDG::TextureParameter        kEmissiveLightingTexture{ EmissiveLighting::kSampledParameter };
        constexpr RDG::StorageTextureParameter kEmissiveLightingImage{ EmissiveLighting::kStorageParameter };
        // The captured layers the emissive lighting reads (Common/EmissiveCardLighting.glslh: Depth, Albedo,
        // Opacity, Normal, Subsurface - kCapturedLayers' indices; the emission itself is not light on a texel).
        constexpr std::array<std::size_t, 5> kEmissiveLightingLayers{ 0u, 1u, 2u, 3u, 5u };

        // The tracers whose programs sample the emissive triangles as lights (GI-EMISSIVE-LIGHTS): both - the list
        // is built from the scene's meshes (EmissiveLights.hpp), and each tracer shadows a sample by its own
        // visibility ray (TracedShadow).
        [[nodiscard]] bool SamplesEmissiveLights( const GlobalIllumination::Pipeline& /*tracer*/ )
        {
            return true;
        }


        // UE r.LumenScene.Radiosity.Temporal.MaxFramesAccumulated: a relit texel's new sample weighs 1 / this.
        constexpr float    kRadiosityMaxFramesAccumulated = 4.0f;
        constexpr std::string_view kRadiosityTraceName    = "SurfaceCache.RadiosityTrace";
        constexpr std::string_view kRadiosityShaderName   = "SurfaceCacheRadiosityTrace";
        // The async compute path (IndirectLightingInputs::Async, GPU-GI-CRITPATH): the same per-texel work as
        // the raster programs (Common/SurfaceCacheRadiosityTraceTexel.glslh, SurfaceCacheIndirectLightingTexel),
        // one LocalSize(8, 8, 1) group per page tile and one z per relit page; the images the raster passes draw
        // as colour targets written as storage.
        constexpr std::string_view kRadiosityAsyncShaderName = "SurfaceCacheRadiosityTraceAsync";
        constexpr std::string_view kIndirectAsyncShaderName  = "SurfaceCacheIndirectLightingAsync";
        constexpr uint32_t         kLightingAsyncGroup       = 8;
        static_assert( kPhysicalPageSize % kLightingAsyncGroup == 0 );
        constexpr RDG::StorageTextureParameter kRadiosityTraceAtlas{ "RadiosityTraceAtlas" };
        constexpr RDG::StorageTextureParameter kIndirectLightingImage{ "AtlasIndirectLightingImage" };
        constexpr RDG::StorageTextureParameter kFinalLightingImage{ "AtlasFinalLightingImage" };
        // GPU-GI-CRITPATH step 2: the direct lighting on the same queue, and the lighting tiles all three async
        // passes dispatch over (Common/SurfaceCacheLightingTiles.glslh: one 8x8 group per tile holding a captured
        // texel, on a grid kTileGridWidth groups wide; a tile word keeps 4 bits per axis of its page).
        constexpr std::string_view kDirectAsyncShaderName = "SurfaceCacheDirectLightingAsync";
        constexpr std::string_view kTilesShaderName       = "SurfaceCacheLightingTiles";
        constexpr uint32_t         kPageTiles             = kPhysicalPageSize / kLightingAsyncGroup;
        static_assert( kPageTiles <= 16u );
        constexpr RDG::StorageTextureParameter    kDirectLightingImage{ "AtlasDirectLightingImage" };
        constexpr RDG::StorageBufferParameter     kTileArgs{ "SurfaceCacheLightingTileArgs" };
        constexpr RDG::StorageBufferParameter     kTileList{ "SurfaceCacheLightingTiles" };
        constexpr std::array<uint32_t, 4>         kTileArgsReset{ 0u, 0u, 1u, 0u }; // x, y, z groups; w = tiles


        // A graph buffer of @p data; an empty list is uploaded as one zero element nobody reads (an upload
        // refuses an empty payload).
        template <typename T>
        RDG::BufferRef UploadBuffer( RDG::Builder& graph, const std::vector<T>& data, const std::string_view name )
        {
            static const T           zero{};
            const std::span<const T> items =
                 data.empty() ? std::span<const T>( &zero, 1 ) : std::span<const T>( data.data(), data.size() );
            const RDG::BufferRef buffer = graph.CreateBuffer( RDG::BufferDesc{ items.size_bytes() }, name );
            graph.QueueBufferUpload( buffer, std::as_bytes( items ) );
            return buffer;
        }
    } // namespace

    SurfaceCacheRenderer::SurfaceCacheRenderer( const ResourceOwnerInstance owner ) : m_LedgerInstance( owner )
    {
        m_RecordTables[0].Name = "SurfaceCache.Cards";
        m_RecordTables[1].Name = "SurfaceCache.Pages";
        m_RecordTables[2].Name = "SurfaceCache.MeshCards";
        m_RecordTables[3].Name = "SurfaceCache.InstanceRows";
    }

    Common::BoolResultStr SurfaceCacheRenderer::Initialize()
    {
        const ResourceAttributionScope ownerRows( ResourceOwner::SceneRenderer, m_LedgerInstance );
        const auto shaders = Runtime::ResourceRegistry::GetShaderService();
        m_CopyShader       = shaders->GetByName( "SurfaceCacheCardCopy" );
        m_AtlasViewShader  = shaders->GetByName( "SurfaceCacheAtlasView" );
        m_SceneViewShader  = shaders->GetByName( "SurfaceCacheSceneView" );
        // The direct lighting is compiled per tracer (its shadow rays): EnsureLightingProgram, at its first pass.
        m_LightingShader = shaders->GetByName( "SurfaceCacheDirectLighting" );
        m_IndirectShader = shaders->GetByName( "SurfaceCacheIndirectLighting" );
        m_IndirectAsyncShader = shaders->GetByName( std::string( kIndirectAsyncShaderName ) );
        for ( const auto& [shader, name] :
              { std::pair{ m_CopyShader.get(), "SurfaceCacheCardCopy" },
                std::pair{ m_AtlasViewShader.get(), "SurfaceCacheAtlasView" },
                std::pair{ m_SceneViewShader.get(), "SurfaceCacheSceneView" },
                std::pair{ m_LightingShader.get(), "SurfaceCacheDirectLighting" },
                std::pair{ m_IndirectShader.get(), "SurfaceCacheIndirectLighting" },
                std::pair{ m_IndirectAsyncShader.get(), "SurfaceCacheIndirectLightingAsync" } } )
            if ( shader == nullptr )
                return Common::MakeFormattedError<bool>( "surface cache: shader {} not found", name );
        auto pipeline = ComputePipeline::Create( { .Shader = m_CopyShader, .DebugName = "SurfaceCacheCardCopy" } );
        if ( !pipeline )
            return Common::MakeError<bool>( pipeline.GetError() );
        m_CopyPipeline = pipeline.GetValue();
        auto indirectAsync = ComputePipeline::Create(
             { .Shader = m_IndirectAsyncShader, .DebugName = std::string( kIndirectAsyncShaderName ) } );
        if ( !indirectAsync )
            return Common::MakeError<bool>( indirectAsync.GetError() );
        m_IndirectAsyncPipeline = indirectAsync.GetValue();
        m_TilesShader           = shaders->GetByName( std::string( kTilesShaderName ) );
        if ( m_TilesShader == nullptr )
            return Common::MakeFormattedError<bool>( "surface cache: shader {} not found", kTilesShaderName );
        auto tiles =
             ComputePipeline::Create( { .Shader = m_TilesShader, .DebugName = std::string( kTilesShaderName ) } );
        if ( !tiles )
            return Common::MakeError<bool>( tiles.GetError() );
        m_TilesPipeline = tiles.GetValue();

        // The indirect lighting: one quad per relit page into IndirectLighting and FinalLighting.
        {
            GraphicsPipelineSpecification indirect;
            indirect.DebugName = "SurfaceCacheIndirectLighting";
            indirect.TargetLayout =
                 RenderTargetLayout{ .ColorFormats = { kLayerFormats[static_cast<std::size_t>( kLitLayers[1] )],
                                                       kLayerFormats[static_cast<std::size_t>( kLitLayers[2] )] },
                                     .DepthFormat  = std::nullopt,
                                     .Samples      = 1 };
            indirect.Shader             = m_IndirectShader;
            indirect.DepthTestEnabled   = false;
            indirect.DepthWriteEnabled  = false;
            const auto indirectPipeline = GraphicsPipeline::Create( indirect );
            if ( !indirectPipeline )
                return Common::MakeError<bool>( indirectPipeline.GetError() );
            m_IndirectPipeline = indirectPipeline.GetValue();
        }

        // The capture atlas: the G-buffer's slots (the view-pass cells' outputs), its own fixed side.
        FramebufferSpecification spec;
        spec.DebugName = "SurfaceCacheCapture";
        // The G-buffer's own attachments (the view-pass cell's pipeline is built against GBufferLayout); the
        // velocity slot is the capture pass's graph transient (SceneRenderer::AddFrameSurfaceCacheView).
        for ( const Core::Formats::ImageFormat format :
              { ViewTargetFormats::kGBufferA, ViewTargetFormats::kGBufferB, ViewTargetFormats::kGBufferShadingWord,
                ViewTargetFormats::kGBufferEmissive } )
            spec.Attachments.Attachments.emplace_back( format );
        spec.Attachments.Attachments.emplace_back( ViewTargetFormats::kGBufferDepth );
        std::shared_ptr<Framebuffer> captureBuffer = Framebuffer::Create( spec );
        if ( !captureBuffer )
            return Common::MakeError<bool>( "surface cache: the capture framebuffer could not be created" );
        if ( const auto resized = captureBuffer->Resize( kCaptureAtlasSize, kCaptureAtlasSize ); !resized )
            return Common::MakeFormattedError<bool>( "surface cache: capture atlas {}²: {}", kCaptureAtlasSize,
                                                     resized.GetError() );
        // Last: IsInitialized() reads it, so a renderer is initialised only once everything is.
        m_CaptureBuffer = std::move( captureBuffer );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr SurfaceCacheRenderer::Configure( const SurfaceCacheBudget& budget )
    {
        const ResourceAttributionScope ownerRows( ResourceOwner::SceneRenderer, m_LedgerInstance );
        m_Scene.Configure( budget, kCaptureAtlasSize, kMaxCapturesPerFrame );
        if ( budget.AtlasSize == m_AtlasSize )
            return BOOLSUCCESS;
        if ( budget.AtlasSize < kPhysicalPageSize )
            return Common::MakeFormattedError<bool>( "surface cache: atlas side {} is below one page ({})",
                                                     budget.AtlasSize, kPhysicalPageSize );
        for ( std::size_t i = 0; i < kCapturedLayers.size(); ++i )
        {
            const Core::Formats::ImageFormat format =
                 kLayerFormats[static_cast<std::size_t>( kCapturedLayers[i] )];
            const Core::Formats::Image2DSpecification spec{
                 .Tag        = std::string( kLayerNames[i] ),
                 .Width      = budget.AtlasSize,
                 .Height     = budget.AtlasSize,
                 .Format     = format,
                 .Mips       = 1,
                 .Samples    = 1,
                 .Data       = Core::Formats::EmptyPixelData{},
                 .Usage      = Core::Formats::Image2DUsage::Image2D,
                 .Properties = Core::Formats::Storage | Core::Formats::Sample,
                 .InitialContent = Core::Formats::ImageInitialContent::Zero,
            };
            m_Layers[i] = Image2D::Create( spec );
            if ( !m_Layers[i] )
                return Common::MakeFormattedError<bool>( "surface cache: atlas layer {} ({}²) not created",
                                                         kLayerNames[i], budget.AtlasSize );
        }
        for ( std::size_t i = 0; i < kLitLayers.size(); ++i )
        {
            // Colour targets of the direct lighting, sampled by the views (and the tracers later).
            const Core::Formats::Image2DSpecification spec{
                 .Tag        = std::string( kLitLayerNames[i] ),
                 .Width      = budget.AtlasSize,
                 .Height     = budget.AtlasSize,
                 .Format     = kLayerFormats[static_cast<std::size_t>( kLitLayers[i] )],
                 .Mips       = 1,
                 .Samples    = 1,
                 .Data       = Core::Formats::EmptyPixelData{},
                 .Usage      = Core::Formats::Image2DUsage::Attachment,
                 .Properties = Core::Formats::Storage | Core::Formats::Sample,
                 .InitialContent = Core::Formats::ImageInitialContent::Zero,
            };
            m_LitLayers[i] = Image2D::Create( spec );
            if ( !m_LitLayers[i] )
                return Common::MakeFormattedError<bool>( "surface cache: atlas layer {} ({}²) not created",
                                                         kLitLayerNames[i], budget.AtlasSize );
        }
        {
            // The radiosity trace atlas: a colour target of the radiosity trace, sampled by its integration.
            const Core::Formats::Image2DSpecification spec{
                 .Tag        = std::string( kRadiosityTraceName ),
                 .Width      = budget.AtlasSize,
                 .Height     = budget.AtlasSize,
                 .Format     = Core::Formats::ImageFormat::R11G11B10F,
                 .Mips       = 1,
                 .Samples    = 1,
                 .Data       = Core::Formats::EmptyPixelData{},
                 .Usage      = Core::Formats::Image2DUsage::Attachment,
                 .Properties = Core::Formats::Storage | Core::Formats::Sample,
                 .InitialContent = Core::Formats::ImageInitialContent::Zero,
            };
            m_RadiosityTrace = Image2D::Create( spec );
            if ( !m_RadiosityTrace )
                return Common::MakeFormattedError<bool>( "surface cache: atlas layer {} ({}²) not created",
                                                         kRadiosityTraceName, budget.AtlasSize );
            m_ResetRadiosity = true;
        }
        {
            // The emissive lighting layer: a colour target of the raster emissive pass (blended with its history),
            // a storage image of the async one, sampled by the direct lighting.
            const Core::Formats::Image2DSpecification spec{
                 .Tag        = std::string( EmissiveLighting::kLayerName ),
                 .Width      = budget.AtlasSize,
                 .Height     = budget.AtlasSize,
                 .Format     = Core::Formats::ImageFormat::RGBA16F,
                 .Mips       = 1,
                 .Samples    = 1,
                 .Data       = Core::Formats::EmptyPixelData{},
                 .Usage      = Core::Formats::Image2DUsage::Attachment,
                 .Properties = Core::Formats::Storage | Core::Formats::Sample,
                 .InitialContent = Core::Formats::ImageInitialContent::Zero,
            };
            m_EmissiveLighting = Image2D::Create( spec );
            if ( !m_EmissiveLighting )
                return Common::MakeFormattedError<bool>( "surface cache: atlas layer {} ({}²) not created",
                                                         EmissiveLighting::kLayerName, budget.AtlasSize );
            m_EmissiveResetPasses = std::max( m_EmissiveResetPasses, 1u );
        }
        m_AtlasSize = budget.AtlasSize;
        return BOOLSUCCESS;
    }

    void SurfaceCacheRenderer::BeginFrame( const uint64_t engineFrame, std::vector<glm::vec3> origins,
                                           const Core::PostProcessSettings& scenePost, const bool deferred )
    {
        ::Desert::Engine::RenderTask::CheckRenderStateWrite( "SurfaceCacheRenderer::BeginFrame" );
        const Common::Scalability::ResolvedQuality&   quality = Common::Scalability::QualityState::Resolved();
        const Common::Scalability::CapabilityCatalog& catalog = Common::Scalability::QualityState::Catalog();
        // THE SCENE'S GI METHOD: its unbound volumes (no view position: a volume around one camera is that view's
        // grade, not the scene's), under the machine's ceiling and the device - the resolution a view runs.
        const RenderMethods methods = ResolveRenderMethods( scenePost, quality, catalog, deferred, m_Refusals );
        GlobalIllumination::Pipeline tracer =
             GlobalIllumination::PipelineFor( methods.GlobalIllumination.Effective, quality, catalog );
        if ( !tracer.Traced )
        {
            // An untraced scene method (the cards serve the traced reflections or a view mode): the software walk,
            // the one every device runs.
            tracer        = GlobalIllumination::Pipeline{};
            tracer.Traced = true;
        }
        m_FrameViews = FrameViews{ .Frame   = engineFrame,
                                   .Origins = std::move( origins ),
                                   .Budget  = MakeSurfaceCacheBudget( quality ),
                                   .Tracer  = tracer };
    }

    void SurfaceCacheRenderer::RefuseLightingTracer( const GlobalIllumination::Pipeline& tracer,
                                                     const std::string_view reason )
    {
        for ( const Common::Scalability::GIMethod method : GlobalIllumination::TraceProgramGIMethods( tracer, false ) )
            AddRefusal( m_Refusals.GlobalIllumination, method, "SurfaceCacheDirectLighting", reason );
    }

    Common::ResultStr<SurfaceCacheRenderer::SceneUpdate>
    SurfaceCacheRenderer::UpdateScene( const std::span<const SceneGroup> groups, const uint64_t engineFrame,
                                       const uint32_t                                     noiseIndex,
                                       const GlobalIllumination::LightingHistoryKey&      lighting,
                                       std::span<const GlobalIllumination::LocalLighting> localLighting,
                                       const bool                                         cameraCut )
    {
        // The frame's update already ran (another view of the scene, earlier this frame): this graph reads the
        // same cache - the records that view's graph wrote the atlases from - and nothing is updated. Its own
        // camera and instance list do not re-pick the frame's captures (SurfaceCacheRenderer, the class comment).
        if ( UpdatedIn( engineFrame ) )
            return Common::MakeSuccess( SceneUpdate{ .Scene = m_FrameUpdate->Scene, .Updated = false } );
        // The frame's views were stated before any of them opened (BeginFrame): the update is cut from all of them.
        const FrameViews* const views = ViewsOf( engineFrame );
        if ( views == nullptr || views->Origins.empty() )
            return Common::MakeFormattedError<SceneUpdate>(
                 "surface cache: no view origins stated for frame {} (BeginFrame must run before the frame's views)",
                 engineFrame );

        // A camera cut of the updating view restarts the cache's lighting history as a lighting change does: the
        // frames after a cut then follow from the cut alone, so a replay from the same pose is the same picture
        // (GRASS-ZERO D2, UE: a camera cut discards the view's temporal state).
        if ( !m_LitBy || cameraCut || GlobalIllumination::InvalidatesLightingHistory( *m_LitBy, lighting ) )
        {
            if ( m_LitBy )
                m_Scene.InvalidateLighting();
            m_LitBy          = lighting;
            m_ResetRadiosity      = true;
            m_EmissiveResetPasses = std::max( m_EmissiveResetPasses, 1u );
        }
        // THE LOCAL LIGHTS (UE Lumen: the cards a changed light touches are relit): the regions of the point and
        // spot lights switched, moved, recoloured or re-aimed since their last relight are relit this frame
        // instead of when the direct lighting budget reaches them. No light changed: no region, the budget alone.
        GlobalIllumination::UpdateLocalLightingHistory( m_LocalLitBy, localLighting, m_LocalLitByNext,
                                                        m_LocalRelightRegions );
        m_LocalLitBy.swap( m_LocalLitByNext );
        m_Scene.InvalidateLightingIn( m_LocalRelightRegions );
        SceneFrame scene = m_Scene.Update( groups, views->Origins, noiseIndex );
        m_FrameUpdate    = FrameUpdate{ .Frame = engineFrame, .NoiseIndex = noiseIndex, .Scene = scene };
        return Common::MakeSuccess( SceneUpdate{ .Scene = std::move( scene ), .Updated = true } );
    }

    Common::BoolResultStr SurfaceCacheRenderer::AddCopyPass( RDG::Builder& graph, const ImportImage& import,
                                                             const CaptureTextures& capture,
                                                             const SceneFrame&      frame )
    {
        if ( frame.Copies.empty() )
            return BOOLSUCCESS;
        std::array<RDG::TextureRef, kCapturedLayers.size()> layers;
        for ( std::size_t i = 0; i < layers.size(); ++i )
            layers[i] = import( m_Layers[i], kLayerNames[i] );
        const RDG::BufferRef copies   = UploadBuffer( graph, frame.Copies, "SurfaceCache.PageCopies" );
        ComputePipeline*     pipeline = m_CopyPipeline.get();
        const uint32_t       count    = static_cast<uint32_t>( frame.Copies.size() );
        graph.AddPass(
             std::format( "SurfaceCache: Copy Cards ({} pages of {} captures)", count, frame.Captures.size() ),
             RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 auto block = pass.Bindings( m_CopyLayout.Get( m_CopyShader ),
                                             Renderer::GetPipelineRouteFill( *pipeline ) );
                 block.Texture( SurfaceCacheCopyShaderParameters::CaptureAlbedoTexture, capture.Albedo,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( SurfaceCacheCopyShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Texture( SurfaceCacheCopyShaderParameters::CaptureNormalTexture, capture.Normal,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( SurfaceCacheCopyShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Texture( SurfaceCacheCopyShaderParameters::CaptureShadingWordTexture, capture.ShadingWord,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( SurfaceCacheCopyShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Texture( SurfaceCacheCopyShaderParameters::CaptureEmissiveTexture, capture.Emissive,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( SurfaceCacheCopyShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Texture( SurfaceCacheCopyShaderParameters::CaptureDepthTexture, capture.Depth,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( SurfaceCacheCopyShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Storage( SurfaceCacheCopyShaderParameters::SurfaceCardPageCopies, copies,
                                RDG::Access::StorageRead );
                 for ( std::size_t i = 0; i < layers.size(); ++i )
                     block.Storage( kLayerStorage[i], layers[i], RDG::Access::StorageWrite );
             },
             [pipeline, count, scene = &m_Scene,
              frameId = frame.Frame]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 auto dispatched = Renderer::DispatchCompute( bindings, *pipeline, kPhysicalPageSize / kCopyGroup,
                                                              kPhysicalPageSize / kCopyGroup, count );
                 // The captures of this frame landed: their cards are the surface from the next update on.
                 if ( dispatched )
                     scene->ConfirmCapturesExecuted( frameId );
                 return dispatched;
             } );
        return BOOLSUCCESS;
    }

    Common::ResultStr<std::shared_ptr<GraphicsPipeline>> SurfaceCacheRenderer::ViewPipeline(
         std::map<std::pair<int, uint32_t>, std::shared_ptr<GraphicsPipeline>>& cache,
         const std::shared_ptr<Shader>& shader, const Core::Formats::ImageFormat format, const uint32_t samples,
         const bool depth, const std::string_view name )
    {
        const ResourceAttributionScope ownerRows( ResourceOwner::SceneRenderer, m_LedgerInstance );
        const auto key = std::make_pair( static_cast<int>( format ), samples );
        if ( const auto it = cache.find( key ); it != cache.end() )
            return Common::MakeSuccess( it->second );
        GraphicsPipelineSpecification spec;
        spec.DebugName    = std::string( name );
        spec.TargetLayout = RenderTargetLayout{
             .ColorFormats = { format },
             .DepthFormat  = depth ? std::optional( Core::Formats::ImageFormat::DEPTH32F ) : std::nullopt,
             .Samples      = samples };
        spec.Shader            = shader;
        spec.DepthTestEnabled  = depth;
        spec.DepthWriteEnabled = depth;
        spec.DepthCompareOp    = DepthCompare::Closer;
        const auto pipeline    = GraphicsPipeline::Create( spec );
        if ( !pipeline )
            return Common::MakeError<std::shared_ptr<GraphicsPipeline>>( pipeline.GetError() );
        return Common::MakeSuccess( cache.emplace( key, pipeline.GetValue() ).first->second );
    }

    Common::BoolResultStr SurfaceCacheRenderer::AddAtlasViewPass( RDG::Builder& graph, const ImportImage& import,
                                                                  const RDG::TextureRef target )
    {
        const auto desc = graph.GetTextureDesc( target );
        if ( !desc )
            return Common::MakeError<bool>( desc.GetError() );
        const auto pipeline = ViewPipeline( m_AtlasViewPipelines, m_AtlasViewShader, desc.GetValue().Format,
                                            desc.GetValue().Samples, false, "SurfaceCacheAtlasView" );
        if ( !pipeline )
            return Common::MakeError<bool>( pipeline.GetError() );
        std::array<RDG::TextureRef, kCapturedLayers.size()> layers;
        for ( std::size_t i = 0; i < layers.size(); ++i )
            layers[i] = import( m_Layers[i], kLayerNames[i] );
        GraphicsPipeline* const raw = pipeline.GetValue().get();
        graph.AddPass(
             "Debug: Surface Cache Atlas", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 auto block = pass.Bindings( m_AtlasViewLayout.Get( m_AtlasViewShader ), RDG::NoOtherRouteFill() );
                 for ( std::size_t i = 0; i < layers.size(); ++i )
                     if ( kCapturedLayers[i] != Layer::Emissive && kCapturedLayers[i] != Layer::Subsurface )
                         block.Texture( kLayerTextures[i], layers[i], RDG::Access::SampledGraphics,
                                        RDG::SubresourceRange::All() )
                              .Sampler( SurfaceCacheAtlasViewShaderParameters::PointClampSampler,
                                        RDG::SamplerDesc::PointClamp() );
                 pass.ColorTarget( 0, target, RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 1.0f ) );
             },
             [raw]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::GetInstance().DrawFullscreen( bindings, *raw, nullptr );
             } );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr SurfaceCacheRenderer::AddSceneViewPass( RDG::Builder& graph, const ImportImage& import,
                                                                  const RDG::TextureRef target,
                                                                  const SceneFrame&     frame,
                                                                  const FrameBuffers&         buffers,
                                                                  const SurfaceCacheViewLayer layer,
                                                                  const glm::mat4& viewProjection,
                                                                  const glm::vec3& cameraPosition,
                                                                  const float      preExposure )
    {
        // The colour input is the layer the view asked for; every layer but Albedo is radiance.
        std::optional<std::size_t> litLayer;
        bool                       radiosityTrace = false;
        std::string_view           passName;
        switch ( layer )
        {
            case SurfaceCacheViewLayer::Albedo:
                passName = "Debug: Lumen Scene (surface cache cards)";
                break;
            case SurfaceCacheViewLayer::FinalLighting:
                litLayer = 2;
                passName = "Debug: Lumen Scene (lit surface cache cards)";
                break;
            case SurfaceCacheViewLayer::DirectLighting:
                litLayer = 0;
                passName = "Debug: Lumen Scene (direct lighting layer)";
                break;
            case SurfaceCacheViewLayer::IndirectLighting:
                litLayer = 1;
                passName = "Debug: Lumen Scene (indirect lighting layer)";
                break;
            case SurfaceCacheViewLayer::RadiosityTrace:
                radiosityTrace = true;
                passName       = "Debug: Lumen Scene (radiosity trace layer)";
                break;
            default:
                return Common::MakeError<bool>( std::format(
                     "SurfaceCacheRenderer::AddSceneViewPass: surface cache view layer {} is not a layer of the cache",
                     static_cast<int>( layer ) ) );
        }
        const auto desc = graph.GetTextureDesc( target );
        if ( !desc )
            return Common::MakeError<bool>( desc.GetError() );
        const auto pipeline = ViewPipeline( m_SceneViewPipelines, m_SceneViewShader, desc.GetValue().Format,
                                            desc.GetValue().Samples, true, "SurfaceCacheSceneView" );
        if ( !pipeline )
            return Common::MakeError<bool>( pipeline.GetError() );
        RDG::TextureDesc depthDesc  = desc.GetValue();
        depthDesc.Format            = Core::Formats::ImageFormat::DEPTH32F;
        depthDesc.Mips              = 1;
        depthDesc.Layers            = 1;
        const RDG::TextureRef depth = graph.CreateTexture( depthDesc, "SurfaceCache.SceneViewDepth" );
        const RDG::BufferRef  cards = buffers.Cards;
        const RDG::BufferRef  pages = buffers.Pages;
        RDG::TextureRef       albedo, depthLayer, opacity;
        for ( std::size_t i = 0; i < kCapturedLayers.size(); ++i )
        {
            const RDG::TextureRef captured = import( m_Layers[i], kLayerNames[i] );
            if ( kCapturedLayers[i] == Layer::Albedo )
                albedo = captured;
            else if ( kCapturedLayers[i] == Layer::Depth )
                depthLayer = captured;
            else if ( kCapturedLayers[i] == Layer::Opacity )
                opacity = captured;
        }
        const RDG::TextureRef color = litLayer         ? import( m_LitLayers[*litLayer], kLitLayerNames[*litLayer] )
                                      : radiosityTrace ? import( m_RadiosityTrace, kRadiosityTraceName )
                                                       : albedo;
        ShaderPush::SurfaceCacheSceneView         push;
        push.ViewProjection = viewProjection;
        push.CameraPosition = glm::vec4( cameraPosition, 1.0f );
        const uint32_t cardCount = static_cast<uint32_t>( frame.Records->Cards.size() );
        push.Counts              = glm::uvec4( m_AtlasSize, cardCount, 0u, 0u );
        // The lighting layers are radiance; the target is scene colour, stored at radiance x pre-exposure. Albedo is
        // shown as is.
        push.ColorScale = glm::vec4( layer == SurfaceCacheViewLayer::Albedo ? 1.0f : preExposure, 0.0f, 0.0f, 0.0f );
        GraphicsPipeline* const raw   = pipeline.GetValue().get();
        const uint32_t          count = cardCount;
        graph.AddPass(
             passName, RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.Bindings( m_SceneViewLayout.Get( m_SceneViewShader ), RDG::NoOtherRouteFill() )
                      .Storage( SurfaceCacheSceneViewShaderParameters::SurfaceCardBuffer, cards,
                                RDG::Access::StorageRead )
                      .Storage( SurfaceCacheSceneViewShaderParameters::SurfaceCardPageBuffer, pages,
                                RDG::Access::StorageRead )
                      .Texture( SurfaceCacheSceneViewShaderParameters::AtlasColorTexture, color,
                                RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                      .Sampler( SurfaceCacheSceneViewShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Texture( SurfaceCacheSceneViewShaderParameters::AtlasDepthTexture, depthLayer,
                                RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                      .Texture( SurfaceCacheSceneViewShaderParameters::AtlasOpacityTexture, opacity,
                                RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                      .PushConstants<ShaderPush::SurfaceCacheSceneView>();
                 pass.ColorTarget( 0, target, RDG::LoadOp::ClearColor( 0.02f, 0.02f, 0.03f, 1.0f ) );
                 pass.DepthTarget( depth, RDG::LoadOp::ClearDepth( Core::kDepthClear ), true );
             },
             [raw, push, count]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( push );
                 // Six vertices per card (its front quad), one instance per card; a card not captured collapses.
                 if ( count == 0 )
                     return BOOLSUCCESS;
                 return Renderer::DrawProcedural( bindings, *raw, nullptr, 6u, count );
             } );
        return BOOLSUCCESS;
    }

    template <typename T>
    Common::ResultStr<RDG::BufferRef> SurfaceCacheRenderer::UploadRecordTable( RDG::Builder&         graph,
                                                                               RecordTable&          table,
                                                                               const std::vector<T>& rows,
                                                                               const bool            write )
    {
        static_assert( sizeof( T ) % 4u == 0u, "a record is a whole number of 32-bit words" );
        // An empty list is one zero row nobody reads (UploadBuffer's rule: the table is never empty).
        static const T           zero{};
        std::span<const T>       items( &zero, 1 );
        if ( !rows.empty() )
            items = std::span<const T>( rows.data(), rows.size() );
        const std::span<const std::byte> bytes = std::as_bytes( items );
        if ( bytes.size() > std::numeric_limits<uint32_t>::max() )
            return Common::MakeError<RDG::BufferRef>(
                 std::format( "{}: {} bytes pass the 4 GiB a buffer is sized by", table.Name, bytes.size() ) );
        bool upload = write;
        if ( !table.Buffer || table.Bytes != bytes.size() )
        {
            const ResourceAttributionScope owned( ResourceOwner::SceneRenderer, m_LedgerInstance );
            auto buffer = ShaderResources::StorageBuffer::Create( table.Name, static_cast<uint32_t>( bytes.size() ), 0u,
                                                                  /*persistent=*/true );
            if ( !buffer )
                return Common::MakeError<RDG::BufferRef>( std::format(
                     "{}: the device buffer of {} bytes could not be created", table.Name, bytes.size() ) );
            // The old buffer is retired on the frame ring by its API object: a frame in flight still reads it.
            table.Buffer = std::move( buffer );
            table.Bytes  = bytes.size();
            upload       = true;
        }
        if ( const auto imported = Renderer::ImportBuffer( table.Buffer, table.Import ); !imported )
            return Common::MakeError<RDG::BufferRef>(
                 std::format( "{}: the table could not be imported: {}", table.Name, imported.GetError() ) );
        const RDG::BufferRef ref = graph.RegisterExternal( table.Import, table.Name );
        if ( upload )
            graph.QueueBufferUpload( ref, bytes );
        graph.Extract( ref, table.Import, RDG::Access::StorageRead );
        return Common::MakeSuccess( ref );
    }

    Common::ResultStr<SurfaceCacheRenderer::FrameBuffers> SurfaceCacheRenderer::UploadRecords( RDG::Builder& graph,
                                                                                             const SceneFrame& frame )
    {
        // Pointer identity is the records' revision (SceneFrame::Records: the same object while nothing in it
        // changed); m_UploadedRecords holds the one the tables were written from.
        const bool   write = frame.Records != m_UploadedRecords;
        FrameBuffers out;
        auto         cards = UploadRecordTable( graph, m_RecordTables[0], frame.Records->Cards, write );
        if ( !cards )
            return Common::MakeError<FrameBuffers>( cards.GetError() );
        auto pages = UploadRecordTable( graph, m_RecordTables[1], frame.Records->Pages, write );
        if ( !pages )
            return Common::MakeError<FrameBuffers>( pages.GetError() );
        auto meshCards = UploadRecordTable( graph, m_RecordTables[2], frame.Records->MeshCards, write );
        if ( !meshCards )
            return Common::MakeError<FrameBuffers>( meshCards.GetError() );
        auto instanceRows = UploadRecordTable( graph, m_RecordTables[3], frame.Records->InstanceRows, write );
        if ( !instanceRows )
            return Common::MakeError<FrameBuffers>( instanceRows.GetError() );
        out.Cards        = cards.ExtractValue();
        out.Pages        = pages.ExtractValue();
        out.MeshCards    = meshCards.ExtractValue();
        out.InstanceRows = instanceRows.ExtractValue();
        // The pages relit this frame change every frame (SurfaceCacheScene: m_Frame % factor): a frame's upload.
        out.LightingPages = UploadBuffer( graph, frame.LightingPages, "SurfaceCache.LightingPages" );
        m_UploadedRecords = frame.Records;
        return Common::MakeSuccess( out );
    }

    GlobalIllumination::SurfaceCacheFrame SurfaceCacheRenderer::HitReads( const ImportImage&  import,
                                                                          const FrameBuffers& buffers ) const
    {
        GlobalIllumination::SurfaceCacheFrame reads;
        if ( m_AtlasSize == 0 )
            return reads; // not configured: SurfaceCacheFrameMissing names it
        reads.Cards         = buffers.Cards;
        reads.Pages         = buffers.Pages;
        reads.MeshCards     = buffers.MeshCards;
        reads.InstanceRows  = buffers.InstanceRows;
        reads.Depth         = import( m_Layers[0], kLayerNames[0] );
        reads.Opacity       = import( m_Layers[2], kLayerNames[2] );
        reads.FinalLighting = import( m_LitLayers[2], kLitLayerNames[2] );
        return reads;
    }

    namespace
    {
        constexpr std::string_view kDirectLightingShaderName = "SurfaceCacheDirectLighting";

        // The direct lighting's permutation: the tracer's, plus DESERT_LOCAL_SHADOW_VSM under Shadows VirtualMaps.
        Core::ShaderVariant DirectLightingVariant( const GlobalIllumination::Pipeline& tracer,
                                                  const bool                          virtualLocalShadows )
        {
            Core::ShaderVariant variant = GlobalIllumination::TracerVariant( tracer );
            if ( virtualLocalShadows )
                variant.Defines.emplace_back( kLocalShadowVsmDefine );
            return variant;
        }
    } // namespace

    std::vector<Core::CookedProgramVariant> SurfaceCacheRenderer::ProgramVariants()
    {
        std::vector<Core::CookedProgramVariant> variants;
        for ( const GlobalIllumination::Pipeline& tracer : GlobalIllumination::kTracerPermutations )
            for ( const bool virtualLocalShadows : { false, true } )
            {
                variants.push_back( { std::string( kDirectLightingShaderName ),
                                      DirectLightingVariant( tracer, virtualLocalShadows ) } );
                variants.push_back( { std::string( kDirectAsyncShaderName ),
                                      DirectLightingVariant( tracer, virtualLocalShadows ) } );
            }
        for ( auto& variant : GlobalIllumination::TracerProgramVariants( kRadiosityShaderName ) )
            variants.push_back( std::move( variant ) );
        for ( auto& variant : GlobalIllumination::TracerProgramVariants( kRadiosityAsyncShaderName ) )
            variants.push_back( std::move( variant ) );
        for ( auto& variant : GlobalIllumination::TracerProgramVariants( EmissiveLighting::kShaderName ) )
            variants.push_back( std::move( variant ) );
        for ( auto& variant : GlobalIllumination::TracerProgramVariants( EmissiveLighting::kAsyncShaderName ) )
            variants.push_back( std::move( variant ) );
        return variants;
    }

    Common::BoolResultStr SurfaceCacheRenderer::EnsureRadiosityProgram( const GlobalIllumination::Pipeline& tracer,
                                                                        const bool                          async )
    {
        const ResourceAttributionScope ownerRows( ResourceOwner::SceneRenderer, m_LedgerInstance );
        if ( async )
        {
            if ( m_RadiosityAsyncPipeline && tracer == m_RadiosityAsyncProgramFor )
                return BOOLSUCCESS;
            auto acquired = Runtime::ResourceRegistry::GetShaderService()->AcquireVariant(
                 std::string( kRadiosityAsyncShaderName ), GlobalIllumination::TracerVariant( tracer ) );
            if ( !acquired )
                return Common::MakeFormattedError<bool>(
                     "surface cache: shader {} ({}) was refused: {}", kRadiosityAsyncShaderName,
                     GlobalIllumination::TracerDefine( tracer.Tracer ), acquired.GetError() );
            auto shader = acquired.ExtractValue();
            ComputePipelineSpecification spec;
            spec.Shader = shader;
            spec.DebugName = std::format( "{} ({})", kRadiosityAsyncShaderName,
                                          GlobalIllumination::TracerDefine( tracer.Tracer ) );
            const auto pipeline = ComputePipeline::Create( spec );
            if ( !pipeline )
                return Common::MakeError<bool>( pipeline.GetError() );
            m_RadiosityAsyncShader     = std::move( shader );
            m_RadiosityAsyncPipeline   = pipeline.GetValue();
            m_RadiosityAsyncProgramFor = tracer;
            return BOOLSUCCESS;
        }
        if ( m_RadiosityPipeline && tracer == m_RadiosityProgramFor )
            return BOOLSUCCESS;
        auto acquired = Runtime::ResourceRegistry::GetShaderService()->AcquireVariant(
             std::string( kRadiosityShaderName ), GlobalIllumination::TracerVariant( tracer ) );
        if ( !acquired )
            return Common::MakeFormattedError<bool>(
                 "surface cache: shader {} ({}) was refused: {}", kRadiosityShaderName,
                 GlobalIllumination::TracerDefine( tracer.Tracer ), acquired.GetError() );
        auto shader = acquired.ExtractValue();
        // One quad per relit page into the trace atlas, blended with the history by the sample's weight
        // (src alpha; the target keeps no alpha of its own).
        GraphicsPipelineSpecification spec;
        spec.DebugName =
             std::format( "{} ({})", kRadiosityShaderName, GlobalIllumination::TracerDefine( tracer.Tracer ) );
        spec.TargetLayout        = RenderTargetLayout{ .ColorFormats = { Core::Formats::ImageFormat::R11G11B10F },
                                                       .DepthFormat  = std::nullopt,
                                                       .Samples      = 1 };
        spec.Shader              = shader;
        spec.DepthTestEnabled    = false;
        spec.DepthWriteEnabled   = false;
        spec.BlendEnable         = true;
        spec.SrcColorBlendFactor = BlendFactor::SrcAlpha;
        spec.DstColorBlendFactor = BlendFactor::OneMinusSrcAlpha;
        const auto pipeline      = GraphicsPipeline::Create( spec );
        if ( !pipeline )
            return Common::MakeError<bool>( pipeline.GetError() );
        m_RadiosityShader     = std::move( shader );
        m_RadiosityPipeline   = pipeline.GetValue();
        m_RadiosityProgramFor = tracer;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr SurfaceCacheRenderer::EnsureEmissiveProgram( const GlobalIllumination::Pipeline& tracer,
                                                                       const bool                          async )
    {
        const ResourceAttributionScope ownerRows( ResourceOwner::SceneRenderer, m_LedgerInstance );
        const std::string_view name = async ? EmissiveLighting::kAsyncShaderName : EmissiveLighting::kShaderName;
        if ( async ? ( m_EmissiveAsyncPipeline && tracer == m_EmissiveAsyncProgramFor )
                   : ( m_EmissivePipeline && tracer == m_EmissiveProgramFor ) )
            return BOOLSUCCESS;
        auto acquired = Runtime::ResourceRegistry::GetShaderService()->AcquireVariant(
             std::string( name ), GlobalIllumination::TracerVariant( tracer ) );
        if ( !acquired )
            return Common::MakeFormattedError<bool>( "surface cache: shader {} ({}) was refused: {}", name,
                                                     GlobalIllumination::TracerDefine( tracer.Tracer ),
                                                     acquired.GetError() );
        auto shader = acquired.ExtractValue();
        if ( async )
        {
            ComputePipelineSpecification spec;
            spec.Shader    = shader;
            spec.DebugName = std::format( "{} ({})", name, GlobalIllumination::TracerDefine( tracer.Tracer ) );
            const auto pipeline = ComputePipeline::Create( spec );
            if ( !pipeline )
                return Common::MakeError<bool>( pipeline.GetError() );
            m_EmissiveAsyncShader     = std::move( shader );
            m_EmissiveAsyncPipeline   = pipeline.GetValue();
            m_EmissiveAsyncProgramFor = tracer;
            return BOOLSUCCESS;
        }
        // One quad per relit page into the emissive layer, blended with its history by the estimate's weight
        // (src alpha; Common/EmissiveCardLighting.glslh: weight 1 replaces it).
        GraphicsPipelineSpecification spec;
        spec.DebugName = std::format( "{} ({})", name, GlobalIllumination::TracerDefine( tracer.Tracer ) );
        spec.TargetLayout        = RenderTargetLayout{ .ColorFormats = { Core::Formats::ImageFormat::RGBA16F },
                                                       .DepthFormat  = std::nullopt,
                                                       .Samples      = 1 };
        spec.Shader              = shader;
        spec.DepthTestEnabled    = false;
        spec.DepthWriteEnabled   = false;
        spec.BlendEnable         = true;
        spec.SrcColorBlendFactor = BlendFactor::SrcAlpha;
        spec.DstColorBlendFactor = BlendFactor::OneMinusSrcAlpha;
        const auto pipeline      = GraphicsPipeline::Create( spec );
        if ( !pipeline )
            return Common::MakeError<bool>( pipeline.GetError() );
        m_EmissiveShader     = std::move( shader );
        m_EmissivePipeline   = pipeline.GetValue();
        m_EmissiveProgramFor = tracer;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr SurfaceCacheRenderer::EnsureLightingProgram( const GlobalIllumination::Pipeline& tracer,
                                                                       const bool virtualLocalShadows,
                                                                       const bool async )
    {
        const ResourceAttributionScope ownerRows( ResourceOwner::SceneRenderer, m_LedgerInstance );
        // The emissive lighting the direct lighting reads (GI-TEMPORAL): its program refuses the same methods.
        if ( SamplesEmissiveLights( tracer ) )
            if ( const auto emissive = EnsureEmissiveProgram( tracer, async ); !emissive )
                return emissive;
        if ( async )
        {
            if ( m_LightingAsyncPipeline && tracer == m_LightingAsyncProgramFor &&
                 virtualLocalShadows == m_LightingAsyncProgramVsm )
                return BOOLSUCCESS;
            auto acquired = Runtime::ResourceRegistry::GetShaderService()->AcquireVariant(
                 std::string( kDirectAsyncShaderName ), DirectLightingVariant( tracer, virtualLocalShadows ) );
            if ( !acquired )
                return Common::MakeFormattedError<bool>( "surface cache: shader {} ({}) was refused: {}",
                                                         kDirectAsyncShaderName,
                                                         GlobalIllumination::TracerDefine( tracer.Tracer ),
                                                         acquired.GetError() );
            auto                         shader = acquired.ExtractValue();
            ComputePipelineSpecification spec;
            spec.Shader    = shader;
            std::string_view vsmSuffix;
            if ( virtualLocalShadows )
                vsmSuffix = ", VSM";
            spec.DebugName = std::format( "{} ({}{})", kDirectAsyncShaderName,
                                          GlobalIllumination::TracerDefine( tracer.Tracer ), vsmSuffix );
            const auto pipeline = ComputePipeline::Create( spec );
            if ( !pipeline )
                return Common::MakeError<bool>( pipeline.GetError() );
            m_LightingAsyncShader     = std::move( shader );
            m_LightingAsyncPipeline   = pipeline.GetValue();
            m_LightingAsyncProgramFor = tracer;
            m_LightingAsyncProgramVsm = virtualLocalShadows;
            return BOOLSUCCESS;
        }
        if ( m_LightingPipeline && tracer == m_LightingProgramFor && virtualLocalShadows == m_LightingProgramVsm )
            return BOOLSUCCESS;
        auto acquired = Runtime::ResourceRegistry::GetShaderService()->AcquireVariant(
             std::string( kDirectLightingShaderName ), DirectLightingVariant( tracer, virtualLocalShadows ) );
        if ( !acquired )
            return Common::MakeFormattedError<bool>( "surface cache: shader SurfaceCacheDirectLighting ({}) was "
                                                     "refused: {}",
                                                     GlobalIllumination::TracerDefine( tracer.Tracer ),
                                                     acquired.GetError() );
        auto shader = acquired.ExtractValue();
        // One quad per relit page into the two lit layers (no depth, no blend: every texel of a relit page is
        // written).
        GraphicsPipelineSpecification lighting;
        lighting.DebugName = std::format( "SurfaceCacheDirectLighting ({}{})",
                                          GlobalIllumination::TracerDefine( tracer.Tracer ),
                                          virtualLocalShadows ? ", VSM" : "" );
        lighting.TargetLayout =
             RenderTargetLayout{ .ColorFormats = { kLayerFormats[static_cast<std::size_t>( kLitLayers[0] )],
                                                   kLayerFormats[static_cast<std::size_t>( kLitLayers[2] )] },
                                 .DepthFormat  = std::nullopt,
                                 .Samples      = 1 };
        lighting.Shader            = shader;
        lighting.DepthTestEnabled  = false;
        lighting.DepthWriteEnabled = false;
        const auto pipeline        = GraphicsPipeline::Create( lighting );
        if ( !pipeline )
            return Common::MakeError<bool>( pipeline.GetError() );
        m_LightingShader     = std::move( shader );
        m_LightingPipeline   = pipeline.GetValue();
        m_LightingProgramFor = tracer;
        m_LightingProgramVsm = virtualLocalShadows;
        return BOOLSUCCESS;
    }

    Common::BoolResultStr SurfaceCacheRenderer::AddLightingTilesPass( RDG::Builder&      graph,
                                                                      const ImportImage& import,
                                                                      const SceneFrame&  frame,
                                                                      FrameBuffers&      buffers )
    {
        if ( frame.LightingPages.empty() )
            return BOOLSUCCESS;
        if ( m_TilesPipeline == nullptr )
            return Common::MakeError<bool>( "surface cache lighting tiles: the renderer was not initialised" );
        const uint32_t count    = static_cast<uint32_t>( frame.LightingPages.size() );
        const uint64_t maxTiles = static_cast<uint64_t>( count ) * kPageTiles * kPageTiles;
        // A tile word keeps the page's slot in 24 bits (Common/SurfaceCacheLightingTiles.glslh).
        if ( count >= ( 1u << 24 ) )
            return Common::MakeFormattedError<bool>(
                 "surface cache lighting tiles: {} relit pages pass the tile word's 24-bit slot", count );
        const RDG::BufferRef args =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( kTileArgsReset ) }, "SurfaceCache.LightingTileArgs" );
        graph.QueueStaticBufferUpload( args, std::as_bytes( std::span( kTileArgsReset ) ) );
        const RDG::BufferRef list =
             graph.CreateBuffer( RDG::BufferDesc{ maxTiles * sizeof( uint32_t ) }, "SurfaceCache.LightingTiles" );
        const RDG::TextureRef  opacity  = import( m_Layers[2], kLayerNames[2] );
        ComputePipeline* const pipeline = m_TilesPipeline.get();
        graph.AddPass(
             "SurfaceCache: Lighting Tiles", RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute,
             [&]( RDG::PassBuilder& pass )
             {
                 using P    = SurfaceCacheDirectLightingShaderParameters;
                 auto block = pass.Bindings( m_TilesLayout.Get( m_TilesShader ),
                                             Renderer::GetPipelineRouteFill( *pipeline ) );
                 block.Storage( P::SurfaceCardPageBuffer, buffers.Pages, RDG::Access::StorageRead )
                      .Storage( P::SurfaceLightingPages, buffers.LightingPages, RDG::Access::StorageRead )
                      .Texture( kLayerTextures[2], opacity, RDG::Access::SampledCompute,
                                RDG::SubresourceRange::All() )
                      .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                      .Storage( kTileArgs, args, RDG::Access::StorageWrite )
                      .Storage( kTileList, list, RDG::Access::StorageWrite );
             },
             [pipeline, count]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::DispatchCompute( bindings, *pipeline, kPageTiles, kPageTiles, count );
             } );
        buffers.LightingTileArgs = args;
        buffers.LightingTiles    = list;
        return BOOLSUCCESS;
    }

    void SurfaceCacheRenderer::AddEmissiveLightingPass( RDG::Builder& graph, const ImportImage& import,
                                                        const SceneFrame& frame, const FrameBuffers& buffers,
                                                        const DirectLightingInputs& inputs )
    {
        // THE HISTORY'S KEY (an event, not a poll of the triangles): another emissive list - its triangle, leaf
        // or level counts, static or dynamic - drops the layer's history; so do a new layer and a full relight
        // (m_EmissiveResetPasses). A static emitter moved at the same counts keeps it and settles within
        // kStaticRelightsAccumulated relights of its pages.
        // The key is read here, after this frame's pages were chosen: the change relights every visible page in
        // the next frame (InvalidateLighting), and the history stays dropped through that frame's pass - this
        // frame's pages and the next frame's full relight, so no page blends the new list into the old history.
        const std::pair<glm::uvec4, glm::uvec4> key{ inputs.Emissive.StaticParams(), inputs.Emissive.DynamicParams() };
        if ( m_EmissiveKey != key )
        {
            if ( m_EmissiveKey )
            {
                m_Scene.InvalidateLighting();
                m_EmissiveResetPasses = 2u;
            }
            m_EmissiveKey = key;
        }
        ShaderPush::SurfaceEmissiveLightingPush push;
        push.EmissiveFrame.x       = m_FrameUpdate ? m_FrameUpdate->NoiseIndex : 0u;
        push.EmissiveFrame.y       = m_EmissiveResetPasses > 0u ? 1u : 0u;
        push.EmissiveWeights.x     = EmissiveLighting::SampleWeight( key.second.x );
        push.EmissiveCounts        = key.first;
        push.EmissiveDynamicCounts = key.second;
        m_EmissiveResetPasses      = m_EmissiveResetPasses > 0u ? m_EmissiveResetPasses - 1u : 0u;

        std::array<RDG::TextureRef, kCapturedLayers.size()> layers;
        for ( const std::size_t i : kEmissiveLightingLayers )
            layers[i] = import( m_Layers[i], kLayerNames[i] );
        const RDG::TextureRef emissive = import( m_EmissiveLighting, EmissiveLighting::kLayerName );
        const uint32_t        count    = static_cast<uint32_t>( frame.LightingPages.size() );
        const auto            all      = RDG::SubresourceRange::All();
        const std::string     name     = std::format( "{} ({} pages)", EmissiveLighting::kPassName, count );
        using P                        = SurfaceCacheDirectLightingShaderParameters;
        using E                        = SurfaceCacheEmissiveLightsShaderParameters;
        constexpr RDG::Access kR       = RDG::Access::StorageRead;
        const auto&           list     = inputs.Emissive;
        if ( inputs.Async )
        {
            // The direct lighting's queue and tiles: the async compute queue over the frame's lighting tiles.
            constexpr RDG::Access  kS   = RDG::Access::SampledCompute;
            ComputePipeline* const pipe = m_EmissiveAsyncPipeline.get();
            const RDG::BufferRef   args = buffers.LightingTileArgs;
            graph.AddPass(
                 name, RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     auto block = pass.Bindings( m_EmissiveAsyncLayout.Get( m_EmissiveAsyncShader ),
                                                 Renderer::GetPipelineRouteFill( *pipe ) );
                     pass.Read( args, RDG::Access::IndirectArgs );
                     block.Storage( P::SurfaceCardBuffer, buffers.Cards, kR )
                          .Storage( P::SurfaceCardPageBuffer, buffers.Pages, kR )
                          .Storage( P::SurfaceLightingPages, buffers.LightingPages, kR )
                          .Storage( kTileArgs, args, kR )
                          .Storage( kTileList, buffers.LightingTiles, kR )
                          .Storage( kEmissiveLightingImage, emissive, RDG::Access::StorageWrite )
                          .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                          .Storage( E::EmissiveSegmentsUB, list.Static.Segments, kR )
                          .Storage( E::EmissiveLookupUB, list.Lookup, kR )
                          .Storage( E::EmissiveTrianglesUB, list.Static.Triangles, kR )
                          .Storage( E::EmissivePowerUB, list.Static.Power, kR )
                          .Storage( E::EmissiveDynamicSegmentsUB, list.Dynamic.Segments, kR )
                          .Storage( E::EmissiveDynamicTrianglesUB, list.Dynamic.Triangles, kR )
                          .Storage( E::EmissiveDynamicPowerUB, list.Dynamic.Power, kR )
                          .Storage( E::EmissiveGridUB, list.Grid, kR )
                          .PushConstants<ShaderPush::SurfaceEmissiveLightingPush>();
                     for ( const std::size_t i : kEmissiveLightingLayers )
                         block.Texture( kLayerTextures[i], layers[i], kS, all );
                     // The tracer's reads: each sample's visibility ray (TracedShadow).
                     GlobalIllumination::DeclareTracerReads( block, inputs.Tracer, kS );
                 },
                 [pipe, push, args]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     return Renderer::DispatchComputeIndirect( bindings, *pipe, args, 0u );
                 } );
            return;
        }
        constexpr RDG::Access   kS  = RDG::Access::SampledGraphics;
        GraphicsPipeline* const raw = m_EmissivePipeline.get();
        graph.AddPass(
             name, RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 auto block = pass.Bindings( m_EmissiveLayout.Get( m_EmissiveShader ), RDG::NoOtherRouteFill() );
                 block.Storage( P::SurfaceCardBuffer, buffers.Cards, kR )
                      .Storage( P::SurfaceCardPageBuffer, buffers.Pages, kR )
                      .Storage( P::SurfaceLightingPages, buffers.LightingPages, kR )
                      .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                      .Storage( E::EmissiveSegmentsUB, list.Static.Segments, kR )
                      .Storage( E::EmissiveLookupUB, list.Lookup, kR )
                      .Storage( E::EmissiveTrianglesUB, list.Static.Triangles, kR )
                      .Storage( E::EmissivePowerUB, list.Static.Power, kR )
                      .Storage( E::EmissiveDynamicSegmentsUB, list.Dynamic.Segments, kR )
                      .Storage( E::EmissiveDynamicTrianglesUB, list.Dynamic.Triangles, kR )
                      .Storage( E::EmissiveDynamicPowerUB, list.Dynamic.Power, kR )
                      .Storage( E::EmissiveGridUB, list.Grid, kR )
                      .PushConstants<ShaderPush::SurfaceEmissiveLightingPush>();
                 for ( const std::size_t i : kEmissiveLightingLayers )
                     block.Texture( kLayerTextures[i], layers[i], kS, all );
                 // The tracer's reads (each sample's visibility ray), sampled in the fragment stage.
                 GlobalIllumination::DeclareTracerReads( block, inputs.Tracer, kS );
                 pass.ColorTarget( 0, emissive, RDG::LoadOp::Load() );
             },
             [raw, push, count]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( push );
                 // Six vertices per relit page (its atlas rectangle), one instance per page.
                 return Renderer::DrawProcedural( bindings, *raw, nullptr, 6u, count );
             } );
    }

    Common::BoolResultStr SurfaceCacheRenderer::AddDirectLightingPass( RDG::Builder&               graph,
                                                                       const ImportImage&          import,
                                                                       const SceneFrame&           frame,
                                                                       const FrameBuffers&         buffers,
                                                                       const DirectLightingInputs& inputs )
    {
        if ( frame.LightingPages.empty() )
            return BOOLSUCCESS;
        // The updating view's local shadow kind (DirectLightingInputs::VirtualLocalShadows, the value its page
        // passes were built by): virtual, the lights read the view's virtual shadow map (AddFrameVirtualShadows
        // ran before this), and the atlas's view table is not this program's.
        const bool virtualLocalShadows = inputs.VirtualLocalShadows;
        if ( virtualLocalShadows && !inputs.View.Vsm.IsValid() )
            return Common::MakeError<bool>( "surface cache direct lighting: the cache's lights read virtual shadow "
                                            "maps, and the updating view built none this frame "
                                            "(AddFrameVirtualShadows)" );
        if ( !inputs.Lights.Point.IsValid() || !inputs.Lights.Spot.IsValid() ||
             ( !virtualLocalShadows && !inputs.Lights.ShadowViews.IsValid() ) )
            return Common::MakeError<bool>( "surface cache direct lighting: the view's light buffers were not "
                                            "uploaded this frame (AddFrameLightGrid)" );
        if ( !inputs.Lights.WorldGridParams.IsValid() || !inputs.Lights.WorldGridCells.IsValid() )
            return Common::MakeError<bool>(
                 "surface cache direct lighting: the world light grid was not built this "
                 "frame (AddFrameLightGridWorld)" );
        if ( const std::string_view missing = GlobalIllumination::TracerFrameMissing( inputs.Tracer );
             !missing.empty() )
            return Common::MakeFormattedError<bool>(
                 "surface cache direct lighting: {} (its shadow rays off the view's shadow maps)", missing );
        const bool emissiveLights = SamplesEmissiveLights( inputs.Tracer.Pipeline );
        if ( emissiveLights && !inputs.Emissive.Valid )
            return Common::MakeError<bool>( "surface cache emissive lighting: the GI tracer samples the emissive "
                                            "triangles, and the frame built no list (AddFrameEmissiveLights)" );
        if ( inputs.Async && ( !buffers.LightingTileArgs.IsValid() || !buffers.LightingTiles.IsValid() ) )
            return Common::MakeError<bool>( "surface cache direct lighting: the async path runs over the frame's "
                                            "lighting tiles, and none were listed (AddLightingTilesPass)" );
        if ( const auto program =
                  EnsureLightingProgram( inputs.Tracer.Pipeline, virtualLocalShadows, inputs.Async );
             !program )
            return program;
        // The emissive triangles' light, ahead of the direct lighting that reads it (EnsureLightingProgram built
        // its program for this tracer and path).
        if ( emissiveLights )
            AddEmissiveLightingPass( graph, import, frame, buffers, inputs );
        std::array<RDG::TextureRef, kCapturedLayers.size()> layers;
        for ( std::size_t i = 0; i < layers.size(); ++i )
            layers[i] = import( m_Layers[i], kLayerNames[i] );
        const RDG::TextureRef emissive = import( m_EmissiveLighting, EmissiveLighting::kLayerName );
        const RDG::TextureRef direct   = import( m_LitLayers[0], kLitLayerNames[0] );
        const RDG::TextureRef indirect = import( m_LitLayers[1], kLitLayerNames[1] );
        const RDG::TextureRef finalLit = import( m_LitLayers[2], kLitLayerNames[2] );
        const RDG::BufferRef  relit    = buffers.LightingPages;
        const RDG::BufferRef shadow = UploadBuffer( graph, std::vector{ inputs.Shadow }, "SurfaceCache.ShadowUB" );
        const RDG::BufferRef cloud =
             UploadBuffer( graph, std::vector{ inputs.Cloud }, "SurfaceCache.CloudShadowUB" );

        ShaderPush::SurfaceDirectLightingPush push;
        push.LightDirection           = inputs.LightDir;
        push.LightColor               = inputs.LightColor;
        push.Light1Direction          = inputs.Light1Dir;
        push.Light1Color              = inputs.Light1Color;
        push.LightingFlags.x          = inputs.IndirectLighting ? 1u : 0u;
        const uint32_t count = static_cast<uint32_t>( frame.LightingPages.size() );
        if ( inputs.Async )
        {
            // GPU-GI-CRITPATH step 2: compute on the async compute queue over the frame's lighting tiles (UE
            // LumenSceneDirectLighting on async compute with the rest of Lumen's scene lighting). The shadow maps,
            // light buffers and tracer it reads are the graphics queue's earlier work; the radiance cache update,
            // the radiosity and the screen probes after it read its FinalLighting on the same queue.
            constexpr RDG::Access  kR   = RDG::Access::StorageRead;
            constexpr RDG::Access  kS   = RDG::Access::SampledCompute;
            const auto             all  = RDG::SubresourceRange::All();
            ComputePipeline* const pipe = m_LightingAsyncPipeline.get();
            const RDG::BufferRef   args = buffers.LightingTileArgs;
            graph.AddPass(
                 std::format( "SurfaceCache: Direct Lighting ({} pages)", count ),
                 RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     using P                      = SurfaceCacheDirectLightingShaderParameters;
                     const SlottedLayout& slotted = m_LightingAsyncLayout.GetSlotted( m_LightingAsyncShader );
                     const auto&          layout  = slotted.Layout;
                     auto block = pass.Bindings( layout, Renderer::GetPipelineRouteFill( *pipe ) );
                     pass.Read( args, RDG::Access::IndirectArgs );
                     block.Storage( P::SurfaceCardBuffer, buffers.Cards, kR )
                          .Storage( P::SurfaceCardPageBuffer, buffers.Pages, kR )
                          .Storage( P::SurfaceLightingPages, relit, kR )
                          .Storage( ShaderProtocols::PointLight::Parameter, inputs.Lights.Point, kR )
                          .Storage( ShaderProtocols::SpotLight::Parameter, inputs.Lights.Spot, kR )
                          .BindlessRead( inputs.Lights.LightFunctionAtlas, kS )
                          .Storage( P::SurfaceCacheShadowUB, shadow, kR )
                          .Storage( P::SurfaceCacheCloudShadowUB, cloud, kR )
                          .Storage( kLightGridParamsBlock, inputs.Lights.WorldGridParams, kR )
                          .Storage( kLightGridWorldCellsBlock, inputs.Lights.WorldGridCells, kR )
                          .Storage( kTileArgs, args, kR )
                          .Storage( kTileList, buffers.LightingTiles, kR )
                          .Storage( kDirectLightingImage, direct, RDG::Access::StorageWrite )
                          .Storage( kFinalLightingImage, finalLit, RDG::Access::StorageWrite )
                          .PushConstants<ShaderPush::SurfaceDirectLightingPush>();
                     if ( virtualLocalShadows )
                     {
                         if ( layout )
                             BindVirtualShadowMapReads( block, inputs.View.Vsm, slotted.Slots );
                     }
                     else
                         block.Storage( kLocalShadowViewsBlock, inputs.Lights.ShadowViews, kR );
                     for ( std::size_t i = 0; i < layers.size(); ++i )
                         block.Texture( kLayerTextures[i], layers[i], kS, all )
                              .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() );
                     block.Texture( P::AtlasIndirectLightingTexture, indirect, kS, all )
                          .Texture( kEmissiveLightingTexture, emissive, kS, all );
                     GlobalIllumination::DeclareTracerReads( block, inputs.Tracer, kS );
                     // The cascades, the cloud map and the local shadow atlas, sampled by the compute stage.
                     if ( layout )
                         SceneViewDetail::BindWhere(
                              block, inputs.View,
                              [slots = slotted.Slots]( SceneViewSlot slot ) { return slots.Has( slot ); }, kS );
                 },
                 [pipe, push, args]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     return Renderer::DispatchComputeIndirect( bindings, *pipe, args, 0u );
                 } );
            return BOOLSUCCESS;
        }
        GraphicsPipeline* const raw = m_LightingPipeline.get();
        graph.AddPass(
             std::format( "SurfaceCache: Direct Lighting ({} pages)", count ), RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 const SlottedLayout& slotted = m_LightingLayout.GetSlotted( m_LightingShader );
                 const auto&          layout  = slotted.Layout;
                 auto                 block   = pass.Bindings( layout, RDG::NoOtherRouteFill() );
                 block.Storage( SurfaceCacheDirectLightingShaderParameters::SurfaceCardBuffer, buffers.Cards,
                                RDG::Access::StorageRead )
                      .Storage( SurfaceCacheDirectLightingShaderParameters::SurfaceCardPageBuffer, buffers.Pages,
                                RDG::Access::StorageRead )
                      .Storage( SurfaceCacheDirectLightingShaderParameters::SurfaceLightingPages, relit,
                                RDG::Access::StorageRead )
                      .Storage( ShaderProtocols::PointLight::Parameter, inputs.Lights.Point,
                                RDG::Access::StorageRead )
                      .Storage( ShaderProtocols::SpotLight::Parameter, inputs.Lights.Spot,
                                RDG::Access::StorageRead )
                      .BindlessRead( inputs.Lights.LightFunctionAtlas, RDG::Access::SampledGraphics )
                      .Storage( SurfaceCacheDirectLightingShaderParameters::SurfaceCacheShadowUB, shadow,
                                RDG::Access::StorageRead )
                      .Storage( SurfaceCacheDirectLightingShaderParameters::SurfaceCacheCloudShadowUB, cloud,
                                RDG::Access::StorageRead )
                      .Storage( kLightGridParamsBlock, inputs.Lights.WorldGridParams, RDG::Access::StorageRead )
                      .Storage( kLightGridWorldCellsBlock, inputs.Lights.WorldGridCells, RDG::Access::StorageRead )
                      .PushConstants<ShaderPush::SurfaceDirectLightingPush>();
                 // The local lights' shadows: the atlas's view table, or the virtual shadow map's tables.
                 if ( virtualLocalShadows )
                 {
                     if ( layout )
                         BindVirtualShadowMapReads( block, inputs.View.Vsm, slotted.Slots );
                 }
                 else
                     block.Storage( kLocalShadowViewsBlock, inputs.Lights.ShadowViews, RDG::Access::StorageRead );
                 for ( std::size_t i = 0; i < layers.size(); ++i )
                     block.Texture( kLayerTextures[i], layers[i], RDG::Access::SampledGraphics,
                                    RDG::SubresourceRange::All() )
                          .Sampler( SurfaceCacheDirectLightingShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() );
                 block.Texture( SurfaceCacheDirectLightingShaderParameters::AtlasIndirectLightingTexture, indirect,
                                RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                      .Sampler( SurfaceCacheDirectLightingShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() );
                 // The active tracer's reads (its visibility rays), sampled in the fragment stage.
                 GlobalIllumination::DeclareTracerReads( block, inputs.Tracer, RDG::Access::SampledGraphics );
                 // The emissive triangles' light the emissive lighting pass accumulated (GI-TEMPORAL).
                 block.Texture( kEmissiveLightingTexture, emissive, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() );
                 // The cascades, the cloud map and the local shadow atlas, with the composite's samplers; the
                 // light grid read is the world grid bound above, not the view's.
                 // (BindSceneViewInputs would bind the view's grid under the same block name a second time.)
                 if ( layout )
                     SceneViewDetail::BindWhere( block, inputs.View, [slots = slotted.Slots]( SceneViewSlot slot )
                                                 { return slots.Has( slot ); } );
                 pass.ColorTarget( 0, direct, RDG::LoadOp::Load() );
                 pass.ColorTarget( 1, finalLit, RDG::LoadOp::Load() );
             },
             [raw, push, count]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( push );
                 // Six vertices per relit page (its atlas rectangle), one instance per page.
                 return Renderer::DrawProcedural( bindings, *raw, nullptr, 6u, count );
             } );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr SurfaceCacheRenderer::AddIndirectLightingPass( RDG::Builder&                 graph,
                                                                         const ImportImage&            import,
                                                                         const SceneFrame&             frame,
                                                                         const FrameBuffers&           buffers,
                                                                         const IndirectLightingInputs& inputs )
    {
        if ( frame.LightingPages.empty() )
            return BOOLSUCCESS;
        if ( !inputs.Params.IsValid() || !inputs.Indirection.IsValid() || !inputs.Probes.IsValid() ||
             !inputs.Irradiance.IsValid() || !inputs.Depth.IsValid() )
            return Common::MakeError<bool>(
                 "surface cache indirect lighting: the world radiance cache was not updated this frame" );
        if ( const std::string_view missing = GlobalIllumination::TracerFrameMissing( inputs.Tracer );
             !missing.empty() )
            return Common::MakeFormattedError<bool>( "surface cache radiosity: {}", missing );
        if ( const std::string_view missing = GlobalIllumination::SurfaceCacheFrameMissing( inputs.Hits );
             !missing.empty() )
            return Common::MakeFormattedError<bool>( "surface cache radiosity: {}", missing );
        // FPS-GI-VOXEL-LIGHT-3: a software tracer's hits take their directional shadow from the global field's voxel
        // lighting (Common/SurfaceCacheRadiosityTraceTexel.glslh GI_VOXEL_LIGHTING_BINDING; GIHitLighting.glslh
        // declares it on a software tracer only), bound by both trace paths below under the same rule.
        const bool readsVoxelLighting =
             inputs.Tracer.Pipeline.Tracer == GlobalIllumination::Tracer::SoftwareDistanceField;
        if ( const std::string_view missing = GlobalIllumination::VoxelLightingMissing( inputs.Tracer );
             readsVoxelLighting && !missing.empty() )
            return Common::MakeFormattedError<bool>( "surface cache radiosity: {}", missing );
        if ( !inputs.GIFrame.IsValid() || !inputs.PointLights.IsValid() || !inputs.SpotLights.IsValid() ||
             !inputs.WorldGridParams.IsValid() || !inputs.WorldGridCells.IsValid() || !inputs.EnvSpecular.IsValid() ||
             !inputs.GBufferDepth.IsValid() || !inputs.GBufferA.IsValid() || !inputs.GBufferEmissive.IsValid() ||
             !inputs.GBufferShadingWord.IsValid() )
            return Common::MakeError<bool>( "surface cache radiosity: the GI ray contract's reads are incomplete" );
        if ( inputs.Async && ( !buffers.LightingTileArgs.IsValid() || !buffers.LightingTiles.IsValid() ) )
            return Common::MakeError<bool>( "surface cache radiosity: the async path runs over the frame's "
                                            "lighting tiles, and none were listed (AddLightingTilesPass)" );
        if ( const auto program = EnsureRadiosityProgram( inputs.Tracer.Pipeline, inputs.Async ); !program )
            return program;
        std::array<RDG::TextureRef, kCapturedLayers.size()> layers;
        for ( std::size_t i = 0; i < layers.size(); ++i )
            layers[i] = import( m_Layers[i], kLayerNames[i] );
        const RDG::TextureRef   direct   = import( m_LitLayers[0], kLitLayerNames[0] );
        const RDG::TextureRef   indirect = import( m_LitLayers[1], kLitLayerNames[1] );
        const RDG::TextureRef   finalLit = import( m_LitLayers[2], kLitLayerNames[2] );
        GraphicsPipeline* const raw      = m_IndirectPipeline.get();
        const uint32_t          count    = static_cast<uint32_t>( frame.LightingPages.size() );
        const auto              all      = RDG::SubresourceRange::All();
        const RDG::TextureRef   trace    = import( m_RadiosityTrace, kRadiosityTraceName );

        // The radiosity probes' trace (UE LumenRadiosity's trace), one ray per atlas texel of the relit pages.
        ShaderPush::SurfaceRadiosityPush tracePush;
        tracePush.RadiosityFrame.x   = m_FrameUpdate ? m_FrameUpdate->NoiseIndex : 0u;
        tracePush.RadiosityFrame.y   = m_ResetRadiosity ? 1u : 0u;
        tracePush.RadiosityWeights.x = 1.0f / kRadiosityMaxFramesAccumulated;
        m_ResetRadiosity    = false;
        if ( inputs.Async )
        {
            // GPU-GI-CRITPATH: both passes as compute on the async compute queue (UE LumenRadiosity's
            // DistanceFieldTracingCS / IntegrateCS with the rest of the Lumen scene lighting). Added right after
            // the radiance cache's async update they read and ahead of the screen probes' async trace that reads
            // their FinalLighting, they join that one segment: no graphics wait on the cache in front of them and
            // no async wait on graphics behind them (the old raster path below forked and joined around each).
            constexpr RDG::PassFlags kAsyncPass = RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute;
            constexpr RDG::Access    kR         = RDG::Access::StorageRead;
            constexpr RDG::Access    kS         = RDG::Access::SampledCompute;
            ComputePipeline* const   tracePipe  = m_RadiosityAsyncPipeline.get();
            const RDG::BufferRef     tileArgs   = buffers.LightingTileArgs;
            graph.AddPass(
                 std::format( "SurfaceCache: Radiosity Trace ({} pages)", count ), kAsyncPass,
                 [&]( RDG::PassBuilder& pass )
                 {
                     using P     = SurfaceCacheRadiosityTraceShaderParameters;
                     auto  block = pass.Bindings( m_RadiosityAsyncLayout.Get( m_RadiosityAsyncShader ),
                                                  Renderer::GetPipelineRouteFill( *tracePipe ) );
                     block.Storage( P::SurfaceLightingPages, buffers.LightingPages, kR )
                          .Storage( P::GIFrameUB, inputs.GIFrame, kR )
                          .Storage( P::PointLightsUB, inputs.PointLights, kR )
                          .Storage( P::SpotLightsUB, inputs.SpotLights, kR )
                          .BindlessRead( inputs.LightFunctionAtlas, kS )
                          .Storage( P::LightGridParamsUB, inputs.WorldGridParams, kR )
                          .Storage( P::LightGridWorldCellsUB, inputs.WorldGridCells, kR )
                          .Storage( P::RadianceCacheParamsUB, inputs.Params, kR )
                          .Storage( P::RadianceCacheIndirectionUB, inputs.Indirection, kR )
                          .Storage( P::RadianceCacheProbesUB, inputs.Probes, kR )
                          .Texture( P::RadianceCacheIrradianceTexture, inputs.Irradiance, kS, all )
                          .Sampler( P::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                          .Texture( P::RadianceCacheDepthTexture, inputs.Depth, kS, all )
                          .Texture( P::EnvironmentSpecularTexture, inputs.EnvSpecular, kS, all )
                          .Texture( P::GBufferDepthTexture, inputs.GBufferDepth, kS, all )
                          .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                          .Texture( P::GBufferATexture, inputs.GBufferA, kS, all )
                          .Texture( P::GBufferEmissiveTexture, inputs.GBufferEmissive, kS, all )
                          .Texture( P::GBufferShadingWordTexture, inputs.GBufferShadingWord, kS, all )
                          .Texture( P::AtlasNormalTexture, layers[3], kS, all )
                          .Storage( kRadiosityTraceAtlas, trace, RDG::Access::StorageWrite )
                          .Storage( kTileArgs, tileArgs, kR )
                          .Storage( kTileList, buffers.LightingTiles, kR )
                          .PushConstants<ShaderPush::SurfaceRadiosityPush>();
                     pass.Read( tileArgs, RDG::Access::IndirectArgs );
                     GlobalIllumination::DeclareSurfaceCacheReads( block, inputs.Hits, kS );
                     GlobalIllumination::DeclareTracerReads( block, inputs.Tracer, kS );
                     if ( readsVoxelLighting )
                         GlobalIllumination::DeclareVoxelLightingReads( block, inputs.Tracer, kS );
                     if ( SamplesEmissiveLights( inputs.Tracer.Pipeline ) )
                         block.Texture( kRadiosityExcludedEmissive, layers[4], kS, all );
                 },
                 [tracePipe, tracePush, tileArgs]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( tracePush );
                     return Renderer::DispatchComputeIndirect( bindings, *tracePipe, tileArgs, 0u );
                 } );

            ComputePipeline* const integratePipe = m_IndirectAsyncPipeline.get();
            graph.AddPass(
                 std::format( "SurfaceCache: Indirect Lighting ({} pages)", count ), kAsyncPass,
                 [&]( RDG::PassBuilder& pass )
                 {
                     using P     = SurfaceCacheIndirectLightingShaderParameters;
                     auto  block = pass.Bindings( m_IndirectAsyncLayout.Get( m_IndirectAsyncShader ),
                                                  Renderer::GetPipelineRouteFill( *integratePipe ) );
                     block.Storage( P::SurfaceCardBuffer, buffers.Cards, kR )
                          .Storage( P::SurfaceCardPageBuffer, buffers.Pages, kR )
                          .Storage( P::SurfaceLightingPages, buffers.LightingPages, kR )
                          .Storage( P::RadianceCacheParamsUB, inputs.Params, kR )
                          .Storage( P::RadianceCacheIndirectionUB, inputs.Indirection, kR )
                          .Storage( P::RadianceCacheProbesUB, inputs.Probes, kR )
                          .Texture( P::RadianceCacheIrradianceTexture, inputs.Irradiance, kS, all )
                          .Sampler( P::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                          .Texture( P::RadianceCacheDepthTexture, inputs.Depth, kS, all )
                          .Texture( P::AtlasDirectLightingTexture, direct, kS, all )
                          .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                          .Texture( P::RadiosityTraceTexture, trace, kS, all )
                          .Storage( kIndirectLightingImage, indirect, RDG::Access::StorageWrite )
                          .Storage( kFinalLightingImage, finalLit, RDG::Access::StorageWrite )
                          .Storage( kTileArgs, tileArgs, kR )
                          .Storage( kTileList, buffers.LightingTiles, kR );
                     pass.Read( tileArgs, RDG::Access::IndirectArgs );
                     for ( std::size_t i = 0; i < layers.size(); ++i )
                         block.Texture( kLayerTextures[i], layers[i], kS, all );
                 },
                 [integratePipe, tileArgs]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     return Renderer::DispatchComputeIndirect( bindings, *integratePipe, tileArgs, 0u );
                 } );
            return BOOLSUCCESS;
        }
        GraphicsPipeline* const traceRaw = m_RadiosityPipeline.get();
        graph.AddPass(
             std::format( "SurfaceCache: Radiosity Trace ({} pages)", count ), RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 using P            = SurfaceCacheRadiosityTraceShaderParameters;
                 const auto& layout = m_RadiosityLayout.Get( m_RadiosityShader );
                 auto        block  = pass.Bindings( layout, RDG::NoOtherRouteFill() );
                 constexpr RDG::Access kR = RDG::Access::StorageRead;
                 constexpr RDG::Access kS = RDG::Access::SampledGraphics;
                 block.Storage( P::SurfaceLightingPages, buffers.LightingPages, kR )
                      .Storage( P::GIFrameUB, inputs.GIFrame, kR )
                      .Storage( P::PointLightsUB, inputs.PointLights, kR )
                      .Storage( P::SpotLightsUB, inputs.SpotLights, kR )
                      .BindlessRead( inputs.LightFunctionAtlas, kS )
                      .Storage( P::LightGridParamsUB, inputs.WorldGridParams, kR )
                      .Storage( P::LightGridWorldCellsUB, inputs.WorldGridCells, kR )
                      .Storage( P::RadianceCacheParamsUB, inputs.Params, kR )
                      .Storage( P::RadianceCacheIndirectionUB, inputs.Indirection, kR )
                      .Storage( P::RadianceCacheProbesUB, inputs.Probes, kR )
                      .Texture( P::RadianceCacheIrradianceTexture, inputs.Irradiance, kS, all )
                      .Sampler( P::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                      .Texture( P::RadianceCacheDepthTexture, inputs.Depth, kS, all )
                      .Texture( P::EnvironmentSpecularTexture, inputs.EnvSpecular, kS, all )
                      .Texture( P::GBufferDepthTexture, inputs.GBufferDepth, kS, all )
                      .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                      .Texture( P::GBufferATexture, inputs.GBufferA, kS, all )
                      .Texture( P::GBufferEmissiveTexture, inputs.GBufferEmissive, kS, all )
                      .Texture( P::GBufferShadingWordTexture, inputs.GBufferShadingWord, kS, all )
                      .Texture( P::AtlasNormalTexture, layers[3], kS, all )
                      .PushConstants<ShaderPush::SurfaceRadiosityPush>();
                 GlobalIllumination::DeclareSurfaceCacheReads( block, inputs.Hits, kS );
                 GlobalIllumination::DeclareTracerReads( block, inputs.Tracer, kS );
                 if ( readsVoxelLighting )
                     GlobalIllumination::DeclareVoxelLightingReads( block, inputs.Tracer, kS );
                 // The emission the hits leave out: the direct lighting sampled the emitters (GI-EMISSIVE-LIGHTS).
                 if ( SamplesEmissiveLights( inputs.Tracer.Pipeline ) )
                     block.Texture( kRadiosityExcludedEmissive, layers[4], kS, all );
                 pass.ColorTarget( 0, trace, RDG::LoadOp::Load() );
             },
             [traceRaw, tracePush, count]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( tracePush );
                 return Renderer::DrawProcedural( bindings, *traceRaw, nullptr, 6u, count );
             } );

        graph.AddPass(
             std::format( "SurfaceCache: Indirect Lighting ({} pages)", count ), RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 const auto& layout = m_IndirectLayout.Get( m_IndirectShader );
                 auto        block  = pass.Bindings( layout, RDG::NoOtherRouteFill() );
                 block.Storage( SurfaceCacheIndirectLightingShaderParameters::SurfaceCardBuffer, buffers.Cards,
                                RDG::Access::StorageRead )
                      .Storage( SurfaceCacheIndirectLightingShaderParameters::SurfaceCardPageBuffer, buffers.Pages,
                                RDG::Access::StorageRead )
                      .Storage( SurfaceCacheIndirectLightingShaderParameters::SurfaceLightingPages,
                                buffers.LightingPages, RDG::Access::StorageRead )
                      .Storage( SurfaceCacheIndirectLightingShaderParameters::RadianceCacheParamsUB, inputs.Params,
                                RDG::Access::StorageRead )
                      .Storage( SurfaceCacheIndirectLightingShaderParameters::RadianceCacheIndirectionUB,
                                inputs.Indirection, RDG::Access::StorageRead )
                      .Storage( SurfaceCacheIndirectLightingShaderParameters::RadianceCacheProbesUB, inputs.Probes,
                                RDG::Access::StorageRead )
                      .Texture( SurfaceCacheIndirectLightingShaderParameters::RadianceCacheIrradianceTexture,
                                inputs.Irradiance, RDG::Access::SampledGraphics, all )
                      .Sampler( SurfaceCacheIndirectLightingShaderParameters::LinearClampSampler,
                                RDG::SamplerDesc::LinearClamp() )
                      .Texture( SurfaceCacheIndirectLightingShaderParameters::RadianceCacheDepthTexture,
                                inputs.Depth, RDG::Access::SampledGraphics, all )
                      .Texture( SurfaceCacheIndirectLightingShaderParameters::AtlasDirectLightingTexture, direct,
                                RDG::Access::SampledGraphics, all )
                      .Sampler( SurfaceCacheIndirectLightingShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Texture( SurfaceCacheIndirectLightingShaderParameters::RadiosityTraceTexture, trace,
                                RDG::Access::SampledGraphics, all );
                 for ( std::size_t i = 0; i < layers.size(); ++i )
                     block.Texture( kLayerTextures[i], layers[i], RDG::Access::SampledGraphics, all )
                          .Sampler( SurfaceCacheIndirectLightingShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() );
                 pass.ColorTarget( 0, indirect, RDG::LoadOp::Load() );
                 pass.ColorTarget( 1, finalLit, RDG::LoadOp::Load() );
             },
             [raw, count]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 // Six vertices per relit page (its atlas rectangle), one instance per page.
                 return Renderer::DrawProcedural( bindings, *raw, nullptr, 6u, count );
             } );
        return BOOLSUCCESS;
    }
} // namespace Desert::Graphic::SurfaceCache
