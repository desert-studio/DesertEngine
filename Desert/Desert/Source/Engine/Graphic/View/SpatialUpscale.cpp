#include "SpatialUpscale.hpp"

#include <Common/Core/Math/Rounding.hpp>
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/View/LazyComputePipeline.hpp>

#include <format>

namespace
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SpatialUpscaleShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, SourceColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, DestinationColorTexture );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct SpatialUpscaleSharpenShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, SourceColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, DestinationColorTexture );
    };
} // namespace

namespace Desert::Graphic
{
    namespace
    {
        constexpr uint32_t    kUpscaleGroupSize         = 8; // both shaders: LocalSize(8, 8, 1)
        constexpr const char* kSpatialUpscaleShaderName = "SpatialUpscale";
        constexpr const char* kSharpenShaderName        = "Sharpen";
        // Where both programs are expected (the error of an unregistered one names it).
        constexpr const char* kSpatialUpscaleShaderFile =
             "Editor/Resources/Shaders/Programs/TemporalAA/SpatialUpscale.shader";
        constexpr const char* kSharpenShaderFile = "Editor/Resources/Shaders/Programs/TemporalAA/Sharpen.shader";
    } // namespace

    bool IsSpatialUpscale( const ViewFrame& frame )
    {
        return frame.Split.Mode == Common::Scalability::ScaleMode::Upscale && frame.Method == TemporalMethod::None;
    }

