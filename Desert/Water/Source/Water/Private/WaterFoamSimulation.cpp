#include <Water/Public/WaterRenderer.hpp>
#include <Water/Private/WaterLayout.hpp>
#include <Water/Public/WaterEntrySplash.hpp> // kCrownEntrySpeedCmS: FoamCrown.x and the crown rule read one value

// THE FOAM OF ONE VIEW (Water/WaterFoamField.glslh, Programs/Water/WaterFoamUpdate.shader): a clipmap that remembers
// where the waves broke, where the beach is wet and what the currents carried.

#include <Engine/Graphic/PipelineCache.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Core/FrameManager.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Water/Public/WaterFlowSim.hpp> // WaterFlowFrame, WaterFlowReadback(Sink): package A's world side
#include <Common/Settings/Scalability.hpp>

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <span>
#include <string_view>
#include <utility>

namespace
{
    struct WaterFoamShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterTiles );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFoamBodies );
        DESERT_SHADER_PARAMETER( Texture, WaterShoreTexture );
        DESERT_SHADER_PARAMETER( Texture, WaterRiverTexture );
        DESERT_SHADER_PARAMETER( Texture, WaterWavesTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearRepeatSampler );
        DESERT_SHADER_PARAMETER( Texture, FoamHistoryTexture );
        DESERT_SHADER_PARAMETER( UniformBuffer, WaterFoamUB );
        DESERT_SHADER_PARAMETER( Texture, WaterInteractionTexture ); // this frame's field (its Energy source)
        // The flow's atlas and window (Water/WaterFlowField.glslh): where the solve churns, the foam is born.
        DESERT_SHADER_PARAMETER( Texture, WaterFlowTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFlowWindowBuffer );
        static constexpr std::array kAll{
             ::Desert::Graphic::RDG::Erase( WaterTiles ),         ::Desert::Graphic::RDG::Erase( WaterShoreTexture ),
             ::Desert::Graphic::RDG::Erase( WaterRiverTexture ),  ::Desert::Graphic::RDG::Erase( WaterWavesTexture ),
             ::Desert::Graphic::RDG::Erase( LinearRepeatSampler ), ::Desert::Graphic::RDG::Erase( FoamHistoryTexture ),
             ::Desert::Graphic::RDG::Erase( WaterFoamUB ),         ::Desert::Graphic::RDG::Erase( WaterFoamBodies ),
             ::Desert::Graphic::RDG::Erase( WaterInteractionTexture ), ::Desert::Graphic::RDG::Erase( WaterFlowTexture ),
             ::Desert::Graphic::RDG::Erase( WaterFlowWindowBuffer ) };
    };
    // Programs/Water/WaterInteractionUpdate.shader. WaterFoamBodies is the foam's list; an impact's
    // PositionRadius.w indexes WaterIceRowsBuffer (the frame body index), never WaterFoamBodies. WaterTiles is the
    // foam's wave block: its WaterFoamOrigin / WaterFoamShape place this frame's windows.
    struct WaterInteractionShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterTiles );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFoamBodies );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFoamImpacts );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterIceRowsBuffer );
        DESERT_SHADER_PARAMETER( Texture, WaterShoreTexture ); // the shore's extra ice (Water/WaterDepthField.glslh)
        DESERT_SHADER_PARAMETER( Texture, WaterInteractionHistory );
        DESERT_SHADER_PARAMETER( UniformBuffer, WaterInteractionUB );
        static constexpr std::array kAll{
             ::Desert::Graphic::RDG::Erase( WaterTiles ),         ::Desert::Graphic::RDG::Erase( WaterShoreTexture ),
             ::Desert::Graphic::RDG::Erase( WaterFoamBodies ),    ::Desert::Graphic::RDG::Erase( WaterFoamImpacts ),
             ::Desert::Graphic::RDG::Erase( WaterIceRowsBuffer ), ::Desert::Graphic::RDG::Erase( WaterInteractionHistory ),
             ::Desert::Graphic::RDG::Erase( WaterInteractionUB ) };
    };
    // THE FLOW SOLVE's passes (Programs/Water/WaterFlow*.shader, Water/WaterFlowContract.glslh): binding 0 the
    // window block of every pass; the bed (Water/WaterDepthField.glslh) at 24 WaterTiles + 25 WaterShoreTexture.
    struct WaterFlowShaderParameters
    {
        DESERT_SHADER_PARAMETER( UniformBuffer, WaterFlowWindowUB );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFlowParticles );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFlowAlive );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFlowSources );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFlowGrid );
        DESERT_SHADER_PARAMETER( StorageTexture, WaterFlowAtlasTarget );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFlowObstacles );
        DESERT_SHADER_PARAMETER( Texture, WaterFlowTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterFlowReadbackBuffer );
        DESERT_SHADER_PARAMETER( StorageBuffer, WaterTiles );
        DESERT_SHADER_PARAMETER( Texture, WaterShoreTexture );
        // Resolve's rest state: the rivers' bake (Water/WaterRiverBake.glslh), at binding 9.
        DESERT_SHADER_PARAMETER( Texture, WaterRiverTexture );
        static constexpr std::array kInject{
             ::Desert::Graphic::RDG::Erase( WaterFlowWindowUB ),
             ::Desert::Graphic::RDG::Erase( WaterFlowParticles ),
             ::Desert::Graphic::RDG::Erase( WaterFlowAlive ),
             ::Desert::Graphic::RDG::Erase( WaterFlowSources ),
             ::Desert::Graphic::RDG::Erase( WaterTiles ),
             ::Desert::Graphic::RDG::Erase( WaterShoreTexture ) };
        static constexpr std::array kSplat{ ::Desert::Graphic::RDG::Erase( WaterFlowWindowUB ),
                                            ::Desert::Graphic::RDG::Erase( WaterFlowParticles ),
                                            ::Desert::Graphic::RDG::Erase( WaterFlowGrid ) };
        static constexpr std::array kResolve{ ::Desert::Graphic::RDG::Erase( WaterFlowWindowUB ),
                                              ::Desert::Graphic::RDG::Erase( WaterFlowGrid ),
                                              ::Desert::Graphic::RDG::Erase( WaterFlowAtlasTarget ),
                                              ::Desert::Graphic::RDG::Erase( WaterFlowObstacles ),
                                              ::Desert::Graphic::RDG::Erase( WaterTiles ),
                                              ::Desert::Graphic::RDG::Erase( WaterShoreTexture ),
                                              ::Desert::Graphic::RDG::Erase( WaterRiverTexture ) };
        static constexpr std::array kAdvect{
             ::Desert::Graphic::RDG::Erase( WaterFlowWindowUB ), ::Desert::Graphic::RDG::Erase( WaterFlowParticles ),
             ::Desert::Graphic::RDG::Erase( WaterFlowAlive ),    ::Desert::Graphic::RDG::Erase( WaterFlowObstacles ),
             ::Desert::Graphic::RDG::Erase( WaterFlowTexture ),  ::Desert::Graphic::RDG::Erase( WaterTiles ),
             ::Desert::Graphic::RDG::Erase( WaterShoreTexture ) };
        static constexpr std::array kReadback{ ::Desert::Graphic::RDG::Erase( WaterFlowTexture ),
                                               ::Desert::Graphic::RDG::Erase( WaterFlowReadbackBuffer ) };
    };
} // namespace

