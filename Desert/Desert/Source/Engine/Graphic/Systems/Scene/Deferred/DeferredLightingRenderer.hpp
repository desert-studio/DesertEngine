#pragma once

#include <Engine/Graphic/Systems/RenderSystem.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/PipelineBuilds.hpp>
#include <Engine/Graphic/ViewTargetLayouts.hpp>

#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/Materials/Deferred/MaterialDeferredLighting.hpp>
#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/Core/ShaderCompiler/ShadingModels/ShaderRootShadingModels.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/FrameGraphRefs.hpp>
#include <Engine/Graphic/FrameKeptBuffer.hpp>
#include <Engine/Graphic/Systems/Scene/Deferred/DeferredTileLists.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/ShaderProtocols/LightPayloadBytes.hpp>
#include <Engine/Graphic/LocalShadows.hpp>
#include <Engine/Graphic/LightGrid.hpp>
#include <Engine/Graphic/RenderMethods.hpp>

#include <Common/Core/JobSystem.hpp>
#include <Common/Core/Profiler.hpp>

#include <glm/glm.hpp>

#include <Common/Core/Logger.hpp>

#include <array>
#include <bit>
#include <chrono>
#include <future>
#include <format>
#include <vector>
#include <map>
#include <optional>
#include <utility>
#include <span>
#include <string>
#include <type_traits>
#include <string_view>
#include <Engine/Runtime/Services/Shader/ShaderLookup.hpp>

