#include "TemporalAA.hpp"

#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/PostProcessing/AutoExposureRules.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Shader/ShaderService.hpp>

#include <cstddef>
#include <format>
#include <span>
#include <string>

namespace
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct TemporalAAShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, SceneDepthTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, VelocityTexture );
        DESERT_SHADER_PARAMETER( Texture, PreviousResolvedColorTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, HistoryOutTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, ResolvedColorTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, TemporalAABuffer );
        DESERT_SHADER_PARAMETER( Texture, ResponsiveAaTexture );
        DESERT_SHADER_PARAMETER( Texture, ThinGeometryCoverageTexture );
        DESERT_SHADER_PARAMETER( Texture, PreviousFlickerEnvelopeTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, FlickerEnvelopeOutTexture );
        DESERT_SHADER_PARAMETER( Texture, PreviousCycleAccumTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, CycleAccumOutTexture );
        DESERT_SHADER_PARAMETER( Texture, PreviousCycleTravelTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, CycleTravelOutTexture );
    };
} // namespace

namespace Desert::Graphic
{
    namespace
    {
        constexpr uint32_t    kTaaGroupSize    = 8; // TemporalAA.shader LocalSize(8, 8, 1)
        constexpr const char* kShaderName      = "TemporalAA";
        constexpr const char* kHistoryName     = "TAA.History";
        constexpr const char* kPreviousName    = "TAA.History.Previous";
        constexpr const char* kTaaOutputName   = "TAA.Output";
        constexpr const char* kParamsName      = "TAA.Params";
        constexpr auto        kHistoryFormat   = Core::Formats::ImageFormat::RGBA16F;
        // The anti-flicker envelope (TemporalAA.shader 4b, Common/TemporalAntiFlicker.glslh THE CYCLE ENVELOPE): x, y
        // the luma box's min / max over the last closed temporal cycle, z, w over the open one; the second history.
        constexpr const char* kEnvelopeName         = "TAA.FlickerEnvelope";
        constexpr const char* kEnvelopePreviousName = "TAA.FlickerEnvelope.Previous";
        constexpr auto        kEnvelopeFormat       = Core::Formats::ImageFormat::RGBA16F;
        // The cycle accumulator (TemporalAA.shader step 7): rgb the weighted sum of the filtered frames of the open
        // cycle, a the sum of their weights (< 0: the cycle was broken); the third history.
        constexpr const char* kCycleName            = "TAA.CycleAccum";
        constexpr const char* kCyclePreviousName    = "TAA.CycleAccum.Previous";
        constexpr auto        kCycleFormat          = Core::Formats::ImageFormat::RGBA16F;
        // The travel of the luma box (Common/TemporalAntiFlicker.glslh THE STORED TRAVEL): x over the last closed
        // temporal cycle, which the rest test of step 7 reads, y over the open one so far; the fourth history.
        constexpr const char* kTravelName           = "TAA.CycleTravel";
        constexpr const char* kTravelPreviousName   = "TAA.CycleTravel.Previous";
        constexpr auto        kTravelFormat         = Core::Formats::ImageFormat::RG16F;
        constexpr std::size_t kTaaColorHistory         = 0; // HistoryDescs order
        constexpr std::size_t kEnvelopeHistory      = 1;
        constexpr std::size_t kCycleHistory         = 2;
        constexpr std::size_t kTravelHistory        = 3;
        constexpr std::size_t kTaaHistoryCount         = 4;
        constexpr uint32_t    kQualityVariants = 3; // TemporalAAQuality Low / Medium / High

        uint32_t TaaGroupCount( uint32_t size )
        {
            return ( size + kTaaGroupSize - 1 ) / kTaaGroupSize;
        }

        bool IsTemporalSplit( const ResolutionSplit& split )
        {
            return split.Render.Width > 0 && split.Render.Height > 0 && split.Output.Width > 0 &&
                   split.Output.Height > 0;
        }
    } // namespace

    const std::shared_ptr<const RDG::ShaderBindingLayout>& TemporalAALayout()
    {
        using Kind = RDG::ShaderResourceKind;
        static const std::shared_ptr<const RDG::ShaderBindingLayout> layout =
             RDG::MakeIndexedLayout(
                  RDG::ShaderBindingLayout{ .ShaderName        = kShaderName,
                                            .Slots             = { { "SceneColorTexture", Kind::Texture },
                                                                   { "SceneDepthTexture", Kind::Texture },
                                                                   { "VelocityTexture", Kind::Texture },
                                                                   { "PreviousResolvedColorTexture", Kind::Texture },
                                                                   { "LinearClampSampler", Kind::Sampler },
                                                                   { "PointClampSampler", Kind::Sampler },
                                                                   { "HistoryOutTexture", Kind::StorageTexture },
                                                                   { "ResolvedColorTexture", Kind::StorageTexture },
                                                                   { "TemporalAABuffer", Kind::StorageBuffer },
                                                                   { "ResponsiveAaTexture", Kind::Texture },
                                                                   { "ThinGeometryCoverageTexture", Kind::Texture },
                                                                   { "PreviousFlickerEnvelopeTexture", Kind::Texture },
                                                                   { "FlickerEnvelopeOutTexture", Kind::StorageTexture },
                                                                   { "PreviousCycleAccumTexture", Kind::Texture },
                                                                   { "CycleAccumOutTexture", Kind::StorageTexture },
                                                                   { "PreviousCycleTravelTexture", Kind::Texture },
                                                                   { "CycleTravelOutTexture", Kind::StorageTexture } },
                                            .PushConstantBytes = 0 } );
        return layout;
    }