namespace Desert::Graphic::System
{
    namespace
    {
        constexpr Core::Formats::ImageFormat kFoamFormat = Core::Formats::ImageFormat::RGBA8F;
        // A history older than this is another sea.
        constexpr float kFoamHistoryMaxAgeSeconds = 2.0f;
        // The wind drags the surface at 3 % of its speed (the classic Ekman surface drift).
        constexpr float kSurfaceDriftOfWind = 0.03f;
        constexpr Core::Formats::ImageFormat kInteractionFormat = Core::Formats::ImageFormat::RG16F;
        constexpr float                      kGravityCmS2       = 981.0f;

        // The fullscreen raster both updates draw with (one colour target, no depth, no blend).
        GraphicsPipelineSpecification FullscreenUpdateSpec( const char* name, decltype( GraphicsPipelineSpecification::Shader ) shader,
                                                            const Core::Formats::ImageFormat format )
        {
            GraphicsPipelineSpecification spec;
            spec.DebugName         = name;
            spec.Shader            = std::move( shader );
            spec.TargetLayout      = RenderTargetLayout{ { format }, {}, 1 };
            spec.DepthTestEnabled  = false;
            spec.DepthWriteEnabled = false;
            spec.CullMode          = CullMode::None;
            spec.Topology          = PrimitiveTopology::Triangles;
            spec.BlendEnable       = false;
            return spec;
        }

        // m_FlowPasses' order: the shader names below and the parameter lists of EnsureFlowPipelines.
        enum FlowPassIndex : size_t
        {
            kFlowInject,
            kFlowSplat,
            kFlowResolve,
            kFlowAdvect,
            kFlowReadback,
            kFlowPassCount
        };
        constexpr std::array<const char*, kFlowPassCount> kFlowShaderNames{
             "WaterFlowInject", "WaterFlowSplat", "WaterFlowResolve", "WaterFlowAdvect", "WaterFlowReadback" };
        // LocalSize(8, 8, 1) (texel passes); the particle passes' group is Water::kFlowSourceLanes (WATER_FLOW_GROUP).
        constexpr uint32_t kFlowTile = 8;

