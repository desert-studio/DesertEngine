#include "SunVisibilityResolve.hpp"

#include <Engine/Core/Formats/ImageFormat.hpp>
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGBindingDecl.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

#include <format>
#include <initializer_list>
#include <mutex>
#include <string>
#include <utility>

namespace
{
    // The slot names "Shadows: Sun Contact Trace" binds, spelled once (RDGShaderParameters.hpp; the contract
    // SunVisibilityResolve.hpp names them, Programs/Shadows/SunContactTrace.shader declares them).
    struct SunContactTraceShaderParameters
    {
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferShadingWordTexture );
        DESERT_SHADER_PARAMETER( Texture, GBufferBTexture );
        DESERT_SHADER_PARAMETER( Texture, SunMaskTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, SunVisibilityRaw );
    };

    // The slot names one axis of the reconstruction binds (Programs/Shadows/SunVisibilityFilter.shader).
    struct SunVisibilityFilterShaderParameters
    {
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, SunVisibilityIn );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, SunVisibilityOut );
    };
} // namespace

namespace Desert::Graphic
{
    namespace
    {
        constexpr uint32_t kGroupSize = 8; // both programs: LocalSize(8, 8, 1)

        constexpr const char* kTracePassName   = "Shadows: Sun Contact Trace";
        constexpr const char* kFilterXPassName = "Shadows: Sun Visibility Filter X";
        constexpr const char* kFilterYPassName = "Shadows: Sun Visibility Filter Y";

        // The node's three transients: the trace's raw pair, the X axis's half and the result the lighting reads.
        constexpr const char* kRawName    = "Shadows.SunVisibilityRaw";
        constexpr const char* kHalfName   = "Shadows.SunVisibilityHalf";
        constexpr const char* kResultName = "Shadows.SunVisibility";

        // r = the sun's screen mask, g = its contact shadow factor (the contract's two UNORM8 channels).
        constexpr Core::Formats::ImageFormat kSunVisibilityFormat = Core::Formats::ImageFormat::RG8_UNORM;

        uint32_t Groups( const uint32_t size )
        {
            return ( size + kGroupSize - 1 ) / kGroupSize;
        }

        // One program's compute pipeline, made on the first record and kept for the owner's life (a
        // function-local static would outlive the device).
        struct LazyComputePipeline
        {
            std::string_view                 ShaderName;
            std::mutex                       Mutex;
            std::shared_ptr<ComputePipeline> Pipeline;

            std::shared_ptr<ComputePipeline> Get( std::string& error )
            {
                const std::lock_guard lock( Mutex );
                if ( Pipeline )
                    return Pipeline;
                Runtime::ShaderService*       service = Runtime::ResourceRegistry::GetShaderService();
                const std::shared_ptr<Shader> shader =
                     service ? service->GetByName( std::string( ShaderName ) ) : nullptr;
                if ( !shader )
                {
                    error = std::format( "the shader '{}' is not registered - expected "
                                         "Editor/Resources/Shaders/Programs/Shadows/{}.shader",
                                         ShaderName, ShaderName );
                    return nullptr;
                }
                const auto built =
                     ComputePipeline::Create( { .Shader = shader, .DebugName = std::string( ShaderName ) } );
                if ( !built )
                {
                    error = std::format( "{}: {}", ShaderName, built.GetError() );
                    return nullptr;
                }
                Pipeline = built.GetValue();
                return Pipeline;
            }
        };

        // The render-extent texture of one input, or why it is not one.
        Common::BoolResultStr CheckExtent( const RDG::Builder& graph, const RDG::TextureRef texture,
                                           const std::string_view name, const uint32_t width,
                                           const uint32_t height )
        {
            if ( !texture.IsValid() )
                return Common::MakeFormattedError( "{}: the input {} is not a texture of this graph",
                                                   kTracePassName, name );
            const auto desc = graph.GetTextureDesc( texture );
            if ( !desc )
                return Common::MakeFormattedError( "{}: {}: {}", kTracePassName, name, desc.GetError() );
            const RDG::Extent3D size = desc.GetValue().Size;
            if ( size.Width != width || size.Height != height )
                return Common::MakeFormattedError( "{}: {} is {}x{}, the render extent is {}x{}; the node reads "
                                                   "every input at the pixel it writes",
                                                   kTracePassName, name, size.Width, size.Height, width, height );
            return Common::MakeSuccess( true );
        }
    } // namespace