    TemporalAAParams MakeTemporalAAParams( const ViewFrame& frame, RDG::Extent3D output )
    {
        TemporalAAParams params;
        params.InvViewProjection  = frame.InvViewProjection;
        params.PrevViewProjection = frame.PrevViewProjection;
        params.RenderSize         = glm::vec2( static_cast<float>( frame.Split.Render.Width ),
                                               static_cast<float>( frame.Split.Render.Height ) );
        params.OutputSize   = glm::vec2( static_cast<float>( output.Width ), static_cast<float>( output.Height ) );
        params.JitterUv     = frame.JitterNdc * glm::vec2( 0.5f, -0.5f ); // Velocity.hpp: uv = ndc * (0.5, -0.5)
        params.HistoryValid = frame.HistoryValid() ? 1.0f : 0.0f;
        params.HistoryPreExposureCorrection = frame.PreExposure / frame.PrevPreExposure;
        params.PreExposure                  = frame.PreExposure;
        // THE WEIGHTS' EXPOSURE is a constant, as UE TSR's HdrWeightY (TSRColorSpace.ush: Exposure = 1): the scene
        // colour is pre-exposed (key / adapted luminance, a power of two), so Luma x 1 / middle grey is the old
        // Luma / adapted luminance within 2^0.75. Never the adapted luminance itself: the auto exposure meters this
        // pass's output, and a weight reading it moves every cycle's closed mean with the cycle before it.
        params.WeightExposure               = 1.0f / kExposureMiddleGrey;
        // THE TEMPORAL CYCLE (ViewFrame::NoiseCycleLength, owned by SceneViewState): the jitter and every per-frame
        // noise repeat together every CycleLength frames, so the envelope spans one cycle and the accumulator closes
        // the exact mean of one. NoiseIndex is already periodic with it; the modulo keeps the phase in range when
        // the index stands frozen (FrameDeterminism::FrozenNoiseIndex). Never 0: TemporalCycleLength is at least
        // kTemporalCycleMinFrames, and so is the field's initialiser.
        const uint32_t cycleLength = frame.NoiseCycleLength;
        params.CycleLength         = static_cast<float>( cycleLength );
        params.CyclePhase          = static_cast<float>( frame.NoiseIndex % cycleLength );
        // The four histories are one TemporalHistory set, recreated and reset together (SceneViewState::BeginFrame):
        // the envelope, its travel and the accumulator are valid exactly when the colour history is (the shader
        // reads the travel under the envelope's FlickerHistoryValid: the two describe one cycle).
        params.FlickerHistoryValid = params.HistoryValid;
        params.CycleHistoryValid   = params.HistoryValid;
        return params;
    }

    TemporalAA::TemporalAA( TemporalMethod method ) : m_Method( method )
    {
    }

    TemporalAA::~TemporalAA() = default;

    std::string_view TemporalAA::DebugName() const
    {
        return m_Method == TemporalMethod::TAAU ? "TAAU" : "TAA";
    }

    bool TemporalAA::Supports( const ResolutionSplit& split ) const
    {
        using Common::Scalability::ScaleMode;
        if ( m_Method == TemporalMethod::TAAU )
            return split.Mode == ScaleMode::Upscale;
        return split.Mode == ScaleMode::Native || split.Mode == ScaleMode::Supersample;
    }

    RDG::Extent3D TemporalAA::ResolveExtent( const ResolutionSplit& split ) const
    {
        const ViewExtent& extent = m_Method == TemporalMethod::TAAU ? split.Output : split.Render;
        return RDG::Extent3D{ extent.Width, extent.Height, 1 };
    }