    bool SharpenRuns( const ViewFrame& frame, const int sharpnessPercent )
    {
        return sharpnessPercent > 0 && ( frame.Method != TemporalMethod::None || IsSpatialUpscale( frame ) );
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& SpatialUpscaleLayout()
    {
        using Kind = RDG::ShaderResourceKind;
        static const std::shared_ptr<const RDG::ShaderBindingLayout> layout =
             RDG::MakeIndexedLayout( RDG::ShaderBindingLayout{
                  .ShaderName        = kSpatialUpscaleShaderName,
                  .Slots             = { { "SourceColorTexture", Kind::Texture },
                                         { "PointClampSampler", Kind::Sampler },
                                         { "DestinationColorTexture", Kind::StorageTexture } },
                  .PushConstantBytes = ShaderPush::BlockSize::Of<ShaderPush::SpatialUpscale>().Bytes() } );
        return layout;
    }

    const std::shared_ptr<const RDG::ShaderBindingLayout>& SharpenLayout()
    {
        using Kind = RDG::ShaderResourceKind;
        static const std::shared_ptr<const RDG::ShaderBindingLayout> layout =
             RDG::MakeIndexedLayout( RDG::ShaderBindingLayout{
                  .ShaderName        = kSharpenShaderName,
                  .Slots             = { { "SourceColorTexture", Kind::Texture },
                                         { "PointClampSampler", Kind::Sampler },
                                         { "DestinationColorTexture", Kind::StorageTexture } },
                  .PushConstantBytes = ShaderPush::BlockSize::Of<ShaderPush::Sharpen>().Bytes() } );
        return layout;
    }

    struct SpatialUpscale::PipelineHolder : LazyComputePipeline
    {
        using LazyComputePipeline::LazyComputePipeline;
    };

    struct Sharpen::PipelineHolder : LazyComputePipeline
    {
        using LazyComputePipeline::LazyComputePipeline;
    };

    SpatialUpscale::SpatialUpscale()
         : m_Pipeline( std::make_unique<PipelineHolder>( kSpatialUpscaleShaderName, kSpatialUpscaleShaderFile ) )
    {
    }

    SpatialUpscale::~SpatialUpscale() = default;

    Common::ResultStr<RDG::TextureRef> SpatialUpscale::AddPasses( RDG::Builder& graph, const ViewFrame& frame,
                                                                  RDG::TextureRef sceneColor ) const
    {
        const ResolutionSplit& split = frame.Split;
        if ( !sceneColor.IsValid() )
            return Common::MakeFormattedError<RDG::TextureRef>(
                 "{}", "SpatialUpscale: the input SceneColor is not a texture of this graph" );
        if ( !IsSpatialUpscale( frame ) || split.Render.Width == 0 || split.Render.Height == 0 ||
             split.Output.Width == 0 || split.Output.Height == 0 )
            return Common::MakeFormattedError<RDG::TextureRef>(
                 "{}",
                 std::format( "SpatialUpscale: the split {}x{} -> {}x{} ({} %) under temporal method {} is "
                              "not a spatial upscale",
                              split.Render.Width, split.Render.Height, split.Output.Width, split.Output.Height,
                              split.RenderScalePercent, static_cast<int>( frame.Method ) ) );

        RDG::TextureDesc desc;
        desc.Size                       = RDG::Extent3D{ split.Output.Width, split.Output.Height, 1 };
        desc.Format                     = Core::Formats::ImageFormat::RGBA16F;
        const RDG::TextureRef    output = graph.CreateTexture( desc, "SpatialUpscale.Output" );
        const ShaderPush::SpatialUpscale push{ .SourceWidth       = static_cast<int32_t>( split.Render.Width ),
                                               .SourceHeight      = static_cast<int32_t>( split.Render.Height ),
                                               .DestinationWidth  = static_cast<int32_t>( split.Output.Width ),
                                               .DestinationHeight = static_cast<int32_t>( split.Output.Height ) };
        PipelineHolder*                  holder = m_Pipeline.get();
        graph.AddPass(
             "SpatialUpscale", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 // texelFetch only: the EASU lobes are the filter, the sampler filters nothing.
                 pass.Bindings( SpatialUpscaleLayout(), RDG::NoOtherRouteFill() )
                      .Texture( SpatialUpscaleShaderParameters::SourceColorTexture, sceneColor,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( SpatialUpscaleShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                      .Storage( SpatialUpscaleShaderParameters::DestinationColorTexture, output,
                                RDG::Access::StorageWrite, 0 )
                      .PushConstants<ShaderPush::SpatialUpscale>();
             },
             [holder, push]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 const auto pipeline = holder->Get();
                 if ( !pipeline )
                     return Common::MakeFormattedError( "SpatialUpscale: {}", pipeline.GetError() );
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( push );
                 return Renderer::GetInstance().DispatchCompute(
                      bindings, *pipeline.GetValue(),
                      Common::Math::DivideRoundUp( static_cast<uint32_t>( push.DestinationWidth ), kUpscaleGroupSize ),
                      Common::Math::DivideRoundUp( static_cast<uint32_t>( push.DestinationHeight ), kUpscaleGroupSize ), 1 );
             } );
        return Common::MakeSuccess( output );
    }

    Sharpen::Sharpen() : m_Pipeline( std::make_unique<PipelineHolder>( kSharpenShaderName, kSharpenShaderFile ) )
    {
    }

    Sharpen::~Sharpen() = default;

    Common::ResultStr<RDG::TextureRef> Sharpen::AddPasses( RDG::Builder& graph, const ViewFrame& frame,
                                                           RDG::TextureRef color,
                                                           const int       sharpnessPercent ) const
    {
        if ( !color.IsValid() )
            return Common::MakeFormattedError<RDG::TextureRef>(
                 "{}", "Sharpen: the input colour is not a texture of this graph" );
        if ( !SharpenRuns( frame, sharpnessPercent ) || sharpnessPercent > 100 )
            return Common::MakeFormattedError<RDG::TextureRef>(
                 "{}", std::format( "Sharpen: sharpness {} on a frame with temporal method {} at {} % has nothing "
                                    "to sharpen (0 adds no node; 1-100 follow a resolve)",
                                    sharpnessPercent, static_cast<int>( frame.Method ),
                                    frame.Split.RenderScalePercent ) );
        const auto inputDesc = graph.GetTextureDesc( color );
        if ( !inputDesc )
            return Common::MakeFormattedError<RDG::TextureRef>( "Sharpen: {}", inputDesc.GetError() );

        RDG::TextureDesc desc;
        desc.Size                    = inputDesc.GetValue().Size;
        desc.Format                  = Core::Formats::ImageFormat::RGBA16F;
        const RDG::TextureRef output = graph.CreateTexture( desc, "Sharpen.Output" );
        // Amount = Resolution.Sharpness / 100, the RCAS lobe scale in [0, 1].
        const ShaderPush::Sharpen push{ .Width  = static_cast<int32_t>( desc.Size.Width ),
                                        .Height = static_cast<int32_t>( desc.Size.Height ),
                                        .Amount = static_cast<float>( sharpnessPercent ) / 100.0f };
        PipelineHolder*           holder = m_Pipeline.get();
        graph.AddPass(
             "Sharpen", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 pass.Bindings( SharpenLayout(), RDG::NoOtherRouteFill() )
                      .Texture( SpatialUpscaleSharpenShaderParameters::SourceColorTexture, color,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( SpatialUpscaleSharpenShaderParameters::PointClampSampler,
                                RDG::SamplerDesc::PointClamp() )
                      .Storage( SpatialUpscaleSharpenShaderParameters::DestinationColorTexture, output,
                                RDG::Access::StorageWrite, 0 )
                      .PushConstants<ShaderPush::Sharpen>();
             },
             [holder, push]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 const auto pipeline = holder->Get();
                 if ( !pipeline )
                     return Common::MakeFormattedError( "Sharpen: {}", pipeline.GetError() );
                 RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 bindings.PushConstants( push );
                 return Renderer::GetInstance().DispatchCompute(
                      bindings, *pipeline.GetValue(),
                      Common::Math::DivideRoundUp( static_cast<uint32_t>( push.Width ), kUpscaleGroupSize ),
                      Common::Math::DivideRoundUp( static_cast<uint32_t>( push.Height ), kUpscaleGroupSize ), 1 );
             } );
        return Common::MakeSuccess( output );
    }
} // namespace Desert::Graphic