    // The two programs' binding layouts as the graph sees them and their pipelines, kept for the owner's life.
    struct SunVisibilityResolve::Program
    {
        std::shared_ptr<const RDG::ShaderBindingLayout> TraceLayout;
        std::shared_ptr<const RDG::ShaderBindingLayout> FilterLayout;
        LazyComputePipeline                             Trace;
        LazyComputePipeline                             Filter;
    };

    SunVisibilityResolve::SunVisibilityResolve() : m_Program( std::make_unique<Program>() )
    {
        using Kind                   = RDG::ShaderResourceKind;
        m_Program->Trace.ShaderName  = kSunContactTraceShaderName;
        m_Program->Filter.ShaderName = kSunVisibilityFilterShaderName;
        m_Program->TraceLayout       = RDG::MakeIndexedLayout( RDG::ShaderBindingLayout{
                   .ShaderName        = std::string( kSunContactTraceShaderName ),
                   .Slots             = { { "PointClampSampler", Kind::Sampler },
                                          { "GBufferDepthTexture", Kind::Texture },
                                          { "GBufferShadingWordTexture", Kind::Texture },
                                          { "GBufferBTexture", Kind::Texture },
                                          { "SunMaskTexture", Kind::Texture },
                                          { "SunVisibilityRaw", Kind::StorageTexture } },
                   .PushConstantBytes = ShaderPush::BlockSize::Of<ShaderPush::SunContactTrace>().Bytes() } );
        m_Program->FilterLayout      = RDG::MakeIndexedLayout( RDG::ShaderBindingLayout{
                  .ShaderName        = std::string( kSunVisibilityFilterShaderName ),
                  .Slots             = { { "PointClampSampler", Kind::Sampler },
                                         { "SunVisibilityIn", Kind::Texture },
                                         { "GBufferDepthTexture", Kind::Texture },
                                         { "SunVisibilityOut", Kind::StorageTexture } },
                  .PushConstantBytes = ShaderPush::BlockSize::Of<ShaderPush::SunVisibilityFilter>().Bytes() } );
    }

    SunVisibilityResolve::~SunVisibilityResolve() = default;