        // One compute pass of the flow: @p fill declares its bindings on the pass's block, @p groups its dispatch.
        template <typename Fill>
        void AddFlowCompute( RDG::Builder& graph, const char* name, const std::shared_ptr<ComputePipeline>& pipeline,
                             ShaderBindingLayoutCache& layout, const glm::uvec3 groups, Fill&& fill )
        {
            graph.AddPass(
                 name, RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     RDG::BindingBlockBuilder block =
                          pass.Bindings( layout.Get( pipeline->GetSpecification().Shader ),
                                         Renderer::GetPipelineRouteFill( *pipeline ) );
                     fill( block );
                 },
                 [pipeline, groups]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     return Renderer::GetInstance().DispatchCompute( bindings, *pipeline, groups.x, groups.y, groups.z );
                 } );
        }

        // A graph buffer holding @p rows, or one zero row when there are none (a storage buffer is never empty).
        template <typename Row>
        RDG::BufferRef UploadRows( RDG::Builder& graph, const std::span<const Row> rows, const std::string_view name )
        {
            static constexpr Row             kZero{};
            const std::span<const std::byte> bytes =
                 rows.empty() ? std::as_bytes( std::span<const Row>( &kZero, 1 ) ) : std::as_bytes( rows );
            const RDG::BufferRef buffer = graph.CreateBuffer( RDG::BufferDesc{ bytes.size_bytes() }, name );
            graph.QueueBufferUpload( buffer, bytes );
            return buffer;
        }
    } // namespace

    void WaterRenderer::RetireImage( std::shared_ptr<Image2D> image )
    {
        if ( image != nullptr )
            m_RetiredImages.Park( std::move( image ),
                                  ::Desert::Engine::FrameManager::GetInstance().GetAbsoluteFrameCount() );
    }

    bool WaterRenderer::EnsureFoam( const uint32_t side )
    {
        if ( m_FoamSide != side )
        {
            for ( std::shared_ptr<Image2D>& image : m_Foam )
            {
                const Core::Formats::Image2DSpecification spec = { .Tag    = "WaterFoam",
                                                                   .Width  = side * Water::kFoamLevels,
                                                                   .Height = side,
                                                                   .Format = kFoamFormat,
                                                                   .Usage  = Core::Formats::Image2DUsage::Attachment,
                                                                   .Properties =
                                                                        Core::Formats::Sample |
                                                                        Core::Formats::GraphDeclaredBindless };
                RetireImage( std::move( image ) );
                image = Image2D::Create( spec );
                if ( image == nullptr || !image->GetBindlessSlot().IsValid() )
                {
                    LOG_ERROR( "[Water] the {}x{} foam atlas was not created with a bindless slot: no foam",
                               side * Water::kFoamLevels, side );
                    image = nullptr;
                }
            }
            m_FoamSide        = side; // a refused size is said once, not retried every frame
            m_FoamWritten     = 0;
            m_FoamState.Valid = false;
            m_FoamRecorded.reset();
            m_InteractionHeld     = false; // another grid
            m_InteractionRecorded = false;
        }
        if ( !m_FoamTried )
        {
            m_FoamTried = true;
            if ( const auto shader = Runtime::ResourceRegistry::GetShaderService()->GetByName( "WaterFoamUpdate" ) )
            {
                const auto pipeline = m_SceneRenderer->GetPipelineCache().GetOrCreate(
                     FullscreenUpdateSpec( "WaterFoamUpdate", shader, kFoamFormat ) );
                const auto valid       = m_FoamLayout.Validate( shader, WaterFoamShaderParameters::kAll );
                if ( !pipeline )
                {
                    LOG_ERROR( "[Water] WaterFoamUpdate does not build: {}", pipeline.GetError() );
                }
                else if ( !valid )
                {
                    LOG_ERROR( "[Water] WaterFoamUpdate: {}", valid.GetError() );
                }
                else
                {
                    m_FoamPipeline = pipeline.GetValue();
                }
            }
            else
                LOG_ERROR( "[Water] the foam's shader 'WaterFoamUpdate' is missing: no foam" );
        }
        return m_Foam[0] != nullptr && m_Foam[1] != nullptr && m_FoamPipeline != nullptr;
    }

    bool WaterRenderer::EnsureInteraction()
    {
        if ( !m_InteractionTried )
        {
            m_InteractionTried = true; // a refusal is said once, not retried every frame
            if ( const auto shader =
                      Runtime::ResourceRegistry::GetShaderService()->GetByName( "WaterInteractionUpdate" ) )
            {
                const auto pipeline = m_SceneRenderer->GetPipelineCache().GetOrCreate(
                     FullscreenUpdateSpec( "WaterInteractionUpdate", shader, kInteractionFormat ) );
                const auto valid = m_InteractionLayout.Validate( shader, WaterInteractionShaderParameters::kAll );
                if ( !pipeline )
                {
                    LOG_ERROR( "[Water] WaterInteractionUpdate does not build: {}", pipeline.GetError() );
                }
                else if ( !valid )
                {
                    LOG_ERROR( "[Water] WaterInteractionUpdate: {}", valid.GetError() );
                }
                else
                {
                    m_InteractionPipeline = pipeline.GetValue();
                }
            }
            else
                LOG_ERROR( "[Water] the interaction shader WaterInteractionUpdate is missing: no rings or wakes" );
        }
        return m_InteractionPipeline != nullptr;
    }

    RDG::TextureRef WaterRenderer::AddInteractionPass( RDG::Builder& graph, const RDG::BufferRef tiles,
                                                       const RDG::BufferRef bodies, const RDG::TextureRef shore,
                                                       const WaterFrameImports& imports, const float timeSeconds )
    {
        const bool enabled = Common::Scalability::QualityState::Resolved().As<uint32_t>(
                                  Common::Scalability::Parameter::EffectsWaterInteraction ) != 0;
        if ( !enabled || !m_FoamFrame || !EnsureInteraction() )
            return imports.Black; // the scalability group drops the pass; the surface and the foam read black
        const Water::WaterFoamClipmapDesc desc{ .Size = m_FoamSide };
        const RDG::TextureDesc            target{ .Size   = { m_FoamSide * Water::kFoamLevels, m_FoamSide, 1 },
                                                  .Format = kInteractionFormat };
        RDG::ExternalTexture& written = m_Interaction[m_InteractionWritten ^ 1u];
        RDG::ExternalTexture& history = m_Interaction[m_InteractionWritten];
        const float           age     = timeSeconds - m_FoamTime;
        const bool held = m_InteractionHeld && m_FoamState.Valid && history.Physical != nullptr &&
                          history.Desc.Size == target.Size && age >= 0.0f && age <= kFoamHistoryMaxAgeSeconds;
        const RDG::TextureRef field = written.Physical != nullptr && written.Desc.Size == target.Size
                                           ? graph.RegisterExternal( written, "Water.Interaction" )
                                           : graph.CreateTexture( target, "Water.Interaction" );
        const RDG::TextureRef previous =
             held ? graph.RegisterExternal( history, "Water.InteractionHistory" ) : imports.Black;

        // The ring speed: deep-water gravity waves of the shortest ring the finest window resolves (four texels),
        // held under the step's stability limit (c * dt below half a texel).
        const float texel = desc.TexelCm( 0 );
        const float dt    = held ? age : 0.0f;
        float       speed = std::sqrt( kGravityCmS2 * 4.0f * texel / ( 2.0f * glm::pi<float>() ) );
        if ( dt > 0.0f )
            speed = std::min( speed, 0.5f * texel / dt );

        WaterInteractionUBData data;
        for ( uint32_t l = 0; l < Water::kFoamLevels; ++l )
            data.Previous[l] = glm::vec4( glm::vec2( m_FoamState.Origin[l] ), 0.0f, 0.0f );
        data.Time = glm::vec4( timeSeconds, dt, held ? 1.0f : 0.0f, static_cast<float>( m_FrameImpacts.size() ) );
        data.Wave = glm::vec4( speed, Water::kCrownEntrySpeedCmS, 0.0f, 0.0f );
        const RDG::BufferRef uniforms =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( data ) }, "Water.InteractionUB" );
        graph.QueueBufferUpload( uniforms, std::as_bytes( std::span<const WaterInteractionUBData>( &data, 1 ) ) );
        // A frame with no impact binds one zero row; Time.w says 0.
        static constexpr WaterFoamImpact kNoImpact{};
        const std::span<const std::byte> impactBytes =
             m_FrameImpacts.empty() ? std::as_bytes( std::span<const WaterFoamImpact>( &kNoImpact, 1 ) )
                                    : std::as_bytes( std::span( m_FrameImpacts ) );
        const RDG::BufferRef impacts =
             graph.CreateBuffer( RDG::BufferDesc{ impactBytes.size_bytes() }, "Water.InteractionImpacts" );
        graph.QueueBufferUpload( impacts, impactBytes );

        using P = WaterInteractionShaderParameters;
        graph.AddPass(
             "Water: Interaction", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.ColorTarget( 0, field, RDG::LoadOp::DontCare() );
                 pass.Bindings( m_InteractionLayout.Get( m_InteractionPipeline->GetSpecification().Shader ),
                                RDG::NoOtherRouteFill() )
                      .Storage( P::WaterTiles, tiles, RDG::Access::StorageRead )
                      .Storage( P::WaterFoamBodies, bodies, RDG::Access::StorageRead )
                      .Storage( P::WaterFoamImpacts, impacts, RDG::Access::StorageRead )
                      .Storage( P::WaterIceRowsBuffer, m_FrameIceRowsBuffer, RDG::Access::StorageRead )
                      .Texture( P::WaterShoreTexture, shore, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() )
                      .Texture( P::WaterInteractionHistory, previous, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() )
                      .Uniform( P::WaterInteractionUB, uniforms );
             },
             [pipeline = m_InteractionPipeline]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::GetInstance().DrawFullscreen( bindings, *pipeline, nullptr );
             } );
        graph.Extract( field, written, RDG::Access::SampledGraphics,
                       { RDG::Access::ColorTarget, RDG::Access::SampledGraphics } );
        m_InteractionRecorded = true;
        m_FrameInteraction    = field;
        return field;
    }

    const WaterRenderer::BodyMaterialValues& WaterRenderer::MaterialValuesOf( const Assets::AssetHandle& material,
                                                                             const MaterialStamp&       stamp )
    {
        if ( !( m_BodyMaterialStamp == stamp ) )
        {
            m_BodyMaterialStamp = stamp;
            m_BodyMaterials.clear();
        }
        const auto [known, fresh] = m_BodyMaterials.try_emplace( static_cast<uint64_t>( material ) );
        BodyMaterialValues& values = known->second;
        if ( !fresh )
            return values;
        constexpr std::array<std::string_view, 6> kFoam{ "FoamDecaySeconds",      "BubbleDecaySeconds",
                                                         "WetDrySeconds",         "WhitecapGain",
                                                         "FoamJacobianThreshold", "FoamJacobianSoftness" };
        std::array<glm::vec4, 6>                  foam{};
        if ( ReadMaterialValues( material, stamp, kFoam, foam ) )
        {
            values.Foam.FoamDecaySeconds   = std::max( foam[0].x, 0.1f );
            values.Foam.BubbleDecaySeconds = std::max( foam[1].x, 0.1f );
            values.Foam.WetDrySeconds      = std::max( foam[2].x, 0.1f );
            values.Foam.WhitecapGain       = std::max( foam[3].x, 0.0f );
            values.Foam.JacobianThreshold  = foam[4].x;
            values.Foam.JacobianSoftness   = std::max( foam[5].x, 0.01f );
        }
        else if ( ProgramFor( material, stamp ) != nullptr ) // no program is named by ProgramFor itself
            WarnOnce( material, WaterWarning::FoamMissing,
                      "its program declares no FoamDecaySeconds / BubbleDecaySeconds / WetDrySeconds / WhitecapGain "
                      "/ FoamJacobianThreshold / FoamJacobianSoftness: its foam runs on the simulation's values" );
        constexpr std::array<std::string_view, 3> kCaustics{ "CausticsOnsetDepth", "CausticsFadeDepth",
                                                             "CausticsStrength" };
        std::array<glm::vec4, 3>                  caustics{};
        if ( ReadMaterialValues( material, stamp, kCaustics, caustics ) )
            values.Caustics = glm::vec3( std::max( caustics[0].x, 1.0f ), std::max( caustics[1].x, 1.0f ),
                                         std::clamp( caustics[2].x, 0.0f, 1.0f ) );
        else if ( ProgramFor( material, stamp ) != nullptr )
            WarnOnce( material, WaterWarning::CausticsMissing,
                      "its program declares no CausticsOnsetDepth / CausticsFadeDepth / CausticsStrength: it casts "
                      "no caustics" );
        return values;
    }

    void WaterRenderer::PrepareFoam( const MaterialStamp& stamp, const glm::vec3& eye, const int32_t fftSet,
                                     const std::shared_ptr<const Water::WaterShoreField>& shore,
                                     std::array<glm::vec4, 3>& origin, glm::vec4& shape )
    {
        const auto side = Common::Scalability::QualityState::Resolved().As<uint32_t>(
             Common::Scalability::Parameter::EffectsWaterFoamSize );
        if ( !EnsureFoam( side ) ||
             std::ranges::none_of( m_FrameBodyLooks, []( const FrameBodyLook& look ) { return look.River >= -1; } ) )
            return;
        // The frame that recorded the pass is over: what it wrote is the history now.
        if ( m_FoamRecorded )
        {
            m_FoamWritten ^= 1u;
            m_FoamState.Origin = *m_FoamRecorded;
            m_FoamState.Valid  = true;
            m_FoamTime         = m_FoamRecordedTime;
            m_FoamRecorded.reset();
            m_FoamChanged.reset();
            // The field flips with the foam: written in the same frame, on the same windows.
            m_InteractionHeld = m_InteractionRecorded;
            if ( m_InteractionRecorded )
                m_InteractionWritten ^= 1u;
            m_InteractionRecorded = false;
        }
        if ( const uint64_t floor = shore != nullptr ? shore->Revision : 0; m_FoamShore != floor )
        {
            // Another floor: the foam and the wet sand go where the ground moved, and everywhere on another grid.
            if ( shore != nullptr && shore->BaseRevision != 0 && shore->BaseRevision == m_FoamShore )
            {
                if ( const Water::WaterShoreField::Rect& rect = shore->ChangedGround; !rect.Empty() )
                {
                    const glm::vec2 lo = shore->MinCm + ( glm::vec2( rect.X0, rect.Z0 ) - 1.0f ) * shore->TexelCm;
                    const glm::vec2 hi = shore->MinCm + ( glm::vec2( rect.X1, rect.Z1 ) + 1.0f ) * shore->TexelCm;
                    const glm::vec4 held = m_FoamChanged.value_or( glm::vec4( lo, hi ) );
                    m_FoamChanged        = glm::vec4( glm::min( glm::vec2( held.x, held.y ), lo ),
                                                      glm::max( glm::vec2( held.z, held.w ), hi ) );
                }
            }
            else
                m_FoamState.Valid = false;
            m_FoamShore = floor;
        }

        const Water::WaterFoamClipmapDesc desc{ .Size = side };
        const auto                        windows = Water::PlaceFoamWindows( desc, glm::vec2( eye.x, eye.z ) );
        for ( uint32_t l = 0; l < Water::kFoamLevels; ++l )
            origin[l] = glm::vec4( glm::vec2( windows[l] ), 1.0f / desc.TexelCm( l ), 0.0f );
        shape = glm::vec4( static_cast<float>( side ), 1.0f, 0.0f, 0.0f );

        FoamFrame frame;
        frame.Origin = windows;
        glm::vec2 drift( 0.0f );
        if ( m_FFTFrame != nullptr )
        {
            const float angle = glm::radians( m_FFTFrame->Wind.AngleDeg );
            drift = glm::vec2( std::cos( angle ), std::sin( angle ) ) * ( m_FFTFrame->Wind.Speed * kSurfaceDriftOfWind );
        }
        const float slope = shore != nullptr ? shore->BeachSlope : 0.0f;
        frame.Bodies.reserve( m_FrameBodies.size() );
        for ( size_t b = 0; b < m_FrameBodies.size(); ++b )
        {
            const Water::WaterQuadTreeBody& body   = m_FrameBodies[b];
            const FrameBodyLook&            look   = m_FrameBodyLooks[b];
            if ( look.River < -1 )
                continue; // a river with no bake has no banks: no water of it stands anywhere
            const Water::WaterFoamParams    params = MaterialValuesOf( look.Material, stamp ).Foam;
            const int32_t                   set    = look.River >= 0 ? -1 : static_cast<int32_t>( m_FrameBodyWaveLanes[b] ) - 1;
            frame.Bodies.push_back( WaterFoamBody{
                 .Footprint = glm::vec4( body.FootprintMin, body.FootprintMax ),
                 .Level     = glm::vec4( body.SurfaceY, static_cast<float>( set ), static_cast<float>( look.River + 1 ),
                                         look.River >= 0 ? 0.0f : slope ),
                 .Source    = glm::vec4( params.JacobianThreshold, params.JacobianSoftness, params.WhitecapGain,
                                         static_cast<float>( b ) ), // w = the frame body index (its WaterIceRows row)
                 .Decay = glm::vec4( params.FoamDecaySeconds, params.BubbleDecaySeconds, params.WetDrySeconds, 0.0f ),
                 .Drift = set >= 0 && set == fftSet ? glm::vec4( drift, 0.0f, 0.0f ) : glm::vec4( 0.0f ) } );
        }
        m_FoamFrame = std::move( frame );
    }

    ShoreFoamUniforms WaterRenderer::GetShoreFoamUniforms() const
    {
        // The ground reads what the last frame wrote, where it wrote it.
        ShoreFoamUniforms uniforms;
        const auto&       image = m_Foam[m_FoamWritten];
        if ( image == nullptr || !m_FoamState.Valid )
            return uniforms;
        const Water::WaterFoamClipmapDesc desc{ .Size = m_FoamSide };
        for ( uint32_t l = 0; l < Water::kFoamLevels; ++l )
            uniforms.Origin[l] = glm::vec4( glm::vec2( m_FoamState.Origin[l] ), 1.0f / desc.TexelCm( l ), 0.0f );
        uniforms.Shape = glm::vec4( static_cast<float>( m_FoamSide ), 1.0f,
                                    static_cast<float>( image->GetBindlessSlot().Index ), 0.0f );
        return uniforms;
    }

    RDG::TextureRef WaterRenderer::AddFoamPass( RDG::Builder& graph, const WaterFrameRefs& water,
                                                const WaterFrameImports& imports, const float timeSeconds )
    {
        // The frame bodies' ice rows (one zero row with none: a storage buffer is never empty) and the field the
        // surface reads, the graph's black until the interaction pass records; both before any early return.
        static constexpr WaterIceRow     kNoIce{};
        const std::span<const std::byte> iceBytes =
             m_FrameIceRows.empty() ? std::as_bytes( std::span<const WaterIceRow>( &kNoIce, 1 ) )
                                    : std::as_bytes( std::span( m_FrameIceRows ) );
        m_FrameIceRowsBuffer = graph.CreateBuffer( RDG::BufferDesc{ iceBytes.size_bytes() }, "Water.IceRows" );
        graph.QueueBufferUpload( m_FrameIceRowsBuffer, iceBytes );
        m_FrameInteraction = imports.Black;
        // The wave block (the foam's windows and the flow's bed); none without waves, which turns the flow off.
        const std::span<const std::byte> waves = GetFrameWavesBlock();
        RDG::BufferRef                   tiles;
        if ( !waves.empty() )
        {
            tiles = graph.CreateBuffer( RDG::BufferDesc{ waves.size_bytes() }, "Water.FoamWaves" );
            graph.QueueBufferUpload( tiles, waves );
        }
        // The flow before any early return: the surface binds its atlas and window whether the foam runs or not.
        AddFlowPasses( graph, tiles, water.Shore, water.River, imports.Black );
        if ( !m_FoamFrame || m_FoamPipeline == nullptr || waves.empty() || !imports.FoamTarget.IsValid() ||
             !imports.FoamHistory.IsValid() || !m_FrameFlowAtlas.IsValid() )
            return imports.Black;
        const FoamFrame& frame = *m_FoamFrame;
        const float      age   = timeSeconds - m_FoamTime;
        const bool       held  = m_FoamState.Valid && age >= 0.0f && age <= kFoamHistoryMaxAgeSeconds;

        WaterFoamUBData data;
        for ( uint32_t l = 0; l < Water::kFoamLevels; ++l )
            data.Previous[l] = glm::vec4( glm::vec2( m_FoamState.Origin[l] ), 0.0f, 0.0f );
        data.Time = glm::vec4( timeSeconds, held ? age : 0.0f, held ? 1.0f : 0.0f,
                               static_cast<float>( frame.Bodies.size() ) );
        if ( m_FoamChanged )
            data.Changed = *m_FoamChanged;
        data.Crown       = glm::vec4( Water::kCrownEntrySpeedCmS, 0.0f, 0.0f, 0.0f );

        const RDG::BufferRef uniforms = graph.CreateBuffer( RDG::BufferDesc{ sizeof( data ) }, "Water.FoamUB" );
        graph.QueueBufferUpload( uniforms, std::as_bytes( std::span<const WaterFoamUBData>( &data, 1 ) ) );
        const std::span<const std::byte> bodyBytes = std::as_bytes( std::span( frame.Bodies ) );
        const RDG::BufferRef             bodies =
             graph.CreateBuffer( RDG::BufferDesc{ bodyBytes.size_bytes() }, "Water.FoamBodies" );
        graph.QueueBufferUpload( bodies, bodyBytes );
        // The field first: the foam reads its energy, the surface its rings (BindInteraction).
        const RDG::TextureRef interaction = AddInteractionPass( graph, tiles, bodies, water.Shore, imports, timeSeconds );

        using P = WaterFoamShaderParameters;
        graph.AddPass(
             "Water: Foam", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.ColorTarget( 0, imports.FoamTarget, RDG::LoadOp::DontCare() );
                 pass.Bindings( m_FoamLayout.Get( m_FoamPipeline->GetSpecification().Shader ), RDG::NoOtherRouteFill() )
                      .Storage( P::WaterTiles, tiles, RDG::Access::StorageRead )
                      .Storage( P::WaterFoamBodies, bodies, RDG::Access::StorageRead )
                      .Texture( P::WaterShoreTexture, water.Shore, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() )
                      .Texture( P::WaterRiverTexture, water.River, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() )
                      .Texture( P::WaterWavesTexture, water.Waves, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() )
                      .Sampler( P::LinearRepeatSampler, RDG::SamplerDesc::LinearRepeat() )
                      .Texture( P::FoamHistoryTexture, imports.FoamHistory, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() )
                      .Texture( P::WaterInteractionTexture, interaction, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() )
                      .Uniform( P::WaterFoamUB, uniforms )
                      .Texture( P::WaterFlowTexture, m_FrameFlowAtlas, RDG::Access::SampledGraphics,
                                RDG::SubresourceRange::All() )
                      .Storage( P::WaterFlowWindowBuffer, m_FrameFlowWindow, RDG::Access::StorageRead );
             },
             [pipeline = m_FoamPipeline]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::GetInstance().DrawFullscreen( bindings, *pipeline, nullptr );
             } );
        m_FoamRecorded     = frame.Origin;
        m_FoamRecordedTime = timeSeconds;
        return imports.FoamTarget;
    }

    bool WaterRenderer::EnsureFlowPipelines()
    {
        if ( !m_FlowTried )
        {
            m_FlowTried = true;
            using P     = WaterFlowShaderParameters;
            const std::array<std::span<const RDG::ShaderParameter>, kFlowPassCount> parameters{
                 P::kInject, P::kSplat, P::kResolve, P::kAdvect, P::kReadback };
            for ( size_t i = 0; i < kFlowPassCount; ++i )
                m_FlowPasses[i].Pipeline =
                     BuildWavePipeline( kFlowShaderNames[i], m_FlowPasses[i].Layout, parameters[i] );
        }
        return std::ranges::all_of( m_FlowPasses, []( const FlowPass& pass ) { return pass.Pipeline != nullptr; } );
    }

    bool WaterRenderer::EnsureFlow( const Water::WaterFlowDesc& desc, const std::uint64_t epoch )
    {
        const bool sameDesc = m_FlowDesc && *m_FlowDesc == desc;
        if ( sameDesc && m_FlowEpoch == epoch )
            return m_FlowDescValid;
        // Another grid or another life of the flow (another world, or its Reset / Clear): the particles, their
        // counter and the atlas belong to the old one.
        m_FlowEpoch     = epoch;
        m_FlowParticles = {};
        m_FlowAlive     = {};
        m_FlowAtlas     = {};
        m_FlowFresh     = true;
        m_FlowSteppedTime.reset();
        if ( sameDesc )
            return m_FlowDescValid; // the desc was checked (and its refusal logged) when it came
        m_FlowDesc = desc;
        // Size a power of two from one texel tile up (the readback's side divides it), at least one particle.
        m_FlowDescValid = desc.Size >= kFlowTile && std::has_single_bit( desc.Size ) && desc.MaxParticles > 0;
        if ( !m_FlowDescValid )
            LOG_ERROR( "[Water] the flow's desc is unusable (Size {} must be a power of two >= {}, MaxParticles {} "
                       "> 0): the water does not flow",
                       desc.Size, kFlowTile, desc.MaxParticles );
        return m_FlowDescValid;
    }

    void WaterRenderer::AddFlowPasses( RDG::Builder& graph, const RDG::BufferRef tiles, const RDG::TextureRef shore,
                                       const RDG::TextureRef river, const RDG::TextureRef black )
    {
        using P           = WaterFlowShaderParameters;
        m_FrameFlowAtlas  = {};
        m_FrameFlowWindow = {};
        const uint64_t frameNo = ::Desert::Engine::FrameManager::GetInstance().GetAbsoluteFrameCount();
        // THE CPU MIRROR's slot, as the FFT's: this frame in flight's buffer, published before it is written again,
        // unless an earlier view of this very frame extracted into it (its contents are not written yet).
        const uint32_t slot  = EngineContext::GetInstance().GetCurrentFrameIndex();
        const uint32_t slots = EngineContext::GetInstance().GetMaxFramesInFlight();
        if ( m_FlowReadback.size() != slots )
            m_FlowReadback.assign( slots, FlowReadbackSlot{} );
        if ( slot < slots && m_FlowReadback[slot].Frame != frameNo )
            PublishFlowReadback( slot );

        const auto uploadWindow = [&graph]( const Water::WaterFlowWindowData& window, const std::string_view name )
        {
            const RDG::BufferRef buffer = graph.CreateBuffer( RDG::BufferDesc{ sizeof( window ) }, name );
            graph.QueueBufferUpload( buffer,
                                     std::as_bytes( std::span<const Water::WaterFlowWindowData>( &window, 1 ) ) );
            return buffer;
        };
        const bool pipelines = EnsureFlowPipelines();
        const bool on        = pipelines && m_FlowFrame != nullptr && tiles.IsValid() && shore.IsValid() &&
                        river.IsValid() && EnsureFlow( m_FlowFrame->Desc, m_FlowFrame->Epoch );
        if ( !on )
        {
            // OFF: the zero window (every level's texel 0 = unsimulated) and a zero atlas, written by Resolve from a
            // cleared one-texel grid, so every reader binds the same slots with or without a flow.
            static constexpr Water::WaterFlowWindowData kOff{};
            m_FrameFlowWindow = uploadWindow( kOff, "Water.FlowWindow" );
            if ( !pipelines )
                return; // a missing or invalid pass shader, logged once by BuildWavePipeline
            Water::WaterFlowWindowData clear;
            clear.Step.w               = 1.0f; // FlowSize() = 1
            const RDG::BufferRef window = uploadWindow( clear, "Water.FlowWindowOff" );
            const RDG::BufferRef grid =
                 graph.CreateBuffer( RDG::BufferDesc{ Water::kFlowLevels * 16u }, "Water.FlowGridOff" );
            const RDG::BufferRef rows =
                 UploadRows( graph, std::span<const Water::WaterFlowObstacleRow>{}, "Water.FlowObstaclesOff" );
            const RDG::TextureRef atlas =
                 graph.CreateTexture( RDG::TextureDesc{ .Size   = { 1, 1, 1 },
                                                        .Format = Core::Formats::ImageFormat::RGBA16F,
                                                        .Layers = Water::kFlowLevels,
                                                        .Dim    = RDG::TextureDim::Tex2DArray },
                                      "Water.FlowAtlasOff" );
            graph.QueueBufferClear( grid, 0u );
            // The rest state's inputs only fill the layout: the off window's levels have 0 cm texels, so Resolve reads
            // no river there (RestSums) and the atlas is the cleared grid's zero.
            RDG::BufferRef offTiles = tiles;
            if ( !offTiles.IsValid() )
            {
                offTiles = graph.CreateBuffer( RDG::BufferDesc{ sizeof( WaterWavesBlock ) }, "Water.FlowTilesOff" );
                graph.QueueBufferClear( offTiles, 0u );
            }
            const RDG::TextureRef offShore = shore.IsValid() ? shore : black;
            const RDG::TextureRef offRiver = river.IsValid() ? river : black;
            FlowPass&             resolve  = m_FlowPasses[kFlowResolve];
            AddFlowCompute( graph, "Water: Flow Off", resolve.Pipeline, resolve.Layout,
                            glm::uvec3( 1u, 1u, Water::kFlowLevels ),
                            [&]( RDG::BindingBlockBuilder& b )
                            {
                                b.Uniform( P::WaterFlowWindowUB, window )
                                     .Storage( P::WaterFlowGrid, grid, RDG::Access::StorageRead )
                                     .Storage( P::WaterFlowAtlasTarget, atlas, RDG::Access::StorageWrite, 0 )
                                     .Storage( P::WaterFlowObstacles, rows, RDG::Access::StorageRead )
                                     .Storage( P::WaterTiles, offTiles, RDG::Access::StorageRead )
                                     .Texture( P::WaterShoreTexture, offShore, RDG::Access::SampledCompute,
                                               RDG::SubresourceRange::All() )
                                     .Texture( P::WaterRiverTexture, offRiver, RDG::Access::SampledCompute,
                                               RDG::SubresourceRange::All() );
                            } );
            m_FrameFlowAtlas = atlas;
            return;
        }

        const Water::WaterFlowFrame& frame = *m_FlowFrame;
        const Water::WaterFlowDesc&  desc  = *m_FlowDesc;
        const RDG::BufferRef         win   = uploadWindow( frame.Window, "Water.FlowWindow" );
        m_FrameFlowWindow                  = win;
        // One step per flow time: a paused scene holds its water, a second view of this frame binds the same atlas.
        const float time = frame.Window.Step.x;
        if ( m_FlowSteppedTime && *m_FlowSteppedTime == time && m_FlowAtlas.Physical != nullptr )
        {
            m_FrameFlowAtlas = graph.RegisterExternal( m_FlowAtlas, "Water.FlowAtlas" );
            return;
        }

        // The particles and their alive counter persist across the steps of one epoch; zeroed when made (EnsureFlow
        // dropped them for a new desc or epoch).
        const bool fresh = m_FlowFresh || m_FlowParticles.Physical == nullptr || m_FlowAlive.Physical == nullptr;
        RDG::BufferRef particles, alive;
        if ( fresh )
        {
            particles = graph.CreateBuffer(
                 RDG::BufferDesc{ uint64_t( desc.MaxParticles ) * sizeof( Water::WaterFlowParticle ) },
                 "Water.FlowParticles" );
            alive = graph.CreateBuffer( RDG::BufferDesc{ sizeof( uint32_t ) }, "Water.FlowAlive" );
            graph.QueueBufferClear( particles, 0u );
            graph.QueueBufferClear( alive, 0u );
        }
        else
        {
            particles = graph.RegisterExternal( m_FlowParticles, "Water.FlowParticles" );
            alive     = graph.RegisterExternal( m_FlowAlive, "Water.FlowAlive" );
        }
        m_FlowFresh = false;
        const bool            atlasFresh = m_FlowAtlas.Physical == nullptr;
        const RDG::TextureRef atlas =
             !atlasFresh ? graph.RegisterExternal( m_FlowAtlas, "Water.FlowAtlas" )
                         : graph.CreateTexture( RDG::TextureDesc{ .Size   = { desc.Size, desc.Size, 1 },
                                                                  .Format = Core::Formats::ImageFormat::RGBA16F,
                                                                  .Layers = Water::kFlowLevels,
                                                                  .Dim    = RDG::TextureDim::Tex2DArray },
                                                "Water.FlowAtlas" );
        const RDG::BufferRef obstacles = UploadRows(
             graph, std::span<const Water::WaterFlowObstacleRow>( frame.Obstacles ), "Water.FlowObstacles" );
        const uint32_t tileGroups     = desc.Size / kFlowTile;
        const uint32_t particleGroups = ( desc.MaxParticles + Water::kFlowSourceLanes - 1 ) / Water::kFlowSourceLanes;
        // 1. Inject: one group per source row (none: no pass), as many as own distinct particle slots. The rows past
        // the cap are never uploaded (the window's source count stops at the cap: WaterFlowSim::Tick).
        const size_t sourceCap   = Water::FlowSourceCap( desc );
        const size_t sourceCount = std::min( frame.Sources.size(), sourceCap );
        if ( sourceCount < frame.Sources.size() )
            WarnOnce( Assets::AssetHandle::Null(), WaterWarning::FlowSourcesOverCap,
                      std::format( "[Water] the flow has {} sources, its {} particles hold {}: the sources past "
                                   "the first {} inject nothing (raise the flow's MaxParticles)",
                                   frame.Sources.size(), desc.MaxParticles, sourceCap, sourceCap ) );
        const std::span<const Water::WaterFlowSource> rows =
             std::span<const Water::WaterFlowSource>( frame.Sources ).first( sourceCount );
        // Inject releases from them, Advect frees the particles past the outflows among them.
        const RDG::BufferRef sources = UploadRows( graph, rows, "Water.FlowSources" );
        if ( sourceCount > 0 )
        {
            FlowPass& inject = m_FlowPasses[kFlowInject];
            AddFlowCompute( graph, "Water: Flow Inject", inject.Pipeline, inject.Layout,
                            glm::uvec3( static_cast<uint32_t>( sourceCount ), 1u, 1u ),
                            [&]( RDG::BindingBlockBuilder& b )
                            {
                                b.Uniform( P::WaterFlowWindowUB, win )
                                     .Storage( P::WaterFlowParticles, particles, RDG::Access::StorageWrite )
                                     .Storage( P::WaterFlowAlive, alive, RDG::Access::StorageWrite )
                                     .Storage( P::WaterFlowSources, sources, RDG::Access::StorageRead )
                                     .Storage( P::WaterTiles, tiles, RDG::Access::StorageRead )
                                     .Texture( P::WaterShoreTexture, shore, RDG::Access::SampledCompute,
                                               RDG::SubresourceRange::All() );
                            } );
        }
        // 2. Splat: the particles, injected ones included, into a cleared fixed-point grid (rebuilt every step: the
        // window moves freely) - the disturbance.
        const RDG::BufferRef grid = graph.CreateBuffer( RDG::BufferDesc{ Water::FlowGridBytes( desc ) }, "Water.FlowGrid" );
        graph.QueueBufferClear( grid, 0u );
        FlowPass& splat = m_FlowPasses[kFlowSplat];
        AddFlowCompute( graph, "Water: Flow Splat", splat.Pipeline, splat.Layout, glm::uvec3( particleGroups, 1u, 1u ),
                        [&]( RDG::BindingBlockBuilder& b )
                        {
                            b.Uniform( P::WaterFlowWindowUB, win )
                                 .Storage( P::WaterFlowParticles, particles, RDG::Access::StorageRead )
                                 .Storage( P::WaterFlowGrid, grid, RDG::Access::StorageWrite );
                        } );
        // 3. Resolve: the rivers' rest state (their bake) plus that disturbance into the atlas the world reads, in
        // this step's window - a calm river is its bake on every step, from the first.
        FlowPass& resolve = m_FlowPasses[kFlowResolve];
        AddFlowCompute( graph, "Water: Flow Resolve", resolve.Pipeline, resolve.Layout,
                        glm::uvec3( tileGroups, tileGroups, Water::kFlowLevels ),
                        [&]( RDG::BindingBlockBuilder& b )
                        {
                            b.Uniform( P::WaterFlowWindowUB, win )
                                 .Storage( P::WaterFlowGrid, grid, RDG::Access::StorageRead )
                                 .Storage( P::WaterFlowAtlasTarget, atlas, RDG::Access::StorageWrite, 0 )
                                 .Storage( P::WaterFlowObstacles, obstacles, RDG::Access::StorageRead )
                                 .Storage( P::WaterTiles, tiles, RDG::Access::StorageRead )
                                 .Texture( P::WaterShoreTexture, shore, RDG::Access::SampledCompute,
                                           RDG::SubresourceRange::All() )
                                 .Texture( P::WaterRiverTexture, river, RDG::Access::SampledCompute,
                                           RDG::SubresourceRange::All() );
                        } );
        // 4. Advect: the particles through the atlas over the bed, around the obstacles, out at the outflows.
        FlowPass& advect = m_FlowPasses[kFlowAdvect];
        AddFlowCompute( graph, "Water: Flow Advect", advect.Pipeline, advect.Layout,
                        glm::uvec3( particleGroups, 1u, 1u ),
                        [&]( RDG::BindingBlockBuilder& b )
                        {
                            b.Uniform( P::WaterFlowWindowUB, win )
                                 .Storage( P::WaterFlowParticles, particles, RDG::Access::StorageWrite )
                                 .Storage( P::WaterFlowAlive, alive, RDG::Access::StorageWrite )
                                 .Storage( P::WaterFlowObstacles, obstacles, RDG::Access::StorageRead )
                                 .Storage( P::WaterFlowSources, sources, RDG::Access::StorageRead )
                                 .Texture( P::WaterFlowTexture, atlas, RDG::Access::SampledCompute,
                                           RDG::SubresourceRange::All() )
                                 .Storage( P::WaterTiles, tiles, RDG::Access::StorageRead )
                                 .Texture( P::WaterShoreTexture, shore, RDG::Access::SampledCompute,
                                           RDG::SubresourceRange::All() );
                        } );
        // 5. Readback: the atlas boxed to the mirror's side, for the world's sink (none: no pass).
        if ( m_FlowSink != nullptr && slot < slots )
        {
            const uint32_t    side = std::min( kFlowReadbackSide, desc.Size );
            const uint32_t    div  = desc.Size / side;
            FlowReadbackSlot& read = m_FlowReadback[slot];
            read.Window            = frame.Window;
            for ( glm::vec4* level : { &read.Window.Level0, &read.Window.Level1 } )
            {
                level->z /= static_cast<float>( div );
                level->w *= static_cast<float>( div );
            }
            read.Window.Step.w          = static_cast<float>( side );
            const RDG::BufferRef buffer = graph.CreateBuffer(
                 RDG::BufferDesc{ uint64_t( side ) * side * Water::kFlowLevels * sizeof( glm::vec4 ) },
                 "Water.FlowReadback" );
            FlowPass&      readback = m_FlowPasses[kFlowReadback];
            const uint32_t groups   = ( side + kFlowTile - 1 ) / kFlowTile;
            AddFlowCompute( graph, "Water: Flow Readback", readback.Pipeline, readback.Layout,
                            glm::uvec3( groups, groups, Water::kFlowLevels ),
                            [&]( RDG::BindingBlockBuilder& b )
                            {
                                b.Texture( P::WaterFlowTexture, atlas, RDG::Access::SampledCompute,
                                           RDG::SubresourceRange::All() )
                                     .Storage( P::WaterFlowReadbackBuffer, buffer, RDG::Access::StorageWrite );
                            } );
            graph.Extract( buffer, read.Buffer, RDG::Access::HostRead );
            read.Sink  = m_FlowSink;
            read.Side  = side;
            read.Frame = frameNo;
            read.Epoch = frame.Epoch;
        }
        graph.Extract( particles, m_FlowParticles, RDG::Access::StorageWrite );
        graph.Extract( alive, m_FlowAlive, RDG::Access::StorageWrite );
        graph.Extract( atlas, m_FlowAtlas, RDG::Access::SampledGraphics,
                       { RDG::Access::StorageWrite, RDG::Access::SampledCompute } );
        m_FlowSteppedTime = time;
        m_FrameFlowAtlas  = atlas;
    }

    void WaterRenderer::PublishFlowReadback( const uint32_t slot )
    {
        FlowReadbackSlot& read = m_FlowReadback[slot];
        const auto        sink = std::exchange( read.Sink, nullptr );
        if ( sink == nullptr || !read.Buffer.Physical )
            return; // nothing extracted into this slot yet, or its graph faulted before the extract
        if ( m_FlowFrame != nullptr && m_FlowFrame->Epoch != read.Epoch )
        {
            // Solved for another life of the flow (another world, or before its Reset / Clear): never published. A
            // frame without a flow zone publishes to the slot's own sink (its world's readback of its own epoch).
            read.Buffer.Physical.reset();
            return;
        }
        const std::span<const std::byte> bytes  = read.Buffer.Physical->ReadForHost();
        const size_t                     texels = size_t( read.Side ) * read.Side * Water::kFlowLevels;
        if ( bytes.size() < texels * sizeof( glm::vec4 ) )
        {
            WarnOnce( Assets::AssetHandle::Null(), WaterWarning::FlowReadbackUnreadable,
                      std::format( "[Water] the flow read-back is not host-readable ({} bytes): buoyancy and the "
                                   "flow queries keep the last published water",
                                   bytes.size() ) );
            read.Buffer.Physical.reset();
            return;
        }
        // A pooled readback no reader holds any more (only the pool), else a new one in the first entry.
        std::shared_ptr<Water::WaterFlowReadback> out;
        for ( auto& pooled : m_FlowReadbackPool )
            if ( pooled == nullptr || pooled.use_count() == 1 )
            {
                if ( pooled == nullptr )
                    pooled = std::make_shared<Water::WaterFlowReadback>();
                out = pooled;
                break;
            }
        if ( out == nullptr )
        {
            m_FlowReadbackPool[0] = std::make_shared<Water::WaterFlowReadback>();
            out                   = m_FlowReadbackPool[0];
        }
        out->Window = read.Window;
        out->Size   = read.Side;
        out->Epoch  = read.Epoch;
        out->Texels.resize( texels );
        std::memcpy( out->Texels.data(), bytes.data(), texels * sizeof( glm::vec4 ) );
        read.Buffer.Physical.reset();
        sink->Publish( std::move( out ) );
    }
} // namespace Desert::Graphic::System