    std::vector<HistoryTextureDesc>
    TemporalAA::HistoryDescs( const ResolutionSplit& split,
                              const Common::Scalability::ResolvedQuality& /*quality*/ ) const
    {
        HistoryTextureDesc history;
        history.Desc.Size    = ResolveExtent( split );
        history.Desc.Format  = kHistoryFormat;
        history.Name         = kHistoryName;
        history.PreviousName = kPreviousName;

        HistoryTextureDesc envelope;
        envelope.Desc.Size    = history.Desc.Size;
        envelope.Desc.Format  = kEnvelopeFormat;
        envelope.Name         = kEnvelopeName;
        envelope.PreviousName = kEnvelopePreviousName;

        HistoryTextureDesc cycle;
        cycle.Desc.Size    = history.Desc.Size;
        cycle.Desc.Format  = kCycleFormat;
        cycle.Name         = kCycleName;
        cycle.PreviousName = kCyclePreviousName;

        HistoryTextureDesc travel;
        travel.Desc.Size    = history.Desc.Size;
        travel.Desc.Format  = kTravelFormat;
        travel.Name         = kTravelName;
        travel.PreviousName = kTravelPreviousName;

        std::vector<HistoryTextureDesc> descs( kTaaHistoryCount );
        descs[kTaaColorHistory]    = history;
        descs[kEnvelopeHistory] = envelope;
        descs[kCycleHistory]    = cycle;
        descs[kTravelHistory]   = travel;
        return descs;
    }