    Common::ResultStr<RDG::TextureRef> SunVisibilityResolve::AddPasses( RDG::Builder&              graph,
                                                                        const SunVisibilityInputs& inputs ) const
    {
        const uint32_t width  = inputs.Width;
        const uint32_t height = inputs.Height;
        if ( width == 0 || height == 0 )
            return Common::MakeFormattedError<RDG::TextureRef>( "{}: the render extent is {}x{}", kTracePassName,
                                                                width, height );
        const bool sunMask = inputs.SunMask.IsValid();
        for ( const auto& [texture, name] : { std::pair{ inputs.Depth, "GBufferDepthTexture" },
                                              std::pair{ inputs.ShadingWord, "GBufferShadingWordTexture" },
                                              std::pair{ inputs.NormalRoughness, "GBufferBTexture" } } )
            if ( const auto checked = CheckExtent( graph, texture, name, width, height ); !checked )
                return Common::MakeError<RDG::TextureRef>( checked.GetError() );
        if ( sunMask )
            if ( const auto checked = CheckExtent( graph, inputs.SunMask, "SunMaskTexture", width, height );
                 !checked )
                return Common::MakeError<RDG::TextureRef>( checked.GetError() );
        // Both programs are made on the first record, so a missing or broken one is this call's error, never the
        // graph's at execution.
        Program* program = m_Program.get();
        for ( LazyComputePipeline* lazy : { &program->Trace, &program->Filter } )
        {
            std::string error;
            if ( !lazy->Get( error ) )
                return Common::MakeFormattedError<RDG::TextureRef>( "{}: {}", kTracePassName, error );
        }

        RDG::TextureDesc desc;
        desc.Size                    = RDG::Extent3D{ width, height, 1 };
        desc.Format                  = kSunVisibilityFormat;
        const RDG::TextureRef raw    = graph.CreateTexture( desc, kRawName );
        const RDG::TextureRef half   = graph.CreateTexture( desc, kHalfName );
        const RDG::TextureRef result = graph.CreateTexture( desc, kResultName );

        // Under the cascades there is no mask: w = 0 and the program never reads SunMaskTexture, whose slot then
        // takes a texture of the render extent this pass reads anyway (never a 1x1 stand-in fetched per pixel).
        const RDG::TextureRef             maskSlot = sunMask ? inputs.SunMask : inputs.NormalRoughness;
        const ShaderPush::SunContactTrace tracePush{
             .SunDirection = glm::vec4( inputs.SunDirection[0], inputs.SunDirection[1], inputs.SunDirection[2],
                                        sunMask ? 1.0f : 0.0f ) };
        graph.AddPass(
             kTracePassName, RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 using P                                = SunContactTraceShaderParameters;
                 constexpr RDG::Access           kRead  = RDG::Access::SampledCompute;
                 constexpr RDG::SubresourceRange kWhole = RDG::SubresourceRange::All();
                 pass.Bindings( program->TraceLayout, RDG::NoOtherRouteFill() )
                      .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                      .Texture( P::GBufferDepthTexture, inputs.Depth, kRead, kWhole )
                      .Texture( P::GBufferShadingWordTexture, inputs.ShadingWord, kRead, kWhole )
                      .Texture( P::GBufferBTexture, inputs.NormalRoughness, kRead, kWhole )
                      .Texture( P::SunMaskTexture, maskSlot, kRead, kWhole )
                      .Storage( P::SunVisibilityRaw, raw, RDG::Access::StorageWrite, 0 )
                      .PushConstants<ShaderPush::SunContactTrace>();
             },
             [program, tracePush, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 std::string                            error;
                 const std::shared_ptr<ComputePipeline> pipeline = program->Trace.Get( error );
                 if ( !pipeline )
                     return Common::MakeFormattedError( "{}: {}", kTracePassName, error );
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( tracePush );
                 return Renderer::DispatchCompute( bindings, *pipeline, Groups( width ), Groups( height ), 1 );
             } );

        // The reconstruction, separable: X from the raw pair into the half, Y from the half into the result.
        const auto addFilter = [&]( const char* passName, const RDG::TextureRef source,
                                    const RDG::TextureRef destination, const ShaderPush::SunVisibilityFilter push )
        {
            graph.AddPass(
                 passName, RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     using P                                = SunVisibilityFilterShaderParameters;
                     constexpr RDG::Access           kRead  = RDG::Access::SampledCompute;
                     constexpr RDG::SubresourceRange kWhole = RDG::SubresourceRange::All();
                     pass.Bindings( program->FilterLayout, RDG::NoOtherRouteFill() )
                          .Sampler( P::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                          .Texture( P::SunVisibilityIn, source, kRead, kWhole )
                          .Texture( P::GBufferDepthTexture, inputs.Depth, kRead, kWhole )
                          .Storage( P::SunVisibilityOut, destination, RDG::Access::StorageWrite, 0 )
                          .PushConstants<ShaderPush::SunVisibilityFilter>();
                 },
                 [program, push, passName, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     std::string                            error;
                     const std::shared_ptr<ComputePipeline> pipeline = program->Filter.Get( error );
                     if ( !pipeline )
                         return Common::MakeFormattedError( "{}: {}", passName, error );
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     return Renderer::DispatchCompute( bindings, *pipeline, Groups( width ), Groups( height ), 1 );
                 } );
        };
        addFilter( kFilterXPassName, raw, half, ShaderPush::SunVisibilityFilter{ .Axis = { 1, 0 } } );
        addFilter( kFilterYPassName, half, result, ShaderPush::SunVisibilityFilter{ .Axis = { 0, 1 } } );
        return Common::MakeSuccess( result );
    }
} // namespace Desert::Graphic