namespace Desert::Graphic::System
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct DeferredLightingWorldViewShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, DeviceDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearRepeatSampler );
        DESERT_SHADER_PARAMETER( StorageBuffer, LightGridWorldViewUB );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct DeferredLightingCompositeShaderParameters
    {
        DESERT_SHADER_PARAMETER( Sampler, LinearRepeatSampler );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferATexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferBTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWordTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferEmissiveTexture );
        DESERT_SHADER_PARAMETER( Texture, SsaoTexture );
        DESERT_SHADER_PARAMETER( Texture, SsrTexture );
        DESERT_SHADER_PARAMETER( Texture, GiDiffuseTexture );
        DESERT_SHADER_PARAMETER( Texture, GiSpecularTexture );
        DESERT_SHADER_PARAMETER( Texture, MegaLightsDiffuseTexture );
        DESERT_SHADER_PARAMETER( Texture, MegaLightsSpecularTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, SubsurfaceDiffuseTexture );
        DESERT_SHADER_PARAMETER( Texture, ScreenShadowMaskTexture );
        DESERT_SHADER_PARAMETER( Texture, LocalShadowMasksTexture );
        DESERT_SHADER_PARAMETER( Texture, GiBackfaceTexture );
        // "Deferred: Direct Lighting" -> "Deferred: Composite": a scattered texel's direct specular (the direct
        // program's storage image, the composite's texture) and the direct sum (the direct pass's colour target).
        DESERT_SHADER_PARAMETER( StorageTexture, DeferredDirectSpecularImage );
        DESERT_SHADER_PARAMETER( Texture, DeferredDirectSpecularTexture );
        DESERT_SHADER_PARAMETER( Texture, DeferredDirectLightingTexture );
    };

    // "Deferred: Tile Classify" (DeferredTileClassify.shader) and the tile list the tiled permutations of
    // DeferredLighting.shader read in their vertex stage (Common/DeferredTiles.glslh).
    struct DeferredTileShaderParameters
    {
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferBTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWordTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, DeferredTilesUB );
    };

    // GPU-TILE-CLASSIFY (UE Substrate ClassificationTiles): how a lighting pass covers the view. Fullscreen: one
    // triangle (RenderPipeline.TileClassify 0, or a G-buffer view). Simple / Complex: the tiles of that list
    // (Common/DeferredTiles.glslh), drawn indirectly; a tile with no geometry is drawn by neither.
    enum class DeferredTileClass : uint8_t
    {
        Fullscreen = 0,
        Simple,
        Complex,
    };

    // The graph textures the deferred composite samples, as refs of THIS frame's graph that the Composite node
    // declared reads of. An input not produced this frame is the system texture neutral for it (UE
    // GSystemTextures): never an unbound slot, never a skipped draw.
    struct DeferredCompositeInputs
    {
        RDG::TextureRef GBufferA;        // albedo + metallic
        RDG::TextureRef GBufferB;        // normal + roughness
        RDG::TextureRef GBufferShadingWord; // the uint shading word (R32_UINT)
        RDG::TextureRef GBufferDepth;       // device depth: world position is reconstructed from it
        RDG::TextureRef GBufferEmissive; // HDR emissive
        RDG::TextureRef SSAO;            // FrameTransients::SSAO, or System.White (AO = 1)
        RDG::TextureRef
             SunShadowMask;  // "Shadows: Ray Traced Sun" (DeferredScreenShadowMask); bound by its program only
        RDG::TextureRef SSR; // SSR's resolved reflection (rgb, a = coverage), or System.Black (the environment's)
        // The traced GI's final gather, per pixel: diffuse irradiance and specular radiance (FrameTransients::
        // GIDiffuse / GISpecular, SceneRenderer::AddFrameTracedGI), or System.Black (unread in the other GI
        // modes).
        RDG::TextureRef GIDiffuse;
        RDG::TextureRef GISpecular;
        // MegaLights' denoised, demodulated local lighting, diffuse and specular (System::MegaLightsRenderer), or
        // System.Black; bound by the MegaLights program only (DeferredShadowInput::MegaLightsLocalLights).
        // "Shadows: Ray Traced Local" (a 2D array, one layer per ShadowMaskSlot); bound by its program only.
        RDG::TextureRef LocalShadowMasks;
        RDG::TextureRef MegaLightsDiffuse;
        RDG::TextureRef MegaLightsSpecular;
        RDG::TextureRef GIBackface; // irradiance from -N, the light through a two-sided leaf ("GiBackfaceTexture")
        // SSS-PROFILE (CONTRACT §4): the demodulated diffuse of the screen-space scattered texels, written when the
        // view scatters (DeferredGIInput::SubsurfaceSplit); a 1x1 transient nothing writes otherwise.
        RDG::TextureRef SubsurfaceDiffuse;
        // The direct sum (ViewTargetFormats::kDeferredDirectLighting, the scene target's extent) and a scattered
        // texel's direct specular (kDeferredDirectSpecular; a 1x1 transient nothing reads when the view does
        // not scatter): written by "Deferred: Direct Lighting", read by "Deferred: Composite".
        RDG::TextureRef DirectLighting;
        RDG::TextureRef DirectSpecular;
        // The scene/view inputs (SceneViewInputsOf): cascades, environment cubes, BRDF LUT, cloud shadow map, the
        // water's caustics.
        SceneViewInputs View;
    };

    // The view's lights as graph buffers (ViewLightBuffers, uploaded by the graph's upload command before the
    // nodes that read them) plus the CPU copy of the grid's parameters: the dispatch size of "LightGrid".
    struct DeferredCompositeLights : ViewLightBuffers
    {
        LightGridParamsPayload Grid;
    };

    // FPS-SET-MEMO4: the view's kept light buffers (FrameKeptBuffer, a stable VkBuffer per frame slot), one per
    // buffer UploadLights makes; the caller (SceneRenderer, per view) owns it.
    struct DeferredLightBufferStore
    {
        FrameKeptBuffer Point;
        FrameKeptBuffer Spot;
        FrameKeptBuffer ShadowViews;
        FrameKeptBuffer GridParams;
        FrameKeptBuffer GridCells;
    };

    // Deferred lighting + G-buffer debug pass. Fullscreen: reads the scene renderer's MRT G-buffer and writes
    // the shaded (or debug) result into the scene target framebuffer, which the post chain then tonemaps.
    // Runs in the manual chain (like Tonemap), only when RenderPath == Deferred.
    class DeferredLightingRenderer final : public RenderSystem
    {
        // Defined below with the programs; the public declare helpers take it by reference.
        struct CompositeProgram;

    public:
        using RenderSystem::RenderSystem;
        // The permutation compiles in flight read no member, but the slots they land in are this object's: waited,
        // so none outlives the service it asks.
        ~DeferredLightingRenderer() override
        {
            for ( VariantWave& wave : m_VariantWaves )
                if ( wave.Shaders.valid() )
                    wave.Shaders.wait();
        }

        // The permutation of the direct-lighting program @p program (kCascadeProgram..kMegaLightsCascadeProgram;
        // each carries kDirectDefine, the shader without defines is the composite), cooked: ShippedByCook - the one
        // statement BuildProgram acquires and ProgramVariants lists.
        [[nodiscard]] static Core::ShaderVariant ProgramVariant( const std::size_t program )
        {
            Core::ShaderVariant variant;
            variant.Defines.emplace_back( kDirectDefine );
            // What the arm reads (kArmReads), as the defines that make the shader read it, in this order.
            const ArmReads& reads = kArmReads[program];
            if ( reads.SunMask )
                variant.Defines.emplace_back( kSunShadowScreenMaskDefine );
            if ( reads.MegaLights )
                variant.Defines.emplace_back( kMegaLightsDefine );
            if ( reads.LocalMasks )
                variant.Defines.emplace_back( kLocalShadowScreenMaskDefine );
            // Shadows VirtualMaps: the same masks by slot, and the virtual map itself (no atlas) for what the
            // masks do not hold - the subsurface transmission (DeferredLighting.shader DESERT_LOCAL_SHADOW_VSM).
            if ( reads.VirtualLocal )
                variant.Defines.emplace_back( kLocalShadowVsmDefine );
            variant.ShippedByCook = true;
            return variant;
        }

        // Every permutation the renderer acquires, cooked by the package (PackageCook CookShaderVariants).
        [[nodiscard]] static std::vector<Core::CookedProgramVariant> ProgramVariants()
        {
            std::vector<Core::CookedProgramVariant> variants;
            for ( std::size_t index = kCascadeProgram; index < kProgramDebugNames.size(); ++index )
            {
                variants.push_back( { "DeferredLighting", ProgramVariant( index ) } );
                for ( std::size_t tiled = 0; tiled < kTiledClassCount; ++tiled )
                    variants.push_back( { "DeferredLighting", TileVariant( ProgramVariant( index ), tiled ) } );
                for ( const uint32_t model : TileModels() )
                    variants.push_back( { "DeferredLighting", ModelVariant( ProgramVariant( index ), model ) } );
            }
            for ( std::size_t tiled = 0; tiled < kTiledClassCount; ++tiled )
                variants.push_back( { "DeferredLighting", TileVariant( Core::ShaderVariant{}, tiled ) } );
            // FPS-DIRECT-TILES2: the composite's per-model permutations (the shader without defines, folded).
            for ( const uint32_t model : TileModels() )
                variants.push_back( { "DeferredLighting", ModelVariant( Core::ShaderVariant{}, model ) } );
            return variants;
        }

        // FPS-DIRECT-TILES (UE ClusteredDeferredShading's per-shading-model tile types): the direct program
        // @p variant drawn as the tiles of model @p model's own list - every geometry texel of such a tile is
        // model index @p model, so DeferredLighting.shader folds the model to that constant
        // (DESERT_DEFERRED_TILE_MODEL) and the program holds only that model's functions. Cooked.
        [[nodiscard]] static Core::ShaderVariant ModelVariant( Core::ShaderVariant variant, const uint32_t model )
        {
            variant.Defines.emplace_back( kTilesDefine );
            variant.Defines.emplace_back( std::format( "{}={}", kTileModelDefine, model ) );
            variant.ShippedByCook = true;
            return variant;
        }

        // The shading-model indices that get a list and a folded permutation of their own: every model of the
        // loaded set (ShaderRootShadingModels) but DefaultLit, whose tiles are the SIMPLE list already. Empty when
        // the set did not load - said here; every complex tile is then a mixed one (the same picture).
        [[nodiscard]] static std::vector<uint32_t> TileModels()
        {
            std::vector<uint32_t>                    models;
            const Core::ShadingModels::ShaderRootSet held = Core::ShadingModels::ShaderRootShadingModels();
            if ( !held->IsSuccess() )
            {
                LOG_ERROR( "Deferred lighting: the shading models did not load ({}): no per-model tile lists",
                           held->GetError() );
                return models;
            }
            for ( const Core::ShadingModels::ShadingModelEntry& entry : held->GetValue().Registry.Entries() )
                if ( entry.Manifest.Name != kTileSimpleModel && entry.Index < DeferredTileLists::kMaxModelLists )
                    models.push_back( entry.Index );
            return models;
        }

        // @p variant drawn as the tiles of list @p tiled (kSimpleTiles / kComplexTiles; DeferredLighting.shader
        // DESERT_DEFERRED_TILES, and DESERT_DEFERRED_TILE_SIMPLE for the DefaultLit-only list), cooked.
        [[nodiscard]] static Core::ShaderVariant TileVariant( Core::ShaderVariant variant, const std::size_t tiled )
        {
            variant.Defines.emplace_back( kTilesDefine );
            if ( tiled == kSimpleTiles )
                variant.Defines.emplace_back( kTileSimpleDefine );
            variant.ShippedByCook = true;
            return variant;
        }

        virtual Common::BoolResultStr Initialize() override
        {
            // THE STAGE'S SPLIT, SAID ONCE (LOADING-SCREEN D7): each creation below is timed and the one line at
            // the end names them, so a cold run shows which step holds the renderer-build slice.
            using Clock     = std::chrono::steady_clock;
            auto       mark = Clock::now();
            const auto lap  = [&mark]()
            {
                const auto   now = Clock::now();
                const double ms  = std::chrono::duration<double, std::milli>( now - mark ).count();
                mark             = now;
                return ms;
            };
            // The shader without defines is the composite; every direct program is a permutation of it.
            m_Composite.Shader = Runtime::FindShader( "DeferredLighting" );
            if ( !m_Composite.Shader )
                return Common::MakeError( "DeferredLighting shader not found" );
            // ONLY WHAT A FRAME DRAWS, AND NO WAIT HERE (RUNTIME-BOOT-SHOW D12): the composite and its tiled /
            // per-model permutations go to the driver on the JobSystem now (CreateAsync); a direct-lighting arm
            // (one of six, each with its tiled and per-model permutations) is submitted by the first frame whose
            // shadow input asks for it (FillMaterial). Building all six here was ~91 compiles waited for on the
            // window's thread; a frame's arm is ~13. The reveal waits for them through the content gate
            // (PipelineBuilds Pending(Engine)); a driver refusal is settled by the frame it lands in.
            m_Arms.fill( ArmState::Unrequested );
            m_Active            = kCascadeProgram;
            m_Refusals          = {};
            m_ModelListMask     = 0u;
            m_SettledGeneration = kNeverSettled;
            if ( const Common::BoolResultStr composite = BuildComposite(); !composite )
                return Common::MakeError( std::format( "Deferred lighting: {}", composite.GetError() ) );
            const double compositeMs = lap();

            m_GridShader = Runtime::FindShader( "LightGridBuild" );
            if ( !m_GridShader )
                return Common::MakeError( "LightGridBuild shader not found" );
            const auto gridPipeline =
                 ComputePipeline::Create( { .Shader = m_GridShader, .DebugName = "LightGridBuild" } );
            if ( !gridPipeline )
                return Common::MakeError( gridPipeline.GetError() );
            m_GridPipeline      = gridPipeline.GetValue();
            const double gridMs = lap();

            m_WorldViewShader = Runtime::FindShader( "LightGridWorldView" );
            if ( !m_WorldViewShader )
                return Common::MakeError( "LightGridWorldView shader not found" );

            m_ClassifyShader = Runtime::FindShader( "DeferredTileClassify" );
            if ( !m_ClassifyShader )
                return Common::MakeError( "DeferredTileClassify shader not found" );
            const auto classifyPipeline =
                 ComputePipeline::Create( { .Shader = m_ClassifyShader, .DebugName = "DeferredTileClassify" } );
            if ( !classifyPipeline )
                return Common::MakeError( classifyPipeline.GetError() );
            m_ClassifyPipeline      = classifyPipeline.GetValue();
            const double classifyMs = lap();
            SubmitCompositeVariants();
            const double permutationsMs = lap();
            LOG_INFO( "[DeferredLighting] initialize: composite {:.1f} ms, light grid {:.1f} ms, tile classify "
                      "{:.1f} ms, composite permutations queued {:.1f} ms",
                      compositeMs, gridMs, classifyMs, permutationsMs );
            return BOOLSUCCESS;
        }

        // True when "Deferred: Tile Classify" can run (its pipeline built at Initialize).
        [[nodiscard]] bool ClassifyReady() const noexcept
        {
            return m_ClassifyPipeline != nullptr;
        }

        // True when the arm this frame draws (DrawnArmOf @p shadow, the answer FillMaterial gives next) and the
        // composite have both tiled permutations built and the classify is ready: the view may draw by tiles
        // (RenderPipeline.TileClassify). A permutation that did not build was said with its reason (SettleLanded).
        // The arm named here is the one FillMaterial draws by tiles: what lands in between cannot unbuild it.
        [[nodiscard]] bool TileClassifyReady( const DeferredShadowInput& shadow ) const
        {
            m_TiledArm = DrawnArmOf( shadow );
            if ( !m_ClassifyPipeline )
                return false;
            const std::size_t program = m_TiledArm;
            for ( std::size_t tiled = 0; tiled < kTiledClassCount; ++tiled )
                if ( !Built( m_TiledPrograms[program][tiled] ) || !Built( m_TiledComposite[tiled] ) )
                    return false;
            return true;
        }

        // GRAPH BUILD (before "Deferred: Tile Classify"): the tile lists of a @p width x @p height view (the
        // lighting targets' extent), their header uploaded - both draw records empty, the complex one's first
        // vertex past the simple list, and the extent the classify and the vertex stage read.
        // FPS-DIRECT-TILES: then the mixed tiles' record, the mask of the models with a list of their own
        // (ModelListMask) and one record per model index, each list's first vertex past the lists before it.
        // FPS-SET-MEMO4: the buffer is the caller's kept one (@p kept, a stable VkBuffer per frame slot); refused
        // when it cannot be made or imported.
        Common::ResultStr<DeferredTileLists> CreateTileLists( RDG::Builder& graph, const uint32_t width,
                                                              const uint32_t height, FrameKeptBuffer& kept ) const
        {
            DeferredTileLists lists;
            lists.Tiles          = glm::uvec2( TileGrid( width ), TileGrid( height ) );
            lists.Extent         = glm::uvec2( width, height );
            const uint32_t count = lists.Tiles.x * lists.Tiles.y;
            // The mask this frame's classify fills is the one its declares draw by (a compile landing later in
            // the frame changes m_ModelListMask for the next frame's lists, never between the two).
            m_ListedModelMask = m_ModelListMask;
            // The lists up to the mask's highest model: a model index past it is never listed (the classify tests
            // the mask), so its list takes no memory.
            const uint32_t modelLists =
                 m_ListedModelMask == 0u ? 0u : 32u - static_cast<uint32_t>( std::countl_zero( m_ListedModelMask ) );
            const uint64_t bytes =
                 ( uint64_t{ kTileHeaderWords } +
                   uint64_t{ DeferredTileLists::kListsBeforeModels + modelLists } * uint64_t{ count } ) *
                 sizeof( uint32_t );
            const Common::ResultStr<RDG::BufferRef> buffer = kept.Register( graph, bytes, "DeferredTiles" );
            if ( !buffer )
                return Common::MakeError<DeferredTileLists>( buffer.GetError() );
            lists.Buffer = buffer.GetValue();
            // Both draw records, the extent, then both dispatch records (Common/DeferredTiles.glslh).
            std::array<uint32_t, kTileHeaderWords> header = {
                 0u, 1u, 0u, 0u, 0u, 1u, count * kTileVertices, 0u, width, height, lists.Tiles.x, count, 0u, 1u,
                 1u, 0u, 0u, 1u, 1u, 0u, 0u, 1u, 2u * count * kTileVertices, 0u, m_ListedModelMask, 0u, 0u, 0u };
            for ( uint32_t model = 0; model < DeferredTileLists::kMaxModelLists; ++model )
            {
                const uint32_t word = DeferredTileLists::kModelDrawWord + 4u * model;
                header[word + 1u]   = 1u;
                header[word + 2u]   = ( DeferredTileLists::kListsBeforeModels + model ) * count * kTileVertices;
            }
            graph.QueueBufferUpload( lists.Buffer, std::as_bytes( std::span<const uint32_t>( header ) ) );
            return Common::MakeSuccess( lists );
        }

        // SETUP of "Deferred: Tile Classify": the G-buffer normal and shading word read, the lists written.
        void DeclareClassifyBindings( RDG::PassBuilder& pass, const RDG::TextureRef normal,
                                      const RDG::TextureRef shadingWord, const RDG::BufferRef tiles ) const
        {
            if ( !m_ClassifyPipeline )
                return;
            pass.Bindings( m_ClassifyLayout.Get( m_ClassifyShader ),
                           Renderer::GetPipelineRouteFill( *m_ClassifyPipeline ) )
                 .Sampler( DeferredTileShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                 .Texture( DeferredTileShaderParameters::GBufferBTexture, normal, RDG::Access::SampledCompute,
                           RDG::SubresourceRange::All() )
                 .Texture( DeferredTileShaderParameters::GBufferShadingWordTexture, shadingWord,
                           RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                 .Storage( DeferredTileShaderParameters::DeferredTilesUB, tiles, RDG::Access::StorageWrite );
        }

        // EXEC of the same node: one workgroup per tile (DeferredTileClassify.shader LocalSize 8 x 8).
        [[nodiscard]] Common::BoolResultStr RecordClassify( const RDG::PassContext& context,
                                                            const glm::uvec2&       tiles ) const
        {
            if ( !m_ClassifyPipeline )
                return Common::MakeError( "Deferred: Tile Classify: the classify pipeline is not initialised" );
            DESERT_PROFILE_PASS( "Deferred: Tile Classify" );
            const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            return Renderer::GetInstance().DispatchCompute( bindings, *m_ClassifyPipeline, tiles.x, tiles.y, 1 );
        }

        // The Shadows methods this renderer could not build a program for on this device - refused at submit, or
        // by the driver when the arm's compile landed (SettleLanded, which says those itself) - which SceneRenderer
        // hands to ResolveRenderMethods so the view renders the next method down instead.
        [[nodiscard]] const ProgramRefusals& Refusals() const
        {
            return m_Refusals;
        }

        // The arms refused so far are acquired and submitted again - the shader service recompiled a program
        // since (SceneRenderer::RetryRefusedProgramsAfterRecompile), so new bytes may build - and every permutation
        // missing from an arm that drew or from the composite is submitted again. Nothing waits (RUNTIME-BOOT-SHOW
        // D13): the frames settle them as they land (SettleLanded), as the first submission. Refusals() then holds
        // the submissions refused at once; a driver refusal is said by the frame that settles it.
        void RetryRefusedPrograms()
        {
            m_Refusals = {};
            for ( std::size_t arm = 0; arm < m_Programs.size(); ++arm )
            {
                if ( m_Arms[arm] == ArmState::Refused )
                    RequestArm( arm, false );
                else if ( m_Arms[arm] == ArmState::Ready )
                    SubmitArmVariants( arm );
            }
            SubmitCompositeVariants();
        }

        // The "Light Grid (World)" view mode's pipeline for a target of @p format at @p samples (the view's post
        // input), made the first time it is asked for.
        [[nodiscard]] Common::BoolResultStr PrepareWorldView( const Core::Formats::ImageFormat format,
                                                              const uint32_t                   samples )
        {
            if ( !m_WorldViewShader )
                return Common::MakeError( "Debug: LightGridWorld: the LightGridWorldView shader is not loaded" );
            const auto key = std::make_pair( static_cast<int>( format ), samples );
            if ( const auto it = m_WorldViewPipelines.find( key ); it != m_WorldViewPipelines.end() )
            {
                m_WorldView = it->second;
                return BOOLSUCCESS;
            }
            GraphicsPipelineSpecification spec;
            spec.DebugName = "LightGridWorldView";
            spec.TargetLayout =
                 RenderTargetLayout{ .ColorFormats = { format }, .DepthFormat = std::nullopt, .Samples = samples };
            spec.Shader            = m_WorldViewShader;
            spec.DepthTestEnabled  = false;
            spec.DepthWriteEnabled = false;
            const auto pipeline    = Graphic::GraphicsPipeline::Create( spec );
            if ( !pipeline )
                return Common::MakeError( pipeline.GetError() );
            m_WorldView = m_WorldViewPipelines.emplace( key, pipeline.GetValue() ).first->second;
            return BOOLSUCCESS;
        }

        // SETUP of "Debug: LightGridWorld": the G-buffer depth, the inverse view-projection it was rasterised with
        // (@p view, an uploaded mat4), the world grid's parameters and cells.
        void DeclareWorldViewBindings( RDG::PassBuilder& pass, RDG::TextureRef depth, RDG::BufferRef view,
                                       const ViewLightBuffers& lights ) const
        {
            if ( !m_WorldView )
                return;
            pass.Bindings( m_WorldViewLayout.Get( m_WorldViewShader ), RDG::NoOtherRouteFill() )
                 .Texture( DeferredLightingWorldViewShaderParameters::DeviceDepthTexture, depth,
                           RDG::Access::SampledGraphics, RDG::SubresourceRange::All() )
                 .Sampler( DeferredLightingWorldViewShaderParameters::LinearRepeatSampler,
                           RDG::SamplerDesc::LinearRepeat() )
                 .Storage( DeferredLightingWorldViewShaderParameters::LightGridWorldViewUB, view,
                           RDG::Access::StorageRead )
                 .Storage( kLightGridParamsBlock, lights.WorldGridParams, RDG::Access::StorageRead )
                 .Storage( kLightGridWorldCellsBlock, lights.WorldGridCells, RDG::Access::StorageRead );
        }

        [[nodiscard]] Common::BoolResultStr RecordWorldView( const RDG::PassContext& context ) const
        {
            if ( !m_WorldView )
                return Common::MakeError( "Debug: LightGridWorld: no pipeline was prepared for the target" );
            const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            return Renderer::GetInstance().DrawFullscreen( bindings, *m_WorldView, nullptr );
        }

        // Not a render-graph pass — driven from SceneRenderer's manual chain after the geometry graph.

        // GRAPH BUILD (before the Composite node): the lights as graph buffers, each uploaded by the graph's
        // upload command. No light is one zeroed entry (a storage buffer is never empty); the counts are the
        // material's LightsMetadata. @p grid = MakeLightGridParams of this view: its
        // parameters are uploaded too and its cell buffer created, which "LightGrid" fills.
        // FPS-SET-MEMO4: every buffer is the view's kept one (@p kept, a stable VkBuffer per frame slot), not a
        // graph transient; refused when one cannot be made or imported.
        static Common::ResultStr<DeferredCompositeLights>
        UploadLights( RDG::Builder& graph, const ShaderProtocols::PointLight& points,
                      const ShaderProtocols::SpotLight& spots, const std::vector<LocalShadowViewPayload>& shadowViews,
                      const LightGridParamsPayload& grid, DeferredLightBufferStore& kept )
        {
            using Made        = Common::ResultStr<RDG::BufferRef>;
            const auto upload = [&graph]( FrameKeptBuffer& into, const std::span<const std::byte> bytes,
                                          const std::string_view name ) -> Made
            {
                const Made buffer = into.Register( graph, bytes.size(), name );
                if ( buffer )
                    graph.QueueBufferUpload( buffer.GetValue(), bytes );
                return buffer;
            };
            const Made point  = upload( kept.Point, ShaderProtocols::LightPayloadBytes( points.PointLights ),
                                        "Lights.Point" );
            const Made spot   = upload( kept.Spot, ShaderProtocols::LightPayloadBytes( spots.SpotLights ),
                                        "Lights.Spot" );
            const Made shadow = upload( kept.ShadowViews, ShaderProtocols::LightPayloadBytes( shadowViews ),
                                        "Lights.ShadowViews" );
            const Made params =
                 upload( kept.GridParams, std::as_bytes( std::span<const LightGridParamsPayload>( &grid, 1 ) ),
                         "Lights.GridParams" );
            const Made cells = kept.GridCells.Register( graph, LightGridCellBufferBytes( grid ), "Lights.GridCells" );
            for ( const Made* made : { &point, &spot, &shadow, &params, &cells } )
                if ( !*made )
                    return Common::MakeError<DeferredCompositeLights>( made->GetError() );
            DeferredCompositeLights lights;
            lights.Point       = point.GetValue();
            lights.Spot        = spot.GetValue();
            lights.ShadowViews = shadow.GetValue();
            lights.GridParams  = params.GetValue();
            lights.GridCells   = cells.GetValue();
            lights.Grid        = grid;
            return Common::MakeSuccess( lights );
        }

        // GRAPH BUILD (before "LightGridWorld"): the world layout's parameters uploaded and its cell buffer
        // created, its pool allocator (the buffer's first uint) zeroed by an upload, into @p lights' World* refs.
        // @p grid = MakeLightGridWorldParams of this view. The point and spot buffers are the ones UploadLights
        // made: the world layout lists the SAME lights, there is no second light list.
        static void UploadWorldGrid( RDG::Builder& graph, const LightGridParamsPayload& grid,
                                     ViewLightBuffers& lights )
        {
            lights.WorldGridParams = graph.CreateBuffer( RDG::BufferDesc{ sizeof( LightGridParamsPayload ) },
                                                         "Lights.WorldGridParams" );
            graph.QueueBufferUpload( lights.WorldGridParams,
                                     std::as_bytes( std::span<const LightGridParamsPayload>( &grid, 1 ) ) );
            lights.WorldGridCells    = graph.CreateBuffer( RDG::BufferDesc{ LightGridCellBufferBytes( grid ) },
                                                           "Lights.WorldGridCells" );
            constexpr uint32_t kZero = 0u;
            graph.QueueBufferUpload( lights.WorldGridCells,
                                     std::as_bytes( std::span<const uint32_t>( &kZero, 1 ) ) );
        }

        // SETUP of a light-grid compute node ("LightGrid" for the frustum layout, "LightGridWorld" for the world
        // one): its one block — the layout's grid parameters and both light buffers read, its cell buffer written.
        void DeclareGridBindings( RDG::PassBuilder& pass, const ViewLightBuffers& lights,
                                  LightGridLayout layout ) const
        {
            if ( !m_GridPipeline )
                return;
            const bool world = layout == LightGridLayout::WorldClipmaps;
            pass.Bindings( m_GridLayout.Get( m_GridShader ), Renderer::GetPipelineRouteFill( *m_GridPipeline ) )
                 .Storage( kLightGridParamsBlock, world ? lights.WorldGridParams : lights.GridParams,
                           RDG::Access::StorageRead )
                 .Storage( ShaderProtocols::PointLight::Parameter, lights.Point, RDG::Access::StorageRead )
                 .Storage( ShaderProtocols::SpotLight::Parameter, lights.Spot, RDG::Access::StorageRead )
                 .Storage( kLightGridCellsBlock, world ? lights.WorldGridCells : lights.GridCells,
                           RDG::Access::StorageWrite );
        }

        // EXEC of the same node: one thread per cell (LightGridBuild.shader's LocalSize 4 x 4 x 4).
        [[nodiscard]] Common::BoolResultStr RecordGrid( const RDG::PassContext& context, const glm::uvec3& cells )
        {
            if ( !m_GridPipeline )
                return Common::MakeError( "LightGrid: the light-grid pipeline is not initialised" );
            constexpr uint32_t      kGroup = 4u;
            const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            return Renderer::GetInstance().DispatchCompute(
                 bindings, *m_GridPipeline, ( cells.x + kGroup - 1u ) / kGroup, ( cells.y + kGroup - 1u ) / kGroup,
                 ( cells.z + kGroup - 1u ) / kGroup );
        }

        // SETUP of "Deferred: Composite", FIRST: the material's values for this frame (lead decision B - a
        // material whose route fill the setup validates is filled before the validation reads it, never in the
        // exec). lightDir.xyz = the direction the sun travels; lightColor.rgb/.a = colour/intensity; cameraPos.xyz
        // = camera world position; debugMode selects a raw channel (0 = lit); gi.Mode picks the indirect-light
        // source (0 = off, 1 = screen-space, 2 = the traced final gather under SSAO, 3 = the traced final gather
        // occluded by its own short-range AO; 2 and 3 read GIDiffuse / GISpecular / GIBackface).
        void FillMaterial( const glm::vec4& lightDir, const glm::vec4& lightColor, const glm::vec4& light1Dir,
                           const glm::vec4& light1Color, const glm::vec4& cameraPos,
                           const glm::mat4& invJitteredViewProjection, int debugMode, uint32_t pointCount,
                           uint32_t spotCount, const DeferredShadowInput& shadow, const DeferredGIInput& gi,
                           bool ssaoEnabled, const CloudShadowInput& cloudShadow,
                           const DeferredEnvironmentInput& environment, const glm::mat4& jitteredViewProjection,
                           const bool tiles )
        {
            // THE ARM IS DECIDED ONCE PER FRAME, after the compiles landed since the last frame are settled:
            // the arm the shadow input asks for once it has landed; until then the arm drawn before, where this
            // frame holds its inputs (UE's PSO precache draws on with what it has); else the asked arm, whose draws
            // are skipped until it lands. By tiles (@p tiles: TileClassifyReady said yes this frame) it is the
            // arm TileClassifyReady named, whose tiled permutations it saw built - a compile landing between the
            // two could make another arm the answer, one whose tiled permutation the driver refused.
            SettleLanded();
            m_Active = tiles ? m_TiledArm : DrawnArmOf( shadow );
            if ( const std::size_t wanted = ActiveProgramOf( shadow ); m_Arms[wanted] == ArmState::Unrequested )
                RequestArm( wanted, true );
            // One frame's values for every pass that draws: the direct program this arm picked and the composite
            // (the environment's reader) - their two tiled permutations when @p tiles (the caller asked
            // TileClassifyReady), else the fullscreen ones.
            if ( m_Composite.Material )
                ReportEnvironmentGap( environment );
            std::array<CompositeProgram*, 2 * kTiledClassCount> programs{};
            if ( tiles )
                programs = { &m_TiledPrograms[m_Active][kSimpleTiles], &m_TiledPrograms[m_Active][kComplexTiles],
                             &m_TiledComposite[kSimpleTiles], &m_TiledComposite[kComplexTiles] };
            else
                programs = { &m_Programs[m_Active], &m_Composite, nullptr, nullptr };
            for ( const CompositeProgram* program : programs )
            {
                if ( program == nullptr || !program->Material )
                    continue;
                program->Material->BindInputs( lightDir, lightColor, light1Dir, light1Color, cameraPos,
                                               invJitteredViewProjection, debugMode, pointCount, spotCount,
                                               shadow, gi, ssaoEnabled, cloudShadow, environment,
                                               jitteredViewProjection );
            }
            if ( !tiles )
                return;
            for ( uint32_t model = 0; model < DeferredTileLists::kMaxModelLists; ++model )
            {
                if ( ( m_ListedModelMask & ( 1u << model ) ) == 0u )
                    continue;
                // The direct program's folded permutation and the composite's (FPS-DIRECT-TILES2).
                const std::array<const CompositeProgram*, 2> folded = { &m_ModelPrograms[m_Active][model],
                                                                        &m_ModelComposites[model] };
                for ( const CompositeProgram* program : folded )
                {
                    if ( !program->Material )
                        continue;
                    program->Material->BindInputs( lightDir, lightColor, light1Dir, light1Color, cameraPos,
                                                   invJitteredViewProjection, debugMode, pointCount, spotCount,
                                                   shadow, gi, ssaoEnabled, cloudShadow, environment,
                                                   jitteredViewProjection );
                }
            }
        }

        // SETUP of "Deferred: Direct Lighting", after FillMaterial (GPU-TURN-3; UE RenderLights): the direct
        // program's one block (block 0) - the G-buffer, the light rows or MegaLights' lighting, the sun's and the
        // local lights' shadow inputs and the scene/view inputs its layout declares (cascades, cloud shadow, light
        // grid) - and its colour target, inputs.DirectLighting. UE's shared-sampler form: every input is a
        // separate texture read through the three sampler states the pass binds once. It reads no GI, AO or
        // reflection: nothing the async chain writes, so the graph runs it on the graphics queue inside the async
        // window.
        // @p tileClass: the whole view, or one tile list of @p tiles (the classify's buffer, read by the vertex
        // stage and as the draw's indirect record).
        void DeclareDirectBindings( RDG::PassBuilder& pass, const DeferredCompositeInputs& inputs,
                                    const ViewLightBuffers& lights, const DeferredTileClass tileClass,
                                    const RDG::BufferRef tiles ) const
        {
            const CompositeProgram& program = DirectProgramOf( m_Active, tileClass );
            // RENDER-THREADS M1: the program is chosen ONCE, here; the exec draws this one (the one whose material
            // the graph prepared), whatever m_Active says by then.
            const std::size_t classIndex   = static_cast<std::size_t>( tileClass );
            m_DeclaredPrograms[classIndex] = nullptr;
            if ( !program.Pipeline || !program.Material )
                return;
            m_DeclaredPrograms[classIndex] = &program;
            DeclareDirectBlock( pass, program, inputs, lights, tileClass, tiles );
            // FPS-DIRECT-TILES: the complex tiles' pass draws the mixed list with the dispatch (block 0) and each
            // model's own list with its folded program (blocks 1..), in one render pass.
            // Only the complex tiles' pass owns the model blocks (a pass of another class leaves them).
            if ( tileClass == DeferredTileClass::Complex )
            {
                m_DeclaredModelCount = 0u;
                for ( uint32_t model = 0; model < DeferredTileLists::kMaxModelLists; ++model )
                {
                    const CompositeProgram& folded = m_ModelPrograms[m_Active][model];
                    if ( ( m_ListedModelMask & ( 1u << model ) ) == 0u || !folded.Pipeline || !folded.Material )
                        continue;
                    DeclareDirectBlock( pass, folded, inputs, lights, tileClass, tiles );
                    m_DeclaredModels[m_DeclaredModelCount++] = { &folded, model };
                }
            }
            if ( tileClass != DeferredTileClass::Fullscreen )
                pass.Read( tiles, RDG::Access::IndirectArgs );
            // Every geometry texel is written; a sky texel is discarded and never read (the composite returns
            // first). The complex tiles' pass follows the simple tiles' into the same target: it keeps them.
            const RDG::LoadOp load =
                 tileClass == DeferredTileClass::Complex ? RDG::LoadOp::Load() : RDG::LoadOp::DontCare();
            pass.ColorTarget( 0, inputs.DirectLighting, load );
        }

        // One direct program's block of "Deferred: Direct Lighting" (DeclareDirectBindings), in declaration order.
        void DeclareDirectBlock( RDG::PassBuilder& pass, const CompositeProgram& program,
                                 const DeferredCompositeInputs& inputs, const ViewLightBuffers& lights,
                                 const DeferredTileClass tileClass, const RDG::BufferRef tiles ) const
        {
            constexpr RDG::Access           kRead  = RDG::Access::SampledGraphics;
            constexpr RDG::SubresourceRange kWhole = RDG::SubresourceRange::All();
            const SlottedLayout&            slotted = program.Layout.GetSlotted( program.Shader );
            const auto&                     layout  = slotted.Layout;
            pass.Prepares( *program.Material->GetMaterialExecutor() );
            auto block = pass.Bindings( layout, program.Material->GetMaterialExecutor()->GetRouteFill() );
            DeclareGBufferReads( block, inputs, false );
            block.Storage( DeferredLightingCompositeShaderParameters::DeferredDirectSpecularImage,
                           inputs.DirectSpecular, RDG::Access::StorageWrite );
            // The light rows and their shadow views: the light-grid loop's. The MegaLights program reads
            // MegaLights' lighting instead.
            const ArmReads& reads = kArmReads[m_Active];
            if ( reads.MegaLights )
                block.Texture( DeferredLightingCompositeShaderParameters::MegaLightsDiffuseTexture,
                               inputs.MegaLightsDiffuse, kRead, kWhole )
                     .Texture( DeferredLightingCompositeShaderParameters::MegaLightsSpecularTexture,
                               inputs.MegaLightsSpecular, kRead, kWhole );
            else
                block.Storage( ShaderProtocols::PointLight::Parameter, lights.Point, RDG::Access::StorageRead )
                     .Storage( ShaderProtocols::SpotLight::Parameter, lights.Spot, RDG::Access::StorageRead )
                     .BindlessRead( lights.LightFunctionAtlas, kRead );
            if ( reads.SunMask )
                block.Texture( DeferredLightingCompositeShaderParameters::ScreenShadowMaskTexture,
                               inputs.SunShadowMask, kRead, kWhole );
            if ( reads.LocalMasks )
                block.Texture( DeferredLightingCompositeShaderParameters::LocalShadowMasksTexture,
                               inputs.LocalShadowMasks, kRead, kWhole );
            if ( layout )
                BindSceneViewInputs( block, inputs.View, slotted.Slots );
            // The indirect-argument read of the buffer is the pass's, once (DeclareDirectBindings).
            if ( tileClass != DeferredTileClass::Fullscreen )
                block.Storage( DeferredTileShaderParameters::DeferredTilesUB, tiles, RDG::Access::StorageRead );
        }

        // SETUP of "Deferred: Composite", after "Deferred: Direct Lighting"'s: the node's block (block 0) -
        // the G-buffer, the AO, the reflections, the traced GI, the subsurface split's target, the direct pass's
        // two targets and the scene/view inputs the composite's layout declares (the sky's cubes and LUT, the
        // captures, the radiance cache). No light and no shadow: the direct pass summed them (UE
        // DiffuseIndirectComposite).
        // FPS-DIRECT-TILES2 (UE: every tiled pass reads the same per-class tile lists): the complex tiles'
        // composite draws the mixed list with the dispatch (block 0) and each model's own list with its folded
        // permutation (blocks 1..), in one render pass - the lists the direct pass draws, so both cover the same
        // tiles.
        void DeclareCompositeBindings( RDG::PassBuilder& pass, const DeferredCompositeInputs& inputs,
                                       const DeferredTileClass tileClass, const RDG::BufferRef tiles ) const
        {
            const CompositeProgram& program    = CompositeProgramOf( tileClass );
            const std::size_t       classIndex = static_cast<std::size_t>( tileClass );
            m_DeclaredComposites[classIndex]   = nullptr;
            if ( !program.Pipeline || !program.Material )
                return;
            m_DeclaredComposites[classIndex] = &program;
            DeclareCompositeBlock( pass, program, inputs, tileClass, tiles );
            // Only the complex tiles' pass owns the model blocks (a pass of another class leaves them).
            if ( tileClass == DeferredTileClass::Complex )
            {
                m_DeclaredCompositeModelCount = 0u;
                for ( uint32_t model = 0; model < DeferredTileLists::kMaxModelLists; ++model )
                {
                    const CompositeProgram& folded = m_ModelComposites[model];
                    if ( ( m_ListedModelMask & ( 1u << model ) ) == 0u || !folded.Pipeline || !folded.Material )
                        continue;
                    DeclareCompositeBlock( pass, folded, inputs, tileClass, tiles );
                    m_DeclaredCompositeModels[m_DeclaredCompositeModelCount++] = { &folded, model };
                }
            }
            if ( tileClass != DeferredTileClass::Fullscreen )
                pass.Read( tiles, RDG::Access::IndirectArgs );
        }

        // One composite program's block of "Deferred: Composite" (DeclareCompositeBindings), in declaration order.
        void DeclareCompositeBlock( RDG::PassBuilder& pass, const CompositeProgram& program,
                                    const DeferredCompositeInputs& inputs, const DeferredTileClass tileClass,
                                    const RDG::BufferRef tiles ) const
        {
            constexpr RDG::Access           kRead  = RDG::Access::SampledGraphics;
            constexpr RDG::SubresourceRange kWhole = RDG::SubresourceRange::All();
            const SlottedLayout&            slotted = program.Layout.GetSlotted( program.Shader );
            const auto&                     layout  = slotted.Layout;
            pass.Prepares( *program.Material->GetMaterialExecutor() );
            auto block = pass.Bindings( layout, program.Material->GetMaterialExecutor()->GetRouteFill() );
            DeclareGBufferReads( block, inputs, true );
            block.Texture( DeferredLightingCompositeShaderParameters::GBufferEmissiveTexture,
                           inputs.GBufferEmissive, kRead, kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::SsaoTexture, inputs.SSAO, kRead, kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::SsrTexture, inputs.SSR, kRead, kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::GiDiffuseTexture, inputs.GIDiffuse, kRead,
                           kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::GiSpecularTexture, inputs.GISpecular, kRead,
                           kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::GiBackfaceTexture, inputs.GIBackface, kRead,
                           kWhole )
                 .Storage( DeferredLightingCompositeShaderParameters::SubsurfaceDiffuseTexture,
                           inputs.SubsurfaceDiffuse, RDG::Access::StorageWrite )
                 .Texture( DeferredLightingCompositeShaderParameters::DeferredDirectLightingTexture,
                           inputs.DirectLighting, kRead, kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::DeferredDirectSpecularTexture,
                           inputs.DirectSpecular, kRead, kWhole );
            if ( layout )
                BindSceneViewInputs( block, inputs.View, slotted.Slots );
            // The indirect-argument read of the buffer is the pass's, once (DeclareCompositeBindings); a storage
            // read and the indirect-argument read of one buffer in one pass are one use (RDGCompile.cpp: a buffer
            // has no layout), as SSR's trace list.
            if ( tileClass != DeferredTileClass::Fullscreen )
                block.Storage( DeferredTileShaderParameters::DeferredTilesUB, tiles, RDG::Access::StorageRead );
        }

        // EXEC of "Deferred: Direct Lighting" (or of one tile list's pass): the direct program
        // DeclareDirectBindings chose, into the direct target.
        [[nodiscard]] Common::BoolResultStr RecordDirect( const RDG::PassContext& context,
                                                          const DeferredTileClass tileClass,
                                                          const RDG::BufferRef    tiles )
        {
            const CompositeProgram* program = m_DeclaredPrograms[static_cast<std::size_t>( tileClass )];
            if ( program == nullptr )
                return Common::MakeError(
                     "Deferred: Direct Lighting: the deferred-lighting pipeline is not initialised" );
            const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            if ( tileClass != DeferredTileClass::Complex )
                return DrawClass( bindings, *program, tileClass, tiles );
            return DrawComplexLists(
                 bindings, context, *program,
                 std::span<const DeclaredModel>( m_DeclaredModels.data(), m_DeclaredModelCount ), tiles );
        }

        // EXEC of "Deferred: Composite": shades the G-buffer into the scene target, inside the render pass the
        // frame graph opens on it with LOAD (which preserves the forward-rendered sky/grid; the shader discards
        // non-geometry texels), from block 0 that DeclareCompositeBindings declared.
        [[nodiscard]] Common::BoolResultStr Record( const RDG::PassContext& context,
                                                    const DeferredTileClass tileClass, const RDG::BufferRef tiles )
        {
            const CompositeProgram* program = m_DeclaredComposites[static_cast<std::size_t>( tileClass )];
            if ( program == nullptr )
                return Common::MakeError(
                     "Deferred: Composite: the deferred-lighting pipeline is not initialised" );
            const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
            if ( tileClass != DeferredTileClass::Complex )
                return DrawClass( bindings, *program, tileClass, tiles );
            return DrawComplexLists(
                 bindings, context, *program,
                 std::span<const DeclaredModel>( m_DeclaredCompositeModels.data(), m_DeclaredCompositeModelCount ),
                 tiles );
        }

    private:
        // A model list a complex tiles' pass declared (DeclareDirectBindings / DeclareCompositeBindings): the
        // folded program and the model index whose draw record it reads; its block is its position + 1.
        struct DeclaredModel
        {
            const CompositeProgram* Program = nullptr;
            uint32_t                Model   = 0u;
        };
        // The complex tiles of one pass (direct or composite): the mixed list with @p mixed's dispatch from block
        // 0
        // (@p bindings), then each of @p models' own list with its folded program from block i + 1. The mixed
        // and the model lists together are the complex (union) list the classify wrote.
        [[nodiscard]] static Common::BoolResultStr DrawComplexLists( const RDG::PassBindings&       bindings,
                                                                     const RDG::PassContext&        context,
                                                                     const CompositeProgram&        mixed,
                                                                     std::span<const DeclaredModel> models,
                                                                     const RDG::BufferRef           tiles )
        {
            if ( const Common::BoolResultStr drawn = Renderer::DrawProceduralIndirect(
                      bindings, *mixed.Pipeline, mixed.Material->GetMaterialExecutor(), tiles,
                      DeferredTileLists::kMixedDrawOffset );
                 !drawn )
                return drawn;
            for ( std::size_t i = 0; i < models.size(); ++i )
            {
                const DeclaredModel&    declared = models[i];
                const RDG::PassBindings folded( context,
                                                context.GetBindingBlock( static_cast<uint32_t>( i ) + 1u ) );
                if ( const Common::BoolResultStr drawn = Renderer::DrawProceduralIndirect(
                          folded, *declared.Program->Pipeline, declared.Program->Material->GetMaterialExecutor(),
                          tiles, DeferredTileLists::ModelDrawOffset( declared.Model ) );
                     !drawn )
                    return drawn;
            }
            return BOOLSUCCESS;
        }
        // The arm of @p shadow, the direct program it draws with: the sun's arm, or MegaLights' local lights by
        // the sun's arm (Stochastic's sun follows its visibility source: rayquery the ray-traced mask, vsm+screen
        // the virtual map's mask, screen the cascades).
        [[nodiscard]] static std::size_t ActiveProgramOf( const DeferredShadowInput& shadow )
        {
            const bool sunMask = std::holds_alternative<DeferredScreenShadowMask>( shadow.Sun );
            if ( shadow.MegaLightsLocalLights )
                return sunMask ? kMegaLightsProgram : kMegaLightsCascadeProgram;
            if ( shadow.VirtualLocalLights )
                return kVirtualLocalProgram;
            if ( shadow.RayTracedLocalLights )
                return kRayTracedLocalProgram;
            return shadow.Sun.index();
        }
        // The arm a frame of @p shadow draws (FillMaterial's m_Active, TileClassifyReady's question): the asked
        // arm once it has landed; else the arm drawn before when it has landed and this frame holds what it
        // reads; else the asked arm (its draws are skipped until it lands - the reveal waits for it).
        [[nodiscard]] std::size_t DrawnArmOf( const DeferredShadowInput& shadow ) const
        {
            const std::size_t wanted = ActiveProgramOf( shadow );
            if ( ArmLanded( wanted ) )
                return wanted;
            if ( ArmLanded( m_Active ) && ArmDrawsWith( m_Active, shadow ) )
                return m_Active;
            return wanted;
        }
        // Whether a frame of @p shadow holds every input arm @p arm reads (kArmReads): the sun's mask or its
        // cascades as the arm reads one, MegaLights' lighting, the local lights' masks, the virtual map.
        [[nodiscard]] static bool ArmDrawsWith( const std::size_t arm, const DeferredShadowInput& shadow )
        {
            const ArmReads& reads   = kArmReads[arm];
            const bool      sunMask = std::holds_alternative<DeferredScreenShadowMask>( shadow.Sun );
            return reads.SunMask == sunMask && ( !reads.MegaLights || shadow.MegaLightsLocalLights ) &&
                   ( !reads.LocalMasks || shadow.RayTracedLocalLights || shadow.VirtualLocalLights ) &&
                   ( !reads.VirtualLocal || shadow.VirtualLocalLights );
        }

        // Common/DeferredTiles.glslh: the header's uints, the vertices per tile, the two draw records' bytes.
        static constexpr uint32_t    kTileHeaderWords   = DeferredTileLists::kHeaderWords;
        static constexpr uint32_t    kTileVertices      = DeferredTileLists::kVertices;
        static constexpr uint32_t    kTileSize          = DeferredTileLists::kTileSize;
        static constexpr uint64_t    kSimpleArgsOffset  = DeferredTileLists::kSimpleDrawOffset;
        static constexpr uint64_t    kComplexArgsOffset = DeferredTileLists::kComplexDrawOffset;
        static constexpr std::size_t kSimpleTiles       = 0; // m_TiledPrograms' second index, TileVariant's list
        static constexpr std::size_t kComplexTiles      = 1;
        static constexpr std::size_t kTiledClassCount   = 2;
        static constexpr std::array<std::string_view, kTiledClassCount> kTiledDebugNames = { "SimpleTiles",
                                                                                             "ComplexTiles" };
        static constexpr std::string_view kTilesDefine      = "DESERT_DEFERRED_TILES";
        static constexpr std::string_view kTileSimpleDefine = "DESERT_DEFERRED_TILE_SIMPLE";
        static constexpr std::string_view kTileModelDefine  = "DESERT_DEFERRED_TILE_MODEL";
        // The model of the SIMPLE list (DeferredTileClassify.shader's SHADING_MODEL_INDEX_DEFAULT_LIT).
        static constexpr std::string_view kTileSimpleModel = "DefaultLit";
        static_assert( DeferredTileLists::kMaxModelLists == Core::ShadingModels::kMaxShadingModels );
        [[nodiscard]] static uint32_t     TileGrid( const uint32_t pixels )
        {
            return ( pixels + kTileSize - 1u ) / kTileSize;
        }
        [[nodiscard]] static std::size_t TiledIndex( const DeferredTileClass tileClass )
        {
            return tileClass == DeferredTileClass::Simple ? kSimpleTiles : kComplexTiles;
        }

        // The DeferredLighting shader's layout, kept between frames (follows the shader object and its reload).
        // §1.4: a resource that did not arrive is logged with its reason, never quietly replaced — and a
        // resource that is absent BY DEFINITION is not a failure. The ambient IS the sky light, so the report
        // is keyed on where the sky light is (SkyLightState), not on the bare presence of two cubes:
        //  - NoSky: the scene has no sky, so there is no sky light (UE: no USkyLightComponent) and the black
        //    cubes are the defined answer — said once, at info;
        //  - Ready with a cube that did not resolve, or a missing BRDF LUT (a renderer-global built at
        //    startup and never legitimately absent): a real fault, an ERROR.
        //
        // Edge-triggered, and per RENDERER instance rather than per process: a fullscreen pass runs every
        // frame in every open viewport, so an unconditional log is 60 lines a second times the number of
        // views, and a `static` one would let the second viewport's failure hide behind the first's.
        enum class EnvironmentReport : uint8_t
        {
            Complete,
            NoSky,
            Broken,
        };

        [[nodiscard]] static EnvironmentReport ClassifyEnvironment( const DeferredEnvironmentInput& environment )
        {
            if ( !environment.BrdfLut )
                return EnvironmentReport::Broken;
            switch ( environment.Sky )
            {
                case SkyLightState::NoSky:
                    return EnvironmentReport::NoSky;
                case SkyLightState::Ready:
                    return environment.IsComplete() ? EnvironmentReport::Complete : EnvironmentReport::Broken;
            }
            return EnvironmentReport::Broken;
        }

        void ReportEnvironmentGap( const DeferredEnvironmentInput& environment )
        {
            const EnvironmentReport report = ClassifyEnvironment( environment );
            if ( report == m_EnvironmentReport )
                return;
            m_EnvironmentReport = report;

            switch ( report )
            {
                case EnvironmentReport::Complete:
                    LOG_INFO( "DeferredLighting: the sky light arrived (irradiance, prefiltered, BRDF LUT "
                              "present): the ambient is the sky's from this frame on." );
                    break;
                case EnvironmentReport::NoSky:
                    LOG_INFO( "DeferredLighting: this scene has no sky (no procedural sky, no HDR skybox), so it "
                              "has no sky light: the sky ambient is zero by definition and static geometry is lit "
                              "by its lights, GI and reflection captures only." );
                    break;
                case EnvironmentReport::Broken:
                    LOG_ERROR( "DeferredLighting: the sky light cannot shade the ambient — irradiance cube {}, "
                               "prefiltered cube {}, BRDF LUT {} (sky light {}). Every missing one is bound to "
                               "the engine's EMPTY environment (a black cube), so static opaque geometry gets no "
                               "sky ambient — a deterministic wrong answer rather than the previous scene's sky, "
                               "which is what it used to get (Г14).",
                               environment.Irradiance ? "present" : "MISSING",
                               environment.Prefiltered ? "present" : "MISSING",
                               environment.BrdfLut ? "present" : "MISSING",
                               environment.Sky == SkyLightState::Ready ? "ready" : "not ready" );
                    break;
            }
        }

        // One program per DeferredShadowInput::Sun arm (the index): the cascades, and the
        // DESERT_SUN_SHADOW_SCREEN_MASK permutation reading the screen shadow mask; then the MegaLights program
        // (the screen mask + DESERT_MEGALIGHTS) for Shadows Stochastic, and its cascades twin (DESERT_MEGALIGHTS
        // alone) for Stochastic whose visibility source is the screen (no sun mask is drawn then).
        struct CompositeProgram
        {
            std::shared_ptr<Shader>                   Shader;
            std::shared_ptr<GraphicsPipeline>         Pipeline;
            std::unique_ptr<MaterialDeferredLighting> Material;
            mutable ShaderBindingLayoutCache          Layout;
            /// The ticket of this permutation's shader compile in flight (QueueVariant), 0 when none is: a landing
            /// whose ticket is not this one is dropped (the slot was refused or queued again since).
            std::uint64_t Queued = 0;
        };
        static constexpr std::size_t kCascadeProgram       = 0; // DeferredCascadeShadow
        static constexpr std::size_t kScreenMaskSunProgram = 1; // DeferredScreenShadowMask
        static constexpr std::size_t kMegaLightsProgram    = 2; // DeferredShadowInput::MegaLightsLocalLights
        static constexpr std::size_t kRayTracedLocalProgram = 3; // DeferredShadowInput::RayTracedLocalLights
        static constexpr std::size_t kVirtualLocalProgram   = 4; // DeferredShadowInput::VirtualLocalLights
        static constexpr std::size_t kMegaLightsCascadeProgram = 5; // MegaLightsLocalLights under the sun's cascades
        // What each arm's program reads beyond the G-buffer, the light rows and the view: the ONE table its
        // permutation's defines (ProgramVariant), its bindings (DeclareDirectBlock) and the question whether a
        // frame can draw it (ArmDrawsWith) are read from.
        struct ArmReads
        {
            bool SunMask;      ///< the sun's screen mask (DESERT_SUN_SHADOW_SCREEN_MASK); else the sun's cascades
            bool MegaLights;   ///< MegaLights' lighting instead of the light rows (DESERT_MEGALIGHTS)
            bool LocalMasks;   ///< the local lights' screen masks
            bool VirtualLocal; ///< the virtual shadow map itself (DESERT_LOCAL_SHADOW_VSM)
        };
        // Every arm but the cascades' own and MegaLights under StochasticVisibility::Screen reads the sun's
        // screen mask; those two keep the sun's cascades (the screen source draws no sun mask).
        static constexpr std::array<ArmReads, 6> kArmReads = { {
             { .SunMask = false, .MegaLights = false, .LocalMasks = false, .VirtualLocal = false }, // cascades
             { .SunMask = true, .MegaLights = false, .LocalMasks = false, .VirtualLocal = false },  // RayTracedSun
             { .SunMask = true, .MegaLights = true, .LocalMasks = false, .VirtualLocal = false },   // MegaLights
             { .SunMask = true, .MegaLights = false, .LocalMasks = true, .VirtualLocal = false },   // RayTracedLocal
             { .SunMask = true, .MegaLights = false, .LocalMasks = true, .VirtualLocal = true },    // VirtualLocal
             { .SunMask = false, .MegaLights = true, .LocalMasks = false, .VirtualLocal = false } } }; // MLCascades
        // Where an arm's compiles stand. Unrequested until a frame's shadow input asks for it; Building while
        // its program or a permutation of it is in the driver; Ready once its program built (permutations the
        // driver refused are dropped, the arm draws without them); Refused when its program did not build.
        enum class ArmState : uint8_t
        {
            Unrequested,
            Building,
            Ready,
            Refused,
        };
        static constexpr std::array<std::string_view, 6> kProgramDebugNames = {
             "DeferredLighting Direct", "DeferredLighting Direct RayTracedSun",
             "DeferredLighting Direct MegaLights", "DeferredLighting Direct RayTracedLocal",
             "DeferredLighting Direct VirtualLocal", "DeferredLighting Direct MegaLightsCascades" };
        // The define of every direct program (DeferredLighting.shader): without it the text is the composite.
        static constexpr std::string_view kDirectDefine = "DESERT_DEFERRED_DIRECT";
        // The Shadows methods each program alone serves; empty = every method needs it (the cascades' program).
        // HardwareTraced and VirtualMaps read the screen mask; Stochastic draws its own MegaLights programs (the
        // sun's mask, or its cascades under StochasticVisibility::Screen).
        static constexpr std::array<Common::Scalability::ShadowMethod, 2> kScreenMaskSunMethods = {
             Common::Scalability::ShadowMethod::VirtualMaps, Common::Scalability::ShadowMethod::HardwareTraced };
        static constexpr std::array<Common::Scalability::ShadowMethod, 1> kMegaLightsMethods = {
             Common::Scalability::ShadowMethod::Stochastic };
        static constexpr std::array<Common::Scalability::ShadowMethod, 1> kRayTracedLocalMethods = {
             Common::Scalability::ShadowMethod::HardwareTraced };
        static constexpr std::array<Common::Scalability::ShadowMethod, 1> kVirtualLocalMethods = {
             Common::Scalability::ShadowMethod::VirtualMaps };
        static constexpr std::array<std::span<const Common::Scalability::ShadowMethod>, 6> kProgramShadowMethods =
             { std::span<const Common::Scalability::ShadowMethod>{}, kScreenMaskSunMethods, kMegaLightsMethods,
               kRayTracedLocalMethods, kVirtualLocalMethods, kMegaLightsMethods };
        // Program @p index made ready to draw: the permutation acquired from the shader service (the cascades'
        // program keeps the shader Initialize looked up), its pipeline over the scene target and its material.
        // On an error the program is left empty and the error is the reason it was refused.
        // Both programs read the G-buffer through the repeat and point states. @p clampSampler: the composite's
        // third state (the sky's cubes, the BRDF table, SSR); the direct program samples nothing through it and
        // does not declare it (DeferredLighting.shader), so binding it there would be a name it lacks.
        template <typename Block>
        static void DeclareGBufferReads( Block& block, const DeferredCompositeInputs& inputs,
                                         const bool clampSampler )
        {
            constexpr RDG::Access           kRead  = RDG::Access::SampledGraphics;
            constexpr RDG::SubresourceRange kWhole = RDG::SubresourceRange::All();
            if ( clampSampler )
                block.Sampler( DeferredLightingCompositeShaderParameters::LinearClampSampler,
                               RDG::SamplerDesc::LinearClamp() );
            block.Sampler( DeferredLightingCompositeShaderParameters::LinearRepeatSampler,
                           RDG::SamplerDesc::LinearRepeat() )
                 .Sampler( DeferredLightingCompositeShaderParameters::PointClampSampler,
                           RDG::SamplerDesc::PointClamp() )
                 .Texture( DeferredLightingCompositeShaderParameters::GBufferATexture, inputs.GBufferA, kRead,
                           kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::GBufferBTexture, inputs.GBufferB, kRead,
                           kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::GBufferShadingWordTexture,
                           inputs.GBufferShadingWord, kRead, kWhole )
                 .Texture( DeferredLightingCompositeShaderParameters::GBufferDepthTexture, inputs.GBufferDepth,
                           kRead, kWhole );
        }
        // A direct program: its permutation of the shader, drawn into the direct target (one RGBA16F colour, pre-exposed).
        Common::BoolResultStr BuildProgram( const std::size_t index )
        {
            CompositeProgram& program = m_Programs[index];
            program                   = CompositeProgram{};
            auto acquired = Runtime::AcquireShaderVariant(
                 "DeferredLighting", ProgramVariant( index ) );
            if ( !acquired )
                return Common::MakeError( std::string( acquired.GetError() ) );
            program.Shader = acquired.ExtractValue();
            const RenderTargetLayout direct{ .ColorFormats = { ViewTargetFormats::kDeferredDirectLighting },
                                             .DepthFormat  = std::nullopt,
                                             .Samples      = 1 };
            return BuildPipeline( program, direct, kProgramDebugNames[index] );
        }
        // The composite: the shader without defines (Initialize's), drawn into the scene target.
        Common::BoolResultStr BuildComposite()
        {
            m_Composite = CompositeProgram{ .Shader = std::move( m_Composite.Shader ) };
            return BuildPipeline( m_Composite, SceneTargetLayout(), "DeferredLighting Composite" );
        }
        Common::BoolResultStr BuildPipeline( CompositeProgram& program, const RenderTargetLayout& targetLayout,
                                             const std::string_view debugName )
        {
            const auto& target = m_TargetFramebuffer.lock();
            if ( !target )
            {
                program = CompositeProgram{};
                return Common::MakeError( "Deferred lighting target framebuffer missing" );
            }
            GraphicsPipelineSpecification spec;
            spec.TargetLayout      = targetLayout;
            spec.DepthTestEnabled  = false;
            spec.DepthWriteEnabled = false;
            spec.DebugName         = std::string( debugName );
            spec.Shader            = program.Shader;
            // Submitted, not built: the driver compile runs on the JobSystem; the frame it lands in reads the
            // driver's answer through Settle (SettleLanded). Nothing waits for it here.
            const auto pipeline = Graphic::GraphicsPipeline::CreateAsync( spec, PipelineRole::Engine );
            if ( !pipeline )
            {
                program = CompositeProgram{};
                return Common::MakeError( std::string( pipeline.GetError() ) );
            }
            program.Pipeline = pipeline.GetValue();
            program.Material = std::make_unique<MaterialDeferredLighting>( program.Shader );
            return BOOLSUCCESS;
        }
        [[nodiscard]] static Common::BoolResultStr DrawClass( const RDG::PassBindings& bindings,
                                                              const CompositeProgram&  program,
                                                              const DeferredTileClass  tileClass,
                                                              const RDG::BufferRef     tiles )
        {
            if ( tileClass == DeferredTileClass::Fullscreen )
                return Renderer::GetInstance().DrawFullscreen( bindings, *program.Pipeline,
                                                               program.Material->GetMaterialExecutor() );
            const uint64_t offset =
                 tileClass == DeferredTileClass::Simple ? kSimpleArgsOffset : kComplexArgsOffset;
            return Renderer::DrawProceduralIndirect( bindings, *program.Pipeline,
                                                     program.Material->GetMaterialExecutor(), tiles, offset );
        }
        [[nodiscard]] const CompositeProgram& DirectProgramOf( const std::size_t      program,
                                                               const DeferredTileClass tileClass ) const
        {
            if ( tileClass == DeferredTileClass::Fullscreen )
                return m_Programs[program];
            return m_TiledPrograms[program][TiledIndex( tileClass )];
        }
        [[nodiscard]] const CompositeProgram& CompositeProgramOf( const DeferredTileClass tileClass ) const
        {
            if ( tileClass == DeferredTileClass::Fullscreen )
                return m_Composite;
            return m_TiledComposite[TiledIndex( tileClass )];
        }
        // A pipeline of @p program still in the driver.
        [[nodiscard]] static bool Compiling( const CompositeProgram& program )
        {
            return program.Pipeline && program.Pipeline->GetReadiness() == PipelineReadiness::Compiling;
        }
        // A pipeline of @p program the driver built.
        [[nodiscard]] static bool Built( const CompositeProgram& program )
        {
            return program.Pipeline && program.Pipeline->GetReadiness() == PipelineReadiness::Ready;
        }
        // Arm @p arm's program or a permutation of it still in the driver.
        [[nodiscard]] bool ArmCompiling( const std::size_t arm ) const
        {
            if ( Compiling( m_Programs[arm] ) )
                return true;
            for ( const CompositeProgram& tiled : m_TiledPrograms[arm] )
                if ( Compiling( tiled ) )
                    return true;
            for ( const CompositeProgram& model : m_ModelPrograms[arm] )
                if ( Compiling( model ) )
                    return true;
            return false;
        }
        // Arm @p arm may draw: Ready, or Building with everything out of the driver and its program built (what
        // the next SettleLanded makes Ready - monotonic within a frame, so DrawnArmOf answers the same twice).
        [[nodiscard]] bool ArmLanded( const std::size_t arm ) const
        {
            if ( m_Arms[arm] == ArmState::Ready )
                return true;
            return m_Arms[arm] == ArmState::Building && Built( m_Programs[arm] ) && !ArmCompiling( arm );
        }
        // A driver refusal: @p program left empty, the refusal said with what it costs the view.
        static void SettleSaying( CompositeProgram& program, const std::string_view consequence )
        {
            if ( const Common::BoolResultStr built = Settle( program ); !built )
                LOG_ERROR( "Deferred lighting: {} ({})", built.GetError(), consequence );
        }
        // A pipeline the driver refused leaves @p program empty, and the refusal is its reason; one built or still
        // compiling is left as it is.
        static Common::BoolResultStr Settle( CompositeProgram& program )
        {
            if ( !program.Pipeline || program.Pipeline->GetReadiness() != PipelineReadiness::Failed )
                return BOOLSUCCESS;
            const std::string name = program.Pipeline->GetSpecification().DebugName;
            program                = CompositeProgram{};
            return Common::MakeError(
                 std::format( "the driver refused pipeline '{}' (its VkResult is logged above)", name ) );
        }
        // Arm @p arm asked for: its program and its tiled / per-model permutations submitted (CreateAsync). A
        // refusal at submit refuses the arm now (@p say: said here; false where SceneRenderer reads Refusals()
        // right after and says it).
        void RequestArm( const std::size_t arm, const bool say )
        {
            m_Arms[arm] = ArmState::Building;
            if ( const Common::BoolResultStr built = BuildProgram( arm ); !built )
            {
                RefuseArm( arm, built.GetError(), say );
                return;
            }
            SubmitArmVariants( arm );
        }
        // Arm @p arm cannot draw on this device: it and its permutations dropped (none is in the driver), its
        // Shadows methods refused by name.
        void RefuseArm( const std::size_t arm, const std::string_view reason, const bool say )
        {
            m_Arms[arm]     = ArmState::Refused;
            m_Programs[arm] = CompositeProgram{};
            for ( CompositeProgram& tiled : m_TiledPrograms[arm] )
                tiled = CompositeProgram{};
            for ( CompositeProgram& model : m_ModelPrograms[arm] )
                model = CompositeProgram{};
            RefuseProgram( arm, reason );
            if ( say )
                LOG_ERROR( "Deferred lighting: '{}' refused on this device: {} ({})", kProgramDebugNames[arm], reason,
                           kProgramShadowMethods[arm].empty()
                                ? "a view on the sun's cascades draws no direct lighting"
                                : "its Shadows methods are refused; the view draws the arm it drew before where "
                                  "this frame holds that arm's inputs, else no direct lighting" );
        }
        // The compiles that landed since the last frame, settled once per readiness event (Pipeline.hpp's
        // PipelineReadinessGeneration, read BEFORE the pipelines are asked: one landing meanwhile is settled by
        // the next frame): a Building arm whose compiles are all out becomes Ready or Refused, a driver
        // refusal of any permutation is said and dropped, and the per-model list mask follows.
        void SettleLanded()
        {
            LandVariants();
            const uint64_t generation = PipelineReadinessGeneration();
            if ( generation == m_SettledGeneration )
                return;
            m_SettledGeneration = generation;
            for ( std::size_t arm = 0; arm < m_Programs.size(); ++arm )
            {
                if ( m_Arms[arm] == ArmState::Building && !ArmCompiling( arm ) )
                {
                    if ( const Common::BoolResultStr built = Settle( m_Programs[arm] ); !built )
                    {
                        RefuseArm( arm, built.GetError(), true );
                        continue;
                    }
                    m_Arms[arm] = ArmState::Ready;
                }
                if ( m_Arms[arm] != ArmState::Ready )
                    continue;
                // Ready: its permutations out of the driver now (at landing, or resubmitted by a retry).
                for ( CompositeProgram& tiled : m_TiledPrograms[arm] )
                    SettleSaying( tiled, "the view draws this arm fullscreen" );
                for ( CompositeProgram& model : m_ModelPrograms[arm] )
                    SettleSaying( model, "this model's tiles draw mixed" );
            }
            SettleSaying( m_Composite, "the view's deferred composite is not drawn" );
            for ( CompositeProgram& tiled : m_TiledComposite )
                SettleSaying( tiled, "the view draws fullscreen" );
            for ( CompositeProgram& model : m_ModelComposites )
                SettleSaying( model, "this model's tiles draw mixed" );
            m_ModelListMask = ModelListMask();
        }
        // FPS-DIRECT-TILES: a model has its own list when its folded composite is built and its folded
        // permutation is built for every Ready arm (any of them may be the drawn one); else its single-model
        // tiles stay mixed (the dispatch: the same picture).
        [[nodiscard]] uint32_t ModelListMask() const
        {
            uint32_t mask = 0u;
            for ( const uint32_t model : TileModels() )
            {
                bool every = Built( m_ModelComposites[model] );
                for ( std::size_t arm = 0; arm < m_Programs.size(); ++arm )
                    if ( m_Arms[arm] == ArmState::Ready && !Built( m_ModelPrograms[arm][model] ) )
                        every = false;
                if ( every )
                    mask |= 1u << model;
            }
            return mask;
        }
        // The tiled and per-model permutations of arm @p arm neither submitted nor queued, queued (QueueVariant).
        // One refused at its landing is said there with its reason, one the driver refuses by SettleLanded; the
        // view then draws the whole screen (TileClassifyReady is false for the arm) or the model's tiles mixed,
        // the same picture.
        void SubmitArmVariants( const std::size_t arm )
        {
            const RenderTargetLayout direct{ .ColorFormats = { ViewTargetFormats::kDeferredDirectLighting },
                                             .DepthFormat  = std::nullopt,
                                             .Samples      = 1 };
            for ( std::size_t tiled = 0; tiled < kTiledClassCount; ++tiled )
            {
                CompositeProgram& program = m_TiledPrograms[arm][tiled];
                if ( program.Pipeline || program.Queued != 0 )
                    continue;
                QueueVariant( program, TileVariant( ProgramVariant( arm ), tiled ), direct,
                              std::format( "{} {}", kProgramDebugNames[arm], kTiledDebugNames[tiled] ),
                              "the view draws this arm fullscreen" );
            }
            // FPS-DIRECT-TILES: the folded permutation of every model.
            for ( const uint32_t model : TileModels() )
            {
                CompositeProgram& program = m_ModelPrograms[arm][model];
                if ( program.Pipeline || program.Queued != 0 )
                    continue;
                QueueVariant( program, ModelVariant( ProgramVariant( arm ), model ), direct,
                              std::format( "{} Model{}Tiles", kProgramDebugNames[arm], model ),
                              "this model's tiles draw mixed" );
            }
            LaunchVariants();
        }
        // The composite's tiled permutations and (FPS-DIRECT-TILES2: the composite draws the same lists, so a
        // model's list needs its folded composite as well) its per-model ones, each neither submitted nor queued.
        void SubmitCompositeVariants()
        {
            for ( std::size_t tiled = 0; tiled < kTiledClassCount; ++tiled )
            {
                CompositeProgram& composite = m_TiledComposite[tiled];
                if ( composite.Pipeline || composite.Queued != 0 )
                    continue;
                QueueVariant( composite, TileVariant( Core::ShaderVariant{}, tiled ), SceneTargetLayout(),
                              std::format( "DeferredLighting Composite {}", kTiledDebugNames[tiled] ),
                              "the view draws fullscreen" );
            }
            for ( const uint32_t model : TileModels() )
            {
                CompositeProgram& composite = m_ModelComposites[model];
                if ( composite.Pipeline || composite.Queued != 0 )
                    continue;
                QueueVariant( composite, ModelVariant( Core::ShaderVariant{}, model ), SceneTargetLayout(),
                              std::format( "DeferredLighting Composite Model{}Tiles", model ),
                              "this model's tiles draw mixed" );
            }
            LaunchVariants();
        }
        // A PERMUTATION'S SHADER IS COMPILED OFF THIS THREAD (LOADING-SCREEN D7: the composite's permutations were
        // acquired one by one here, ~14 ms each cold, the renderer-build stage's longest slice). QueueVariant
        // empties @p program, gives it a ticket and adds it to the next wave; LaunchVariants sends the wave to the
        // JobSystem (ShaderService::AcquireVariant: any thread); the next frame's settle lands it (LandVariants):
        // the pipeline of each answer is submitted (BuildPipeline, CreateAsync) and a refusal is said with
        // @p consequence. Until then the slot is empty and the view draws as for one not built: fullscreen, or the
        // model's tiles mixed - the same picture.
        void QueueVariant( CompositeProgram& program, Core::ShaderVariant variant,
                           const RenderTargetLayout& targetLayout, std::string name,
                           const std::string_view consequence )
        {
            program        = CompositeProgram{};
            program.Queued = ++m_VariantTicket;
            m_QueuedVariants.push_back( VariantRequest{ .Slot        = &program,
                                                        .Ticket      = program.Queued,
                                                        .Variant     = std::move( variant ),
                                                        .Layout      = targetLayout,
                                                        .Name        = std::move( name ),
                                                        .Consequence = consequence } );
        }
        void LaunchVariants()
        {
            if ( m_QueuedVariants.empty() )
                return;
            std::vector<Core::ShaderVariant> variants;
            variants.reserve( m_QueuedVariants.size() );
            for ( const VariantRequest& request : m_QueuedVariants )
                variants.push_back( request.Variant );
            VariantWave wave;
            wave.Requests = std::move( m_QueuedVariants );
            m_QueuedVariants.clear();
            wave.Shaders = ::Common::JobSystem::Get().Async(
                 [variants = std::move( variants )]() noexcept -> std::vector<VariantAnswer>
                 {
                     std::vector<VariantAnswer> shaders;
                     shaders.reserve( variants.size() );
                     for ( const Core::ShaderVariant& variant : variants )
                         shaders.push_back( Runtime::AcquireShaderVariant( "DeferredLighting", variant ) );
                     return shaders;
                 } );
            m_VariantWaves.push_back( std::move( wave ) );
        }
        void LandVariants()
        {
            for ( auto wave = m_VariantWaves.begin(); wave != m_VariantWaves.end(); )
            {
                if ( wave->Shaders.wait_for( std::chrono::seconds( 0 ) ) != std::future_status::ready )
                {
                    ++wave;
                    continue;
                }
                std::vector<VariantAnswer> shaders = wave->Shaders.get();
                for ( std::size_t i = 0; i < wave->Requests.size(); ++i )
                {
                    const VariantRequest& request = wave->Requests[i];
                    CompositeProgram&     program = *request.Slot;
                    if ( program.Queued != request.Ticket )
                        continue;
                    program.Queued                    = 0;
                    const Common::BoolResultStr built = [&]() -> Common::BoolResultStr
                    {
                        if ( !shaders[i] )
                            return Common::MakeError( shaders[i].GetError() );
                        program.Shader = shaders[i].ExtractValue();
                        return BuildPipeline( program, request.Layout, request.Name );
                    }();
                    if ( !built )
                        LOG_ERROR( "Deferred lighting: {}: {} ({})", request.Name, built.GetError(),
                                   request.Consequence );
                }
                wave = m_VariantWaves.erase( wave );
            }
        }
        void RefuseProgram( const std::size_t index, const std::string_view reason )
        {
            for ( const Common::Scalability::ShadowMethod method : kProgramShadowMethods[index] )
                AddRefusal( m_Refusals.Shadows, method, kProgramDebugNames[index], reason );
        }
        // The permutation compiles (QueueVariant): the queued ones not yet launched, and the waves in flight.
        using VariantAnswer = Common::ResultStr<std::shared_ptr<Shader>>;
        struct VariantRequest
        {
            CompositeProgram*   Slot   = nullptr; // a member slot of this renderer (it is never moved)
            std::uint64_t       Ticket = 0;
            Core::ShaderVariant Variant;
            RenderTargetLayout  Layout;
            std::string         Name;
            std::string_view    Consequence; // a literal: what the view draws while this one is refused
        };
        struct VariantWave
        {
            std::vector<VariantRequest>             Requests;
            std::future<std::vector<VariantAnswer>> Shaders; // Shaders[i] answers Requests[i]
        };
        std::vector<VariantRequest>     m_QueuedVariants;
        std::vector<VariantWave>        m_VariantWaves;
        std::uint64_t                   m_VariantTicket = 0;
        std::array<CompositeProgram, 6> m_Programs; // "Deferred: Direct Lighting", one per shadow arm
        CompositeProgram                m_Composite; // "Deferred: Composite": the shader without defines
        ProgramRefusals                 m_Refusals;
        std::size_t                     m_Active = kCascadeProgram; // FillMaterial's arm, this frame
        mutable std::size_t             m_TiledArm = kCascadeProgram; // the arm TileClassifyReady named, this frame
        std::array<ArmState, 6>         m_Arms{};                  // where each arm's compiles stand
        // The readiness event SettleLanded last settled (kNeverSettled: settle at the first frame).
        static constexpr uint64_t       kNeverSettled       = ~uint64_t{ 0 };
        uint64_t                        m_SettledGeneration = kNeverSettled;
        // Their tiled permutations (TileVariant): [arm][kSimpleTiles / kComplexTiles], and the composite's [list].
        std::array<std::array<CompositeProgram, kTiledClassCount>, 6> m_TiledPrograms;
        std::array<CompositeProgram, kTiledClassCount>                m_TiledComposite;
        // The programs the declares chose this frame, by DeferredTileClass (null: none could draw); the execs
        // draw them.
        mutable std::array<const CompositeProgram*, 3> m_DeclaredPrograms{}; // the direct passes'
        mutable std::array<const CompositeProgram*, 3> m_DeclaredComposites{};
        // FPS-DIRECT-TILES: the per-model permutations (ModelVariant), [arm][model index]; the models whose list
        // the classify fills (bit m: model m's permutation built for every arm that built); and the ones the
        // complex tiles' direct pass declared this frame, in block order (block i + 1).
        std::array<std::array<CompositeProgram, DeferredTileLists::kMaxModelLists>, 6> m_ModelPrograms;
        uint32_t                                                                       m_ModelListMask = 0u;
        // The mask this frame's tile lists were written with (CreateTileLists), which its declares draw by.
        mutable uint32_t                                                               m_ListedModelMask = 0u;
        mutable std::array<DeclaredModel, DeferredTileLists::kMaxModelLists> m_DeclaredModels{};
        mutable uint32_t                                                     m_DeclaredModelCount = 0u;
        // FPS-DIRECT-TILES2: the composite's per-model permutations (ModelVariant of the shader without defines),
        // [model index], and the ones the complex tiles' composite declared this frame, in block order.
        std::array<CompositeProgram, DeferredTileLists::kMaxModelLists>      m_ModelComposites;
        mutable std::array<DeclaredModel, DeferredTileLists::kMaxModelLists> m_DeclaredCompositeModels{};
        mutable uint32_t                                                     m_DeclaredCompositeModelCount = 0u;

        // "Deferred: Tile Classify": the tile lists the tiled permutations draw.
        mutable ShaderBindingLayoutCache m_ClassifyLayout;
        std::shared_ptr<Shader>          m_ClassifyShader;
        std::shared_ptr<ComputePipeline> m_ClassifyPipeline;

        // "LightGrid": the froxel light lists the composite reads.
        mutable ShaderBindingLayoutCache m_GridLayout;
        std::shared_ptr<Shader>          m_GridShader;
        std::shared_ptr<ComputePipeline> m_GridPipeline;

        // "Debug: LightGridWorld" (DeferredDebugMode::LightGridWorld): one pipeline per post-input format.
        mutable ShaderBindingLayoutCache                                      m_WorldViewLayout;
        std::shared_ptr<Shader>                                               m_WorldViewShader;
        std::map<std::pair<int, uint32_t>, std::shared_ptr<GraphicsPipeline>> m_WorldViewPipelines;
        std::shared_ptr<GraphicsPipeline>                                     m_WorldView;

        // Starts true so the first INCOMPLETE frame is the edge that logs; a renderer that never loses
        // its environment says nothing at all.
        // What was last said about the environment; Complete at birth, so a view whose sky light is there on
        // its first frame says nothing.
        EnvironmentReport m_EnvironmentReport = EnvironmentReport::Complete;
    };
} // namespace Desert::Graphic::System
