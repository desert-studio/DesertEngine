#include "SunVisibilityResolve.hpp"

#include <Common/Core/Math/Rounding.hpp>
#include <Engine/Core/Formats/ImageFormat.hpp>
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGBindingDecl.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/View/LazyComputePipeline.hpp>

#include <cstddef>
#include <initializer_list>
#include <span>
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
        DESERT_SHADER_PARAMETER( UniformBuffer, SunContactTraceViewUB );
        DESERT_SHADER_PARAMETER( UniformBuffer, ShadowUB );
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

        // Where both programs are expected (the error of an unregistered one names it).
        constexpr const char* kTraceShaderFile = "Editor/Resources/Shaders/Programs/Shadows/SunContactTrace.shader";
        constexpr const char* kFilterShaderFile =
             "Editor/Resources/Shaders/Programs/Shadows/SunVisibilityFilter.shader";

        // The graph buffers of the trace's two uniform blocks.
        constexpr const char* kTraceViewName   = "Shadows.SunContactTraceView";
        constexpr const char* kTraceShadowName = "Shadows.SunContactTraceShadow";

        uint32_t Groups( const uint32_t size )
        {
            return Common::Math::DivideRoundUp( size, kGroupSize );
        }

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
        LazyComputePipeline Trace{ std::string( kSunContactTraceShaderName ), kTraceShaderFile };
        LazyComputePipeline Filter{ std::string( kSunVisibilityFilterShaderName ), kFilterShaderFile };
    };

    SunVisibilityResolve::SunVisibilityResolve() : m_Program( std::make_unique<Program>() )
    {
        using Kind                   = RDG::ShaderResourceKind;
        m_Program->TraceLayout       = RDG::MakeIndexedLayout( RDG::ShaderBindingLayout{
                   .ShaderName        = std::string( kSunContactTraceShaderName ),
                   .Slots             = { { "PointClampSampler", Kind::Sampler },
                                          { "GBufferDepthTexture", Kind::Texture },
                                          { "GBufferShadingWordTexture", Kind::Texture },
                                          { "GBufferBTexture", Kind::Texture },
                                          { "SunMaskTexture", Kind::Texture },
                                          { "SunVisibilityRaw", Kind::StorageTexture },
                                          { "SunContactTraceViewUB", Kind::UniformBuffer },
                                          { "ShadowUB", Kind::UniformBuffer } },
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
        // A singular matrix projects nothing (SunContactTraceView): the caller did not fill the view block.
        for ( const auto& [matrix, name] :
              { std::pair{ &inputs.View.InverseJitteredViewProjection, "InverseJitteredViewProjection" },
                std::pair{ &inputs.View.JitteredWorldToClip, "JitteredWorldToClip" } } )
            if ( glm::determinant( *matrix ) == 0.0f )
                return Common::MakeFormattedError<RDG::TextureRef>(
                     "{}: SunContactTraceViewUB.{} is singular - the caller fills it from the view frame",
                     kTracePassName, name );
        // Both programs are made on the first record, so a missing or broken one is this call's error, never the
        // graph's at execution.
        Program* program = m_Program.get();
        for ( LazyComputePipeline* lazy : { &program->Trace, &program->Filter } )
            if ( const auto pipeline = lazy->Get(); !pipeline )
                return Common::MakeFormattedError<RDG::TextureRef>( "{}: {}", kTracePassName,
                                                                    pipeline.GetError() );

        RDG::TextureDesc desc;
        desc.Size                    = RDG::Extent3D{ width, height, 1 };
        desc.Format                  = kSunVisibilityFormat;
        const RDG::TextureRef raw    = graph.CreateTexture( desc, kRawName );
        const RDG::TextureRef half   = graph.CreateTexture( desc, kHalfName );
        const RDG::TextureRef result = graph.CreateTexture( desc, kResultName );

        // The trace's two uniform blocks, uploaded by the graph before it: the view block as the caller filled it,
        // and ShadowUB with the view's contact march (the members Common/ContactShadow.glslh reads; the cascades'
        // members stay zero - the program declares the block whole and reads none of them).
        const RDG::BufferRef traceView =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( SunContactTraceView ) }, kTraceViewName );
        graph.QueueBufferUpload( traceView, std::as_bytes( std::span( &inputs.View, 1 ) ) );
        SceneResources::ShadowUBData shadow{};
        SceneResources::PackContactShadow( shadow, inputs.Contact );
        const RDG::BufferRef traceShadow =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( shadow ) }, kTraceShadowName );
        graph.QueueBufferUpload( traceShadow, std::as_bytes( std::span( &shadow, 1 ) ) );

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
                      .Uniform( P::SunContactTraceViewUB, traceView )
                      .Uniform( P::ShadowUB, traceShadow )
                      .PushConstants<ShaderPush::SunContactTrace>();
             },
             [program, tracePush, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 const auto pipeline = program->Trace.Get();
                 if ( !pipeline )
                     return Common::MakeFormattedError( "{}: {}", kTracePassName, pipeline.GetError() );
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( tracePush );
                 return Renderer::DispatchCompute( bindings, *pipeline.GetValue(), Groups( width ),
                                                   Groups( height ), 1 );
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
                     const auto pipeline = program->Filter.Get();
                     if ( !pipeline )
                         return Common::MakeFormattedError( "{}: {}", passName, pipeline.GetError() );
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     return Renderer::DispatchCompute( bindings, *pipeline.GetValue(), Groups( width ),
                                                       Groups( height ), 1 );
                 } );
        };
        addFilter( kFilterXPassName, raw, half, ShaderPush::SunVisibilityFilter{ .Axis = { 1, 0 } } );
        addFilter( kFilterYPassName, half, result, ShaderPush::SunVisibilityFilter{ .Axis = { 0, 1 } } );
        return Common::MakeSuccess( result );
    }
} // namespace Desert::Graphic
