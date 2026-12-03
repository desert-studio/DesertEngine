#include "BladeEdgeComposite.hpp"

#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGBindingDecl.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

#include <cstdint>
#include <format>
#include <mutex>
#include <string>

namespace
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct BladeEdgeCompositeShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
        DESERT_SHADER_PARAMETER( Texture, BladeEdgeTexture );
        DESERT_SHADER_PARAMETER( Texture, SceneDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, DestinationColorTexture );
    };
} // namespace

namespace Desert::Graphic
{
    namespace
    {
        constexpr uint32_t    kCompositeGroupSize  = 8; // GrassEdgeComposite.shader: LocalSize(8, 8, 1)
        constexpr const char* kCompositeShaderName = "GrassEdgeComposite";
        constexpr const char* kCompositePassName   = "Grass: Edge Composite";

        uint32_t CompositeGroups( const uint32_t size )
        {
            return ( size + kCompositeGroupSize - 1 ) / kCompositeGroupSize;
        }
    } // namespace

    // The node's binding layout as the graph sees it and its compute pipeline, made on the first record and kept
    // for the owner's life (a function-local static would outlive the device).
    struct BladeEdgeComposite::Program
    {
        std::shared_ptr<const RDG::ShaderBindingLayout> Layout;
        std::mutex                                      Mutex;
        std::shared_ptr<ComputePipeline>                Pipeline;

        std::shared_ptr<ComputePipeline> Get( std::string& error )
        {
            const std::lock_guard lock( Mutex );
            if ( Pipeline )
                return Pipeline;
            Runtime::ShaderService*       service = Runtime::ResourceRegistry::GetShaderService();
            const std::shared_ptr<Shader> shader  = service ? service->GetByName( kCompositeShaderName ) : nullptr;
            if ( !shader )
            {
                error = std::format( "the shader '{}' is not registered - expected "
                                     "Editor/Resources/Shaders/Programs/Grass/{}.shader",
                                     kCompositeShaderName, kCompositeShaderName );
                return nullptr;
            }
            const auto built = ComputePipeline::Create( { .Shader = shader, .DebugName = kCompositeShaderName } );
            if ( !built )
            {
                error = std::format( "{}: {}", kCompositeShaderName, built.GetError() );
                return nullptr;
            }
            Pipeline = built.GetValue();
            return Pipeline;
        }
    };

    RDG::TextureRef CreateBladeEdgeTarget( RDG::Builder& graph, const RDG::Extent3D renderExtent )
    {
        RDG::TextureDesc desc;
        desc.Size   = renderExtent;
        desc.Format = ViewTargetFormats::kBladeEdge;
        return graph.CreateTexture( desc, "Grass.BladeEdge" );
    }

    BladeEdgeComposite::BladeEdgeComposite() : m_Program( std::make_unique<Program>() )
    {
        using Kind = RDG::ShaderResourceKind;
        // The shader declares no push constants: it takes the extent from its destination image.
        m_Program->Layout = RDG::MakeIndexedLayout(
             RDG::ShaderBindingLayout{ .ShaderName = kCompositeShaderName,
                                       .Slots      = { { "SceneColorTexture", Kind::Texture },
                                                       { "BladeEdgeTexture", Kind::Texture },
                                                       { "SceneDepthTexture", Kind::Texture },
                                                       { "PointClampSampler", Kind::Sampler },
                                                       { "DestinationColorTexture", Kind::StorageTexture } } } );
    }

    BladeEdgeComposite::~BladeEdgeComposite() = default;

    Common::ResultStr<RDG::TextureRef> BladeEdgeComposite::AddPass( RDG::Builder& graph, RDG::TextureRef sceneColor,
                                                                    RDG::TextureRef sceneDepth,
                                                                    RDG::TextureRef bladeEdge ) const
    {
        if ( !sceneColor.IsValid() || !sceneDepth.IsValid() || !bladeEdge.IsValid() )
            return Common::MakeFormattedError<RDG::TextureRef>(
                 "{}: the input {} is not a texture of this graph", kCompositePassName,
                 !sceneColor.IsValid() ? "SceneColor" : !sceneDepth.IsValid() ? "SceneDepth" : "Grass.BladeEdge" );
        const auto colorDesc = graph.GetTextureDesc( sceneColor );
        if ( !colorDesc )
            return Common::MakeFormattedError<RDG::TextureRef>( "{}: {}", kCompositePassName,
                                                                colorDesc.GetError() );
        const auto edgeDesc = graph.GetTextureDesc( bladeEdge );
        if ( !edgeDesc )
            return Common::MakeFormattedError<RDG::TextureRef>( "{}: {}", kCompositePassName,
                                                                edgeDesc.GetError() );
        const auto depthDesc = graph.GetTextureDesc( sceneDepth );
        if ( !depthDesc )
            return Common::MakeFormattedError<RDG::TextureRef>( "{}: {}", kCompositePassName,
                                                                depthDesc.GetError() );
        const RDG::Extent3D extent      = colorDesc.GetValue().Size;
        const RDG::Extent3D edgeExtent  = edgeDesc.GetValue().Size;
        const RDG::Extent3D depthExtent = depthDesc.GetValue().Size;
        if ( colorDesc.GetValue().Format != ViewTargetFormats::kSceneColor || extent.Width != edgeExtent.Width ||
             extent.Height != edgeExtent.Height || extent.Width != depthExtent.Width ||
             extent.Height != depthExtent.Height )
            return Common::MakeFormattedError<RDG::TextureRef>(
                 "{}: the scene colour is {}x{} in format {}, the scene depth is {}x{}, Grass.BladeEdge is {}x{}; "
                 "the pass composites ViewTargetFormats::kSceneColor at the one extent the blades resolved at",
                 kCompositePassName, extent.Width, extent.Height, static_cast<int>( colorDesc.GetValue().Format ),
                 depthExtent.Width, depthExtent.Height, edgeExtent.Width, edgeExtent.Height );

        RDG::TextureDesc desc;
        desc.Size                     = extent;
        desc.Format                   = ViewTargetFormats::kSceneColor;
        const RDG::TextureRef output  = graph.CreateTexture( desc, "Grass.EdgeComposite" );
        Program*              program = m_Program.get();
        graph.AddPass(
             kCompositePassName, RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 // texelFetch only: the contract's shares are the filter, the sampler filters nothing.
                 pass.Bindings( program->Layout, RDG::NoOtherRouteFill() )
                      .Texture( BladeEdgeCompositeShaderParameters::SceneColorTexture, sceneColor,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( BladeEdgeCompositeShaderParameters::BladeEdgeTexture, bladeEdge,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( BladeEdgeCompositeShaderParameters::SceneDepthTexture, sceneDepth,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( BladeEdgeCompositeShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Storage( BladeEdgeCompositeShaderParameters::DestinationColorTexture, output,
                                RDG::Access::StorageWrite, 0 );
             },
             [program, extent]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 std::string                            error;
                 const std::shared_ptr<ComputePipeline> pipeline = program->Get( error );
                 if ( !pipeline )
                     return Common::MakeFormattedError( "{}: {}", kCompositePassName, error );
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::DispatchCompute( bindings, *pipeline, CompositeGroups( extent.Width ),
                                                   CompositeGroups( extent.Height ), 1 );
             } );
        return Common::MakeSuccess( output );
    }
} // namespace Desert::Graphic