    Common::ResultStr<TemporalUpscalerOutputs> TemporalAA::AddPasses( RDG::Builder& graph, const ViewFrame& frame,
                                                                      const TemporalUpscalerInputs& inputs ) const
    {
        const std::string_view name    = DebugName();
        const auto             missing = [&]( const char* what ) -> Common::ResultStr<TemporalUpscalerOutputs>
        {
            return Common::MakeFormattedError<TemporalUpscalerOutputs>(
                 "{}", std::format( "{}: the input {} is not a texture of this graph", name, what ) );
        };
        if ( !inputs.SceneColor.IsValid() )
            return missing( "SceneColor" );
        if ( !inputs.SceneDepth.IsValid() )
            return missing( "SceneDepth" );
        if ( !inputs.Velocity.IsValid() )
            return missing( "Velocity" );
        if ( !inputs.ResponsiveAA.IsValid() )
            return missing( "ResponsiveAA" );
        if ( !inputs.ThinGeometryCoverage.IsValid() )
            return missing( "ThinGeometryCoverage" );
        if ( inputs.History.size() != kTaaHistoryCount )
            return Common::MakeFormattedError<TemporalUpscalerOutputs>(
                 "{}", std::format( "{}: {} histories given, HistoryDescs declares {}", name, inputs.History.size(),
                                    kTaaHistoryCount ) );
        const HistoryRefs history = inputs.History[kTaaColorHistory];
        if ( !history.Previous.IsValid() || !history.Current.IsValid() )
            return missing( !history.Previous.IsValid() ? kPreviousName : kHistoryName );
        const HistoryRefs envelope = inputs.History[kEnvelopeHistory];
        if ( !envelope.Previous.IsValid() || !envelope.Current.IsValid() )
            return missing( !envelope.Previous.IsValid() ? kEnvelopePreviousName : kEnvelopeName );
        const HistoryRefs cycle = inputs.History[kCycleHistory];
        if ( !cycle.Previous.IsValid() || !cycle.Current.IsValid() )
            return missing( !cycle.Previous.IsValid() ? kCyclePreviousName : kCycleName );
        const HistoryRefs travel = inputs.History[kTravelHistory];
        if ( !travel.Previous.IsValid() || !travel.Current.IsValid() )
            return missing( !travel.Previous.IsValid() ? kTravelPreviousName : kTravelName );
        if ( !Supports( frame.Split ) || !IsTemporalSplit( frame.Split ) )
            return Common::MakeFormattedError<TemporalUpscalerOutputs>(
                 "{}", std::format( "{}: cannot resolve the split {}x{} -> {}x{} ({} %)", name,
                                    frame.Split.Render.Width, frame.Split.Render.Height, frame.Split.Output.Width,
                                    frame.Split.Output.Height, frame.Split.RenderScalePercent ) );

        const RDG::Extent3D extent = ResolveExtent( frame.Split );
        RDG::TextureDesc    outputDesc;
        outputDesc.Size              = extent;
        outputDesc.Format            = kHistoryFormat;
        const RDG::TextureRef output = graph.CreateTexture( outputDesc, kTaaOutputName );

        const TemporalAAParams params = MakeTemporalAAParams( frame, extent );
        const RDG::BufferRef   buffer =
             graph.CreateBuffer( RDG::BufferDesc{ sizeof( TemporalAAParams ) }, kParamsName );
        graph.QueueBufferUpload( buffer, std::as_bytes( std::span( &params, 1 ) ) );

        const TemporalAAQuality quality = frame.Quality;
        graph.AddPass(
             kShaderName, RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass )
             {
                 // Every texture is read at texel centres or filtered inside the shader; the linear sampler on
                 // the history is its bilinear fetch (Low / Medium) and the Catmull-Rom taps (High).
                 pass.Bindings( TemporalAALayout(), RDG::NoOtherRouteFill() )
                      .Texture( TemporalAAShaderParameters::SceneColorTexture, inputs.SceneColor,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( TemporalAAShaderParameters::LinearClampSampler, RDG::SamplerDesc::LinearClamp() )
                      .Texture( TemporalAAShaderParameters::SceneDepthTexture, inputs.SceneDepth,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Sampler( TemporalAAShaderParameters::PointClampSampler, RDG::SamplerDesc::PointClamp() )
                      .Texture( TemporalAAShaderParameters::VelocityTexture, inputs.Velocity,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( TemporalAAShaderParameters::PreviousResolvedColorTexture, history.Previous,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Storage( TemporalAAShaderParameters::HistoryOutTexture, history.Current,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TemporalAAShaderParameters::ResolvedColorTexture, output,
                                RDG::Access::StorageWrite, 0 )
                      .Storage( TemporalAAShaderParameters::TemporalAABuffer, buffer, RDG::Access::StorageRead )
                      .Texture( TemporalAAShaderParameters::ResponsiveAaTexture, inputs.ResponsiveAA,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( TemporalAAShaderParameters::ThinGeometryCoverageTexture, inputs.ThinGeometryCoverage,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Texture( TemporalAAShaderParameters::PreviousFlickerEnvelopeTexture, envelope.Previous,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Storage( TemporalAAShaderParameters::FlickerEnvelopeOutTexture, envelope.Current,
                                RDG::Access::StorageWrite, 0 )
                      .Texture( TemporalAAShaderParameters::PreviousCycleAccumTexture, cycle.Previous,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Storage( TemporalAAShaderParameters::CycleAccumOutTexture, cycle.Current,
                                RDG::Access::StorageWrite, 0 )
                      .Texture( TemporalAAShaderParameters::PreviousCycleTravelTexture, travel.Previous,
                                RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                      .Storage( TemporalAAShaderParameters::CycleTravelOutTexture, travel.Current,
                                RDG::Access::StorageWrite, 0 );
             },
             [this, quality, extent]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 std::string                            error;
                 const std::shared_ptr<ComputePipeline> pipeline = PipelineFor( quality, error );
                 if ( !pipeline )
                     return Common::MakeError( error );
                 const RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                 return Renderer::GetInstance().DispatchCompute(
                      bindings, *pipeline, TaaGroupCount( extent.Width ), TaaGroupCount( extent.Height ), 1 );
             } );

        return Common::MakeSuccess( TemporalUpscalerOutputs{ .SceneColor = output } );
    }

    Core::ShaderVariant TemporalAA::QualityVariant( const uint32_t quality )
    {
        return Core::ShaderVariant{ .Defines = { std::format( "TAA_QUALITY={}", quality ) }, .ShippedByCook = true };
    }

    std::vector<Core::CookedProgramVariant> TemporalAA::ProgramVariants()
    {
        std::vector<Core::CookedProgramVariant> variants;
        for ( uint32_t quality = 0; quality < kQualityVariants; ++quality )
            variants.push_back( { kShaderName, QualityVariant( quality ) } );
        return variants;
    }

    std::shared_ptr<ComputePipeline> TemporalAA::PipelineFor( TemporalAAQuality quality, std::string& error ) const
    {
        const auto index = static_cast<uint32_t>( quality );
        if ( index >= kQualityVariants )
        {
            error = std::format( "{}: TemporalAAQuality {} has no shader variant", DebugName(), index );
            return nullptr;
        }

        const std::lock_guard lock( m_PipelineMutex );
        if ( m_Pipelines[index] )
            return m_Pipelines[index];

        const std::string       define  = std::format( "TAA_QUALITY={}", index );
        Runtime::ShaderService* service = Runtime::ResourceRegistry::GetShaderService();
        if ( !service )
        {
            error = std::format( "{}: no shader service to compile '{}' ({})", DebugName(), kShaderName, define );
            return nullptr;
        }
        auto acquired = service->AcquireVariant( kShaderName, QualityVariant( index ) );
        if ( !acquired )
        {
            error = std::format( "{}: the shader '{}' ({}) was refused: {}", DebugName(), kShaderName, define,
                                 acquired.GetError() );
            return nullptr;
        }
        const std::shared_ptr<Shader> shader       = acquired.ExtractValue();
        const std::string pipelineName = std::format( "{} ({})", kShaderName, define );
        const auto        built = ComputePipeline::Create( { .Shader = shader, .DebugName = pipelineName } );
        if ( !built )
        {
            error =
                 std::format( "{}: pipeline '{}' ({}): {}", DebugName(), kShaderName, define, built.GetError() );
            return nullptr;
        }
        m_Pipelines[index] = built.GetValue();
        return m_Pipelines[index];
    }
} // namespace Desert::Graphic
