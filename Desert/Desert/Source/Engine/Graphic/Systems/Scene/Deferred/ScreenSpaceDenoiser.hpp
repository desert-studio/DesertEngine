#pragma once

#include <Common/Core/Profiler.hpp>
#include <Engine/Core/Formats/ImageFormat.hpp>
#include <Engine/Generated/ShaderPushConstants.gen.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>

#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/View/PassHistory.hpp>
#include <Engine/Graphic/View/ViewFrame.hpp>
#include <Engine/Runtime/ResourceRegistry.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <Engine/Runtime/Services/Shader/ShaderLookup.hpp>

namespace Desert::Graphic::System
{
    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct ScreenSpaceDenoiserReconstructShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, GBufferNormalTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, SsrTraceTexture );
        DESERT_SHADER_PARAMETER( Texture, TraceRayTexture );
        DESERT_SHADER_PARAMETER( Texture, TileMaskTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, ReconstructedSignalTexture );
        DESERT_SHADER_PARAMETER( UniformBuffer, DenoiserViewUB );
        DESERT_SHADER_PARAMETER( Texture, RawSignalTexture );
        DESERT_SHADER_PARAMETER( Texture, ClosestOccluderTexture );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct ScreenSpaceDenoiserTemporalShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, GBufferNormalTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, ReconstructedSignalTexture );
        DESERT_SHADER_PARAMETER( Texture, SsrTraceTexture );
        DESERT_SHADER_PARAMETER( Texture, TraceRayTexture );
        DESERT_SHADER_PARAMETER( Texture, AccumulatedSignalTexture );
        DESERT_SHADER_PARAMETER( Texture, HistoryCountTexture );
        DESERT_SHADER_PARAMETER( Texture, HistoryMomentsTexture );
        DESERT_SHADER_PARAMETER( Texture, VelocityTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryCountTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, NewHistoryMomentsTexture );
        DESERT_SHADER_PARAMETER( UniformBuffer, DenoiserViewUB );
        DESERT_SHADER_PARAMETER( Texture, CycleSumHistory );
        DESERT_SHADER_PARAMETER( Texture, CycleRangeHistory );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleSum );
        DESERT_SHADER_PARAMETER( StorageTexture, NewCycleRange );
    };

    // The slot names this pass binds, spelled once (RDGShaderParameters.hpp).
    struct ScreenSpaceDenoiserConvolutionShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, GBufferNormalTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( Texture, GBufferDepthTexture );
        DESERT_SHADER_PARAMETER( Texture, AccumulatedSignalTexture );
        DESERT_SHADER_PARAMETER( Texture, HistoryCountTexture );
        DESERT_SHADER_PARAMETER( Texture, HistoryMomentsTexture );
        DESERT_SHADER_PARAMETER( StorageTexture, DenoisedSignalTexture );
        DESERT_SHADER_PARAMETER( UniformBuffer, DenoiserViewUB );
    };

    // Which signal a denoiser instance serves (the shaders' kSSDSignal*, Common/ScreenSpaceDenoise.glslh).
    enum class DenoiserSignal : uint8_t
    {
        Reflections      = 0, // SSR (and, later, ray-traced reflections): specular, lobe-aware
        DiffuseIndirect  = 1, // RSM-GI (and, later, SSGI / ray-traced GI): diffuse, normal-aware
        ShadowVisibility = 2, // a light's penumbra mask (ray-traced sun shadow): penumbra-sized, normal-aware
        DirectSpecular   = 3, // MegaLights' specular direct light: lobe-aware, reprojected through the surface
    };

    // The view's scene textures every pass of the denoiser compares its taps with (graph textures of the frame).
    struct DenoiserSceneTextures
    {
        RDG::TextureRef GBufferNormal; // rgb = world normal, a = roughness
        RDG::TextureRef GBufferDepth;  // device depth: world positions are reconstructed from it
        RDG::TextureRef Velocity;      // the view's velocity (FrameTransients::Velocity)
        RDG::TextureRef Black;         // the system black texture (a history that does not exist yet)
    };

    // What SSR hands the reflections denoiser (UE IScreenSpaceDenoiser::FReflectionsInputs): its trace (full or
    // half resolution), the trace texels' hit points + pdfs, the tile mask, and the seed of the 2x2 block rotation
    // a half-resolution trace used this frame (the reconstruction finds each texel's source pixel from it).
    struct ReflectionsDenoiserInputs
    {
        RDG::TextureRef Trace;
        RDG::TextureRef TraceRay;
        RDG::TextureRef TileMask;
        uint32_t        TraceSeed = 0;
        // The reconstruction's kernel, trace texels per side from the centre (Scalability
        // Reflections.DenoiserRadius; UE r.Reflections.Denoiser.ReconstructionSamples). 2 = 5x5.
        uint32_t ReconstructionRadius = 2;
        // The trace's pixels per side per texel (SSRRenderer::TraceTargets::DownsampleFactor, Scalability
        // Reflections.DownsampleFactor): 1 = every pixel traced; 2 = one pixel of each 2x2 block, rotated by
        // TraceSeed.
        uint32_t DownsampleFactor = 2;
        // The trace's gate (SSRRenderer::TraceSettings::RoughSpecularFromGI): the composite answers the lobe past
        // MaxRoughnessToTrace with the traced GI's rough specular, so a pixel that rough has no reflection signal
        // (Common/SSRGate.glslh TracedReflectionsPixelTraces) - the reconstruction, the temporal accumulation and the
        // convolution skip it as the trace did (UE: the reflection passes run on the traced tiles' texels only).
        bool RoughSpecularFromGI = false;
    };

    // What a diffuse-indirect signal's alpha means - one meaning per producer, stated with its inputs, so the
    // reconstruction and the convolution treat it the same way end to end (the temporal accumulation is linear in
    // both).
    enum class DiffuseIndirectAlpha : uint8_t
    {
        // RSM-GI, MegaLights: a = the share of the pixel the producer answered. rgb is weighed by it through the
        // denoiser (premultiplied: a tap that did not answer adds nothing), the output is straight (rgb, a).
        AnsweredShare = 0,
        // SSGI (UE ScreenSpaceDiffuseIndirect's AmbientOcclusion): rgb answers the whole pixel; a = the share of
        // the traced hemisphere's rays that met no surface (1 = the sky is seen unoccluded), filtered as a signal
        // of its own beside rgb. The composite occludes the sky light with it (DeferredLighting.shader GI mode 1).
        SkyVisibility = 1,
    };

    // A denoiser's slots in one graph: the premultiplied accumulation, its sample count with its view depth, and
    // its luminance moments (the Black texture for a signal that keeps none, ScreenSpaceDenoiser::KeepsMoments).
    // Readable: the previous frame of this view wrote them at this size; otherwise all three are Black.
    // CycleSum / CycleRange: the rest cycle's images (SSDTemporalAccumulation.shader 5); CycleReadable: the
    // previous frame wrote them under this frame's rest cycle at the phase before this one (RestCycleOf);
    // otherwise both are Black and the temporal pass reads neither.
    struct DenoiserHistory
    {
        RDG::TextureRef Accumulation;
        RDG::TextureRef SampleCount;
        RDG::TextureRef Moments;
        RDG::TextureRef CycleSum;
        RDG::TextureRef CycleRange;
        bool            Readable      = false;
        bool            CycleReadable = false;
    };

    // What a diffuse-indirect producer hands the denoiser (UE FDiffuseIndirectInputs): its full-resolution
    // estimate, rgb = light, a = per Alpha - RSM-GI's bounce light, MegaLights' demodulated local light (the share
    // they answered), SSGI's screen bounce (the sky's visibility).
    struct DiffuseIndirectDenoiserInputs
    {
        RDG::TextureRef Signal;
        // The reconstruction's kernel, taps per side from the centre (UE r.*.Denoiser.ReconstructionSamples;
        // MegaLights: Scalability Shadows.MegaLightsDenoiserRadius). 2 = 5x5.
        uint32_t ReconstructionRadius = 2;
        // What Signal's a means.
        DiffuseIndirectAlpha Alpha = DiffuseIndirectAlpha::AnsweredShare;
        // The history a producer took of this graph itself (AcquireHistory); none = the denoiser takes it.
        std::optional<DenoiserHistory> History;
    };

    // What MegaLights hands the denoiser's specular signal (UE MegaLights denoises its specular lighting apart
    // from the diffuse): its full-resolution demodulated specular light, rgb = light, a = 1 where it answered. The
    // diffuse half goes through DiffuseIndirectDenoiserInputs, so a glossy highlight never gets the diffuse
    // kernel.
    struct DirectSpecularDenoiserInputs
    {
        RDG::TextureRef Signal;
        // The reconstruction's kernel, taps per side from the centre (Shadows.MegaLightsDenoiserRadius), shrunk
        // further by each pixel's specular lobe (SSDReconstructDirectSpecular.shader). 2 = 5x5.
        uint32_t ReconstructionRadius = 2;
    };

    // UE FShadowVisibilityInputs: a penumbra mask and the closest occluder distance, whatever produced them (no
    // ray-tracing type here). Mask: r = visibility estimate (0 shadowed .. 1 lit); ClosestOccluder: r = the
    // distance to the closest occluder hit in cm, <= 0 where nothing was hit. The light's angular diameter sizes
    // the penumbra the reconstruction blurs over (occluder distance * tan(angle / 2)).
    struct ShadowVisibilityDenoiserInputs
    {
        RDG::TextureRef Mask;
        RDG::TextureRef ClosestOccluder;
        float           LightSourceAngleRadians = 0.0f;
        // A local light's emitter sphere (xyz position cm, w SourceRadius cm; w 0 = not a local light): its
        // angular size is per receiver, so the penumbra is sized from the pixel's distance to it
        // (occluder * R / (d - occluder), a sphere light's penumbra) in place of LightSourceAngleRadians.
        glm::vec4 LocalLight{ 0.0f };
        // The reconstruction's kernel, taps per side from the centre, spread over the penumbra (Scalability
        // Shadows.RayTracedDenoiserRadius; UE r.Shadow.Denoiser.ReconstructionSamples). 2 = 5x5.
        uint32_t ReconstructionRadius = 2;
    };

    // THE SCREEN-SPACE DENOISER (UE ScreenSpaceDenoiser.cpp / ScreenSpaceDenoise/*.usf): one denoiser for every
    // noisy screen-space signal - SSR's reflections and RSM-GI's diffuse light now, ray-traced reflections and GI
    // through the same two entry points later. Per frame, three compute passes:
    //  1) RECONSTRUCTION - per signal (SSDReconstructReflections / SSDReconstructDiffuse): the spatial
    //     reconstruction of the producer's raw samples at full resolution, every tap weighed by the bilateral
    //     weight of its surface against the pixel's (depth plane, normal, specular lobe).
    //  2) TEMPORAL ACCUMULATION (SSDTemporalAccumulation): the history reprojected (reflections through the
    //     reflected point) texel by texel off the same surface (view depth), rejected against the neighbourhood's
    //     variance, accumulated by sample count.
    //  3) HISTORY CONVOLUTION (SSDHistoryConvolution): a bilateral post filter whose radius shrinks with the
    //     pixel's sample count - the output.
    // The history (accumulation + sample count) is this object's, per view (each SceneRenderer's producer owns
    // one denoiser): two slots, one read and one written per frame, each a graph texture created once and
    // extracted (UE: the view state's FScreenSpaceDenoiserHistory), re-created when the view resizes. In a view
    // without a temporal method (View/ViewFrame.hpp RestCycleOf active) each slot also holds the rest cycle's sum
    // and ranges, with which the temporal pass holds a still pixel's closed cycle mean; in every other view it
    // holds none.
    class ScreenSpaceDenoiser
    {
    public:
        explicit ScreenSpaceDenoiser( const DenoiserSignal signal ) : m_Signal( signal )
        {
        }

        [[nodiscard]] Common::BoolResultStr Initialize()
        {
            const std::string reconstructName = ReconstructShaderName( m_Signal );
            m_ReconstructShader               = Runtime::FindShader( reconstructName );
            if ( !m_ReconstructShader )
                return Common::MakeError( std::format( "Denoiser: shader {} not found", reconstructName ) );
            const ComputePipelineSpecification reconstructSpec{ .Shader    = m_ReconstructShader,
                                                                .DebugName = reconstructName };
            const auto                         reconstruct = ComputePipeline::Create( reconstructSpec );
            if ( !reconstruct )
                return Common::MakeError( reconstruct.GetError() );
            m_ReconstructPipeline = reconstruct.GetValue();

            m_TemporalShader = Runtime::FindShader( "SSDTemporalAccumulation" );
            if ( !m_TemporalShader )
                return Common::MakeError( "Denoiser: shader SSDTemporalAccumulation not found" );
            const ComputePipelineSpecification temporalSpec{ .Shader    = m_TemporalShader,
                                                             .DebugName = "SSDTemporalAccumulation" };
            const auto                         temporal = ComputePipeline::Create( temporalSpec );
            if ( !temporal )
                return Common::MakeError( temporal.GetError() );
            m_TemporalPipeline = temporal.GetValue();

            m_ConvolutionShader = Runtime::FindShader( "SSDHistoryConvolution" );
            if ( !m_ConvolutionShader )
                return Common::MakeError( "Denoiser: shader SSDHistoryConvolution not found" );
            const ComputePipelineSpecification convolutionSpec{ .Shader    = m_ConvolutionShader,
                                                                .DebugName = "SSDHistoryConvolution" };
            const auto                         convolution = ComputePipeline::Create( convolutionSpec );
            if ( !convolution )
                return Common::MakeError( convolution.GetError() );
            m_ConvolutionPipeline = convolution.GetValue();
            return BOOLSUCCESS;
        }

        // FPS-SSR-FARFIELD: the reconstruction of the reflections and the temporal / convolution passes run on
        // the async pipe when @p async (UE: the Lumen reflections' denoiser on the pipe of their trace,
        // r.Lumen.Reflections.AsyncCompute) - for a producer whose trace is itself async and whose output is
        // read late (the front layer's reflections). Every input and output is a graph resource; the history
        // slots are extracted / registered externals, CONCURRENT across the families, released to the run at
        // its fork by the graph. Before the first graph.
        void RunOnAsyncCompute( const bool async )
        {
            m_PassFlags =
                 async ? RDG::PassFlags::Compute | RDG::PassFlags::AsyncCompute : RDG::PassFlags::Compute;
        }

        // The previous frame is a different world (scene replaced) or a different shot (camera cut): nothing
        // in the history may be reprojected into this frame.
        void InvalidateHistory()
        {
            for ( HistorySlot& slot : m_Slots )
                slot.Stamp.Invalidate();
        }

        // This frame's readable history in @p graph, for a producer that samples it before it denoises (MegaLights'
        // hash reprojection): taken once per graph, and handed back with the denoiser's inputs.
        [[nodiscard]] DenoiserHistory AcquireHistory( RDG::Builder& graph, const ViewFrame& frame,
                                                      const RDG::TextureRef black, const uint32_t width,
                                                      const uint32_t height )
        {
            HistorySlot& previous = m_Slots[m_Parity];
            // Decided at build time: the exec runs after the frame was built and must not consult a stamp a later
            // frame may have written.
            const bool readable = previous.Built && previous.Width == width && previous.Height == height &&
                                  previous.Stamp.ReadableIn( frame );
            if ( !readable )
                return { .Accumulation = black,
                         .SampleCount  = black,
                         .Moments      = black,
                         .CycleSum     = black,
                         .CycleRange   = black };
            const SlotTextures slot = AcquireSlot( graph, previous, width, height, SlotName( m_Parity ) );
            DenoiserHistory    history{ .Accumulation = slot.Accumulation,
                                        .SampleCount  = slot.SampleCount,
                                        .Moments      = KeepsMoments( m_Signal ) ? slot.Moments : black,
                                        .CycleSum     = black,
                                        .CycleRange   = black,
                                        .Readable     = true };
            // The cycle images hold the previous frame's cycle only when that frame kept this frame's cycle at the
            // phase before this one: a cycle switched on or off, or a phase that stands (FrameDeterminism::
            // FreezeSequences) or jumps, has none.
            const RestCycle cycle = RestCycleOf( frame );
            if ( cycle.Active() && previous.CycleBuilt && previous.Cycle.Length == cycle.Length &&
                 ( previous.Cycle.Phase + 1u ) % cycle.Length == cycle.Phase )
            {
                const std::string name = SlotName( m_Parity );
                history.CycleSum       = graph.RegisterExternal( previous.CycleSum, name + ".CycleSum" );
                history.CycleRange     = graph.RegisterExternal( previous.CycleRange, name + ".CycleRange" );
                history.CycleReadable  = true;
            }
            return history;
        }

        // UE IScreenSpaceDenoiser::DenoiseReflections. Adds the three passes to @p graph and returns the denoised
        // reflection (full resolution, straight rgb + coverage), a transient of this graph. Invalid: not
        // initialised.
        [[nodiscard]] RDG::TextureRef DenoiseReflections( RDG::Builder& graph, const ReflectionsDenoiserInputs& in,
                                                          const DenoiserSceneTextures& scene,
                                                          const ViewFrame& frame, const uint32_t width,
                                                          const uint32_t height )
        {
            if ( m_Signal != DenoiserSignal::Reflections || !m_ReconstructPipeline )
                return {};
            const RDG::BufferRef  uniforms = UploadViewUniforms( graph, frame );
            const RDG::TextureRef signal =
                 graph.CreateTexture( Desc( width, height, kSignalFormat ), "SSD.Signal" );
            graph.SetFaultDefault( signal, RDG::FaultDefault::Black );
            graph.AddPass(
                 "Denoise: Reflections Reconstruction", m_PassFlags,
                 [&]( RDG::PassBuilder& pass )
                 {
                     pass.Bindings( m_ReconstructLayout.Get( m_ReconstructShader ),
                                    Renderer::GetPipelineRouteFill( *m_ReconstructPipeline ) )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::GBufferNormalTexture,
                                    scene.GBufferNormal, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Sampler( ScreenSpaceDenoiserReconstructShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::GBufferDepthTexture,
                                    scene.GBufferDepth, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::SsrTraceTexture, in.Trace,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::Mip( 0 ) )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::TraceRayTexture, in.TraceRay,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::Mip( 0 ) )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::TileMaskTexture, in.TileMask,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::Mip( 0 ) )
                          .Storage( ScreenSpaceDenoiserReconstructShaderParameters::ReconstructedSignalTexture,
                                    signal, RDG::Access::StorageWrite )
                          .Uniform( ScreenSpaceDenoiserReconstructShaderParameters::DenoiserViewUB, uniforms )
                          .PushConstants<ShaderPush::SSDReconstructReflections>();
                 },
                 [this, seed = in.TraceSeed, radius = in.ReconstructionRadius, factor = in.DownsampleFactor,
                  gate = SignalGate( in.RoughSpecularFromGI ), width,
                  height]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     DESERT_PROFILE_PASS( "Denoise: Reflections Reconstruction" );
                     const ShaderPush::SSDReconstructReflections push{
                          .Params = glm::vec4( static_cast<float>( seed ), static_cast<float>( radius ),
                                               static_cast<float>( factor ), gate ) };
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     return Renderer::GetInstance().DispatchCompute( bindings, *m_ReconstructPipeline,
                                                                     Groups( width ), Groups( height ), 1 );
                 } );
            return AddTemporalAndConvolution( graph, signal, in.Trace, in.TraceRay, scene, frame, uniforms, width,
                                              height, MinSampleCountReflections( in.DownsampleFactor ),
                                              SignalGate( in.RoughSpecularFromGI ) );
        }

        // UE IScreenSpaceDenoiser::DenoiseDiffuseIndirect. As DenoiseReflections, for diffuse light (the history
        // is reprojected through the surface itself: no hit distance).
        [[nodiscard]] RDG::TextureRef DenoiseDiffuseIndirect( RDG::Builder&                        graph,
                                                              const DiffuseIndirectDenoiserInputs& in,
                                                              const DenoiserSceneTextures&         scene,
                                                              const ViewFrame& frame, const uint32_t width,
                                                              const uint32_t height )
        {
            if ( m_Signal != DenoiserSignal::DiffuseIndirect || !m_ReconstructPipeline )
                return {};
            return DenoiseSurfaceSignal<ShaderPush::SSDReconstructDiffuse>(
                 graph, in.Signal, in.ReconstructionRadius, in.Alpha, in.History, scene, frame, width, height,
                 "Denoise: Diffuse Reconstruction" );
        }

        // As DenoiseDiffuseIndirect, for MegaLights' specular direct light: the reconstruction and the history
        // convolution weigh each tap by the agreement of the specular lobes (UE BILATERAL_TOKOYASHI), the history
        // is reprojected through the surface (a light's highlight moves with it, not with a reflected point).
        [[nodiscard]] RDG::TextureRef DenoiseDirectSpecular( RDG::Builder&                       graph,
                                                             const DirectSpecularDenoiserInputs& in,
                                                             const DenoiserSceneTextures&        scene,
                                                             const ViewFrame& frame, const uint32_t width,
                                                             const uint32_t height )
        {
            if ( m_Signal != DenoiserSignal::DirectSpecular || !m_ReconstructPipeline )
                return {};
            return DenoiseSurfaceSignal<ShaderPush::SSDReconstructDirectSpecular>(
                 graph, in.Signal, in.ReconstructionRadius, DiffuseIndirectAlpha::AnsweredShare, std::nullopt,
                 scene, frame, width, height, "Denoise: Direct Specular Reconstruction" );
        }

    private:
        // The full-resolution surface signals (diffuse indirect, direct specular): one reconstruction pass of this
        // signal's program, then the shared temporal accumulation and history convolution. @p alpha: what the
        // input's a means (the direct specular signal's is the answered share). @p Push: the signal's program's
        // block (SSDReconstructDiffuse / SSDReconstructDirectSpecular, both a Reconstruction vec4).
        template <ShaderPush::Block Push>
        RDG::TextureRef DenoiseSurfaceSignal( RDG::Builder& graph, const RDG::TextureRef input,
                                              const uint32_t             reconstructionRadius,
                                              const DiffuseIndirectAlpha alpha,
                                              const std::optional<DenoiserHistory>& history,
                                              const DenoiserSceneTextures&          scene,
                                              const ViewFrame& frame, const uint32_t width, const uint32_t height,
                                              const std::string_view passName )
        {
            const RDG::BufferRef  uniforms = UploadViewUniforms( graph, frame );
            const RDG::TextureRef signal =
                 graph.CreateTexture( Desc( width, height, kSignalFormat ), "SSD.Signal" );
            graph.SetFaultDefault( signal, RDG::FaultDefault::Black );
            const float alphaIsSignal = alpha == DiffuseIndirectAlpha::SkyVisibility ? 1.0f : 0.0f;
            // x = the kernel's taps per side from the centre (SSDReconstructDiffuse /
            // SSDReconstructDirectSpecular), y = 1 when a is a signal of its own
            // (DiffuseIndirectAlpha::SkyVisibility: filtered straight beside rgb), 0 when it is the answered share
            // (rgb premultiplied by it).
            const Push push{ .Reconstruction = glm::vec4( static_cast<float>( std::max( reconstructionRadius, 1u ) ),
                                                          alphaIsSignal, 0.0f, 0.0f ) };
            graph.AddPass(
                 passName, RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     pass.Bindings( m_ReconstructLayout.Get( m_ReconstructShader ),
                                    Renderer::GetPipelineRouteFill( *m_ReconstructPipeline ) )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::GBufferNormalTexture,
                                    scene.GBufferNormal, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Sampler( ScreenSpaceDenoiserReconstructShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::GBufferDepthTexture,
                                    scene.GBufferDepth, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::RawSignalTexture, input,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Storage( ScreenSpaceDenoiserReconstructShaderParameters::ReconstructedSignalTexture,
                                    signal, RDG::Access::StorageWrite )
                          .Uniform( ScreenSpaceDenoiserReconstructShaderParameters::DenoiserViewUB, uniforms )
                          .template PushConstants<Push>();
                 },
                 [this, push, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     DESERT_PROFILE_PASS( "Denoise: Surface Reconstruction" );
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     return Renderer::GetInstance().DispatchCompute( bindings, *m_ReconstructPipeline,
                                                                     Groups( width ), Groups( height ), 1 );
                 } );
            return AddTemporalAndConvolution( graph, signal, scene.Black, scene.Black, scene, frame, uniforms,
                                              width, height, 1.0f, 0.0f, alphaIsSignal, history );
        }

    public:
        // UE IScreenSpaceDenoiser::DenoiseShadowVisibilityMasks. As DenoiseDiffuseIndirect, for a light's penumbra
        // mask: the reconstruction's kernel is the penumbra's width (closest occluder * tan(angle / 2)), the
        // history is reprojected through the surface. Returns the denoised visibility (r; rgb equal, a = 1). A
        // light of angle 0 casts a hard shadow from one ray per pixel - nothing stochastic to denoise: the mask
        // itself is returned and no pass is added. Invalid: not initialised for this signal.
        [[nodiscard]] RDG::TextureRef DenoiseShadowVisibility( RDG::Builder&                         graph,
                                                               const ShadowVisibilityDenoiserInputs& in,
                                                               const DenoiserSceneTextures&          scene,
                                                               const ViewFrame& frame, const uint32_t width,
                                                               const uint32_t height )
        {
            if ( m_Signal != DenoiserSignal::ShadowVisibility || !m_ReconstructPipeline )
                return {};
            if ( in.LightSourceAngleRadians <= 0.0f && in.LocalLight.w <= 0.0f )
                return in.Mask;
            const RDG::BufferRef  uniforms = UploadViewUniforms( graph, frame );
            const RDG::TextureRef signal =
                 graph.CreateTexture( Desc( width, height, kSignalFormat ), "SSD.Signal" );
            graph.SetFaultDefault( signal, RDG::FaultDefault::Black );
            // SSDReconstructShadowVisibility.shader's push: Params, LocalLightSphere.
            const ShaderPush::SSDReconstructShadowVisibility push{
                 .Params           = glm::vec4( std::tan( std::max( in.LightSourceAngleRadians, 0.0f ) * 0.5f ),
                                                static_cast<float>( in.ReconstructionRadius ), 0.0f, 0.0f ),
                 .LocalLightSphere = in.LocalLight };
            graph.AddPass(
                 "Denoise: Shadow Visibility Reconstruction", RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     pass.Bindings( m_ReconstructLayout.Get( m_ReconstructShader ),
                                    Renderer::GetPipelineRouteFill( *m_ReconstructPipeline ) )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::GBufferNormalTexture,
                                    scene.GBufferNormal, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Sampler( ScreenSpaceDenoiserReconstructShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::GBufferDepthTexture,
                                    scene.GBufferDepth, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::RawSignalTexture, in.Mask,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserReconstructShaderParameters::ClosestOccluderTexture,
                                    in.ClosestOccluder, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Storage( ScreenSpaceDenoiserReconstructShaderParameters::ReconstructedSignalTexture,
                                    signal, RDG::Access::StorageWrite )
                          .Uniform( ScreenSpaceDenoiserReconstructShaderParameters::DenoiserViewUB, uniforms )
                          .PushConstants<ShaderPush::SSDReconstructShadowVisibility>();
                 },
                 [this, push, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     DESERT_PROFILE_PASS( "Denoise: Shadow Visibility Reconstruction" );
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( push );
                     return Renderer::GetInstance().DispatchCompute( bindings, *m_ReconstructPipeline,
                                                                     Groups( width ), Groups( height ), 1 );
                 } );
            return AddTemporalAndConvolution( graph, signal, scene.Black, scene.Black, scene, frame, uniforms,
                                              width, height, 1.0f );
        }

        // The view-independent constants of a signal (UE's per-signal TARGETED_SAMPLE_COUNT): the most frames a
        // pixel's history may hold.
        static constexpr float kMaxSampleCountReflections     = 16.0f;
        static constexpr float kMaxSampleCountDiffuseIndirect = 32.0f;
        // UE's shadow-visibility history (TARGETED_SAMPLE_COUNT of the shadow mask): a penumbra follows its
        // occluder, so it holds fewer frames than bounce light.
        static constexpr float kMaxSampleCountShadowVisibility = 8.0f;
        // The fewest frames a reflection's lobe targets: a trace of one pixel per factor x factor block (one per
        // frame, rotating) gives a pixel its own sample once every factor^2 frames - 4 at half resolution, every
        // frame at full.
        [[nodiscard]] static constexpr float MinSampleCountReflections( const uint32_t downsampleFactor )
        {
            return static_cast<float>( downsampleFactor * downsampleFactor );
        }

        // The pixel gate the reflections' passes push (Common/ScreenSpaceDenoise.glslh SSDPixelHasSignal's
        // roughFromGI): 1 = the traced reflections' gate (ReflectionsDenoiserInputs::RoughSpecularFromGI), 0 = the
        // screen trace's. The other signals push 0.
        [[nodiscard]] static constexpr float SignalGate( const bool roughSpecularFromGI )
        {
            return roughSpecularFromGI ? 1.0f : 0.0f;
        }

        // Whether a signal keeps its luminance moments (SSDTemporalAccumulation.shader 4): the surface lights, whose
        // history convolution weighs its taps by their deviation. A reflection's history is reprojected through
        // the reflected point and a penumbra mask is its own edge: neither reads one.
        [[nodiscard]] static constexpr bool KeepsMoments( const DenoiserSignal signal )
        {
            return signal == DenoiserSignal::DiffuseIndirect || signal == DenoiserSignal::DirectSpecular;
        }

        // The formats of the denoiser's images (ViewMemory counts them).
        static constexpr Core::Formats::ImageFormat kSignalFormat      = ViewTargetFormats::kDenoiserSignal;
        static constexpr Core::Formats::ImageFormat kSampleCountFormat = ViewTargetFormats::kDenoiserSampleCount;
        static constexpr Core::Formats::ImageFormat kMomentsFormat     = ViewTargetFormats::kDenoiserMoments;
        // The rest cycle's images (SSDTemporalAccumulation.shader 5, rgba16f on the shader side): the sum of the
        // signal in the signal's own format, the four luminance bounds of the closed and the open cycle beside it.
        static constexpr Core::Formats::ImageFormat kCycleSumFormat   = ViewTargetFormats::kDenoiserSignal;
        static constexpr Core::Formats::ImageFormat kCycleRangeFormat = ViewTargetFormats::kDenoiserSignal;

        // The bytes a denoiser that keeps no moments (a light's penumbra mask) keeps between frames at this size:
        // both slots of the signal's history and of its sample count. What a light's history costs the video memory
        // (SceneRendererImpl::SelectLocalShadowHistories).
        [[nodiscard]] static uint64_t HistoryBytes( const uint32_t width, const uint32_t height )
        {
            return 2ull * width * height *
                   ( Core::Formats::GetBytesPerPixel( kSignalFormat ) +
                     Core::Formats::GetBytesPerPixel( kSampleCountFormat ) );
        }

        // The DenoiserViewUB block every pass declares (std140: three mat4), from the ViewFrame once per frame.
        struct ViewUniforms
        {
            glm::mat4 ViewProjection;
            glm::mat4 PrevViewProjection;
            glm::mat4 InvJitteredViewProjection;
        };

    private:
        // The reconstruction program of a signal (one per signal; the temporal and convolution passes are shared).
        static std::string ReconstructShaderName( const DenoiserSignal signal )
        {
            switch ( signal )
            {
                case DenoiserSignal::Reflections:
                    return "SSDReconstructReflections";
                case DenoiserSignal::DiffuseIndirect:
                    return "SSDReconstructDiffuse";
                case DenoiserSignal::ShadowVisibility:
                    return "SSDReconstructShadowVisibility";
                case DenoiserSignal::DirectSpecular:
                    return "SSDReconstructDirectSpecular";
            }
            return "SSDReconstructDiffuse"; // unreachable: the switch names every signal (-Wswitch)
        }

        // The graph name of a signal's output (its history slots append ".History<slot>").
        static std::string SignalName( const DenoiserSignal signal )
        {
            switch ( signal )
            {
                case DenoiserSignal::Reflections:
                    return "SSD.Reflections";
                case DenoiserSignal::DiffuseIndirect:
                    return "SSD.Diffuse";
                case DenoiserSignal::ShadowVisibility:
                    return "SSD.ShadowVisibility";
                case DenoiserSignal::DirectSpecular:
                    return "SSD.DirectSpecular";
            }
            return "SSD.Diffuse"; // unreachable: the switch names every signal (-Wswitch)
        }

        static float MaxSampleCount( const DenoiserSignal signal )
        {
            switch ( signal )
            {
                case DenoiserSignal::Reflections:
                    return kMaxSampleCountReflections;
                case DenoiserSignal::DiffuseIndirect:
                    return kMaxSampleCountDiffuseIndirect;
                case DenoiserSignal::ShadowVisibility:
                    return kMaxSampleCountShadowVisibility;
                case DenoiserSignal::DirectSpecular:
                    return kMaxSampleCountReflections; // a highlight follows the light as fast as a reflection
            }
            return kMaxSampleCountDiffuseIndirect; // unreachable: the switch names every signal (-Wswitch)
        }

        // One history slot: the premultiplied accumulation, its sample count with its view depth and, for a signal
        // that KeepsMoments, its luminance moments - each a graph texture created once (CreateTexture + Extract)
        // and registered every frame after (RegisterExternal). CycleSum / CycleRange: the rest cycle's images
        // (SSDTemporalAccumulation.shader 5), held only while the view keeps a rest cycle (RestCycleOf active) -
        // CycleBuilt; Cycle: the rest cycle of the frame that wrote the slot.
        struct HistorySlot
        {
            RDG::ExternalTexture Accumulation;
            RDG::ExternalTexture SampleCount;
            RDG::ExternalTexture Moments;
            RDG::ExternalTexture CycleSum;
            RDG::ExternalTexture CycleRange;
            bool                 Built      = false;
            bool                 CycleBuilt = false;
            uint32_t             Width      = 0;
            uint32_t             Height     = 0;
            RestCycle            Cycle;
            PassHistoryStamp     Stamp; // which view frame wrote it
        };

        static RDG::TextureDesc Desc( const uint32_t width, const uint32_t height,
                                      const Core::Formats::ImageFormat format )
        {
            return RDG::TextureDesc{ .Size = { .Width = width, .Height = height }, .Format = format };
        }
        static uint32_t Groups( const uint32_t pixels )
        {
            return ( pixels + 7u ) / 8u; // LocalSize(8, 8, 1) in every pass
        }

        static RDG::BufferRef UploadViewUniforms( RDG::Builder& graph, const ViewFrame& frame )
        {
            const ViewUniforms   uniforms{ frame.ViewProjection, frame.PrevViewProjection,
                                         frame.InvJitteredViewProjection };
            const RDG::BufferRef buffer =
                 graph.CreateBuffer( RDG::BufferDesc{ sizeof( ViewUniforms ) }, "SSD.ViewUB" );
            graph.QueueBufferUpload( buffer, std::as_bytes( std::span<const ViewUniforms>( &uniforms, 1 ) ) );
            return buffer;
        }

        // The slot's textures in this graph: registered when they exist at this size, created and extracted
        // (kept past the graph, sampled by next frame's temporal pass) when they do not.
        // Moments: invalid for a signal that keeps none.
        struct SlotTextures
        {
            RDG::TextureRef Accumulation;
            RDG::TextureRef SampleCount;
            RDG::TextureRef Moments;
        };
        SlotTextures AcquireSlot( RDG::Builder& graph, HistorySlot& slot, const uint32_t width,
                                  const uint32_t height, const std::string& name )
        {
            if ( slot.Built && slot.Width == width && slot.Height == height )
                return { .Accumulation = graph.RegisterExternal( slot.Accumulation, name ),
                         .SampleCount  = graph.RegisterExternal( slot.SampleCount, name + ".Count" ),
                         .Moments      = KeepsMoments( m_Signal )
                                              ? graph.RegisterExternal( slot.Moments, name + ".Moments" )
                                              : RDG::TextureRef{} };
            slot.Accumulation = {};
            slot.SampleCount  = {};
            slot.Moments      = {};
            ReleaseCycle( slot );
            slot.Stamp.Invalidate();
            const RDG::TextureRef accumulation = graph.CreateTexture( Desc( width, height, kSignalFormat ), name );
            const RDG::TextureRef count =
                 graph.CreateTexture( Desc( width, height, kSampleCountFormat ), name + ".Count" );
            graph.Extract( accumulation, slot.Accumulation, RDG::Access::SampledCompute );
            graph.Extract( count, slot.SampleCount, RDG::Access::SampledCompute );
            RDG::TextureRef moments;
            if ( KeepsMoments( m_Signal ) )
            {
                moments = graph.CreateTexture( Desc( width, height, kMomentsFormat ), name + ".Moments" );
                graph.Extract( moments, slot.Moments, RDG::Access::SampledCompute );
            }
            slot.Built  = true;
            slot.Width  = width;
            slot.Height = height;
            return { .Accumulation = accumulation, .SampleCount = count, .Moments = moments };
        }
        [[nodiscard]] std::string SlotName( const uint32_t slot ) const
        {
            return std::format( "{}.History{}", SignalName( m_Signal ), slot );
        }

        // The slot's rest cycle images are dropped: the view keeps no cycle, or the slot was re-created.
        static void ReleaseCycle( HistorySlot& slot )
        {
            slot.CycleSum   = {};
            slot.CycleRange = {};
            slot.CycleBuilt = false;
        }

        // The rest cycle images the temporal pass writes into @p slot this frame (after AcquireSlot, which drops
        // them with the slot's other images): registered when the slot holds them, created and extracted when it
        // does not. With no cycle the slot holds none, and the pass writes 1x1 stand-ins it never touches
        // (SSDTemporalAccumulation.shader StoreCycle).
        struct CycleTextures
        {
            RDG::TextureRef Sum;
            RDG::TextureRef Range;
        };
        CycleTextures AcquireCycle( RDG::Builder& graph, HistorySlot& slot, const RestCycle cycle,
                                    const std::string& name )
        {
            slot.Cycle = cycle;
            if ( !cycle.Active() )
            {
                ReleaseCycle( slot );
                return { .Sum   = graph.CreateTexture( Desc( 1u, 1u, kCycleSumFormat ), "SSD.NoCycleSum" ),
                         .Range = graph.CreateTexture( Desc( 1u, 1u, kCycleRangeFormat ), "SSD.NoCycleRange" ) };
            }
            if ( slot.CycleBuilt )
                return { .Sum   = graph.RegisterExternal( slot.CycleSum, name + ".CycleSum" ),
                         .Range = graph.RegisterExternal( slot.CycleRange, name + ".CycleRange" ) };
            const RDG::TextureRef sum =
                 graph.CreateTexture( Desc( slot.Width, slot.Height, kCycleSumFormat ), name + ".CycleSum" );
            const RDG::TextureRef range =
                 graph.CreateTexture( Desc( slot.Width, slot.Height, kCycleRangeFormat ), name + ".CycleRange" );
            graph.Extract( sum, slot.CycleSum, RDG::Access::SampledCompute );
            graph.Extract( range, slot.CycleRange, RDG::Access::SampledCompute );
            slot.CycleBuilt = true;
            return { .Sum = sum, .Range = range };
        }

        // @p trace / @p traceRay: the reflections' trace and hit points, from which the temporal pass
        // estimates the distance to the reflected point (diffuse: the black texture - the surface itself).
        // @p minSampleCount: the fewest frames a reflection's lobe targets (MinSampleCountReflections; 1 for the
        // other signals, which target MaxSampleCount).
        // @p alphaIsSignal: 1 when the signal's a is a signal of its own carried straight (DiffuseIndirectAlpha::
        // SkyVisibility) - the convolution then writes the accumulation as it is; 0 when a is the answered share
        // and the convolution divides the premultiplied rgb by it.
        // @p acquired: the history the producer took of this graph already; none = taken here.
        RDG::TextureRef AddTemporalAndConvolution( RDG::Builder& graph, const RDG::TextureRef signal,
                                                   const RDG::TextureRef trace, const RDG::TextureRef traceRay,
                                                   const DenoiserSceneTextures& scene, const ViewFrame& frame,
                                                   const RDG::BufferRef uniforms, const uint32_t width,
                                                   const uint32_t height, const float minSampleCount,
                                                   const float signalGate    = 0.0f,
                                                   const float alphaIsSignal = 0.0f,
                                                   const std::optional<DenoiserHistory>& acquired = std::nullopt )
        {
            const DenoiserHistory history =
                 acquired ? *acquired : AcquireHistory( graph, frame, scene.Black, width, height );
            HistorySlot& next    = m_Slots[1u - m_Parity];
            SlotTextures written = AcquireSlot( graph, next, width, height, SlotName( 1u - m_Parity ) );
            // THE REST CYCLE (View/ViewFrame.hpp RestCycleOf): in a view without a temporal method this pass is
            // the last integrator of its signal and holds the closed cycle's mean at a pixel at rest.
            const RestCycle     cycle        = RestCycleOf( frame );
            const CycleTextures writtenCycle = AcquireCycle( graph, next, cycle, SlotName( 1u - m_Parity ) );
            m_Parity                         = 1u - m_Parity;
            const bool keepsMoments = KeepsMoments( m_Signal );
            // The program declares the moments for every signal; one that keeps none never writes this texel.
            if ( !keepsMoments )
                written.Moments = graph.CreateTexture( Desc( 1u, 1u, kMomentsFormat ), "SSD.NoMoments" );

            const float                    historyReadable = history.Readable ? 1.0f : 0.0f;
            const ShaderPush::SSDTemporalAccumulation temporalPush{
                 .Params  = glm::vec4( historyReadable, static_cast<float>( m_Signal ), MaxSampleCount( m_Signal ),
                                       minSampleCount ),
                 .Params2 = glm::vec4( signalGate, keepsMoments ? 1.0f : 0.0f, 0.0f, 0.0f ),
                 .Cycle   = glm::vec4( static_cast<float>( cycle.Length ), static_cast<float>( cycle.Phase ),
                                     history.CycleReadable ? 1.0f : 0.0f, 0.0f ) };
            HistorySlot*    stamped = &next;
            graph.AddPass(
                 "Denoise: Temporal Accumulation", m_PassFlags,
                 [&]( RDG::PassBuilder& pass )
                 {
                     pass.Bindings( m_TemporalLayout.Get( m_TemporalShader ),
                                    Renderer::GetPipelineRouteFill( *m_TemporalPipeline ) )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::GBufferNormalTexture,
                                    scene.GBufferNormal, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Sampler( ScreenSpaceDenoiserTemporalShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::GBufferDepthTexture,
                                    scene.GBufferDepth, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::ReconstructedSignalTexture,
                                    signal, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::SsrTraceTexture, trace,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::Mip( 0 ) )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::TraceRayTexture, traceRay,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::Mip( 0 ) )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::AccumulatedSignalTexture,
                                    history.Accumulation, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::HistoryCountTexture,
                                    history.SampleCount, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::HistoryMomentsTexture,
                                    history.Moments, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::VelocityTexture, scene.Velocity,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Storage( ScreenSpaceDenoiserTemporalShaderParameters::NewHistoryTexture,
                                    written.Accumulation, RDG::Access::StorageWrite )
                          .Storage( ScreenSpaceDenoiserTemporalShaderParameters::NewHistoryCountTexture,
                                    written.SampleCount, RDG::Access::StorageWrite )
                          .Storage( ScreenSpaceDenoiserTemporalShaderParameters::NewHistoryMomentsTexture,
                                    written.Moments, RDG::Access::StorageWrite )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::CycleSumHistory, history.CycleSum,
                                    RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserTemporalShaderParameters::CycleRangeHistory,
                                    history.CycleRange, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Storage( ScreenSpaceDenoiserTemporalShaderParameters::NewCycleSum, writtenCycle.Sum,
                                    RDG::Access::StorageWrite )
                          .Storage( ScreenSpaceDenoiserTemporalShaderParameters::NewCycleRange, writtenCycle.Range,
                                    RDG::Access::StorageWrite )
                          .Uniform( ScreenSpaceDenoiserTemporalShaderParameters::DenoiserViewUB, uniforms )
                          .PushConstants<ShaderPush::SSDTemporalAccumulation>();
                 },
                 [this, temporalPush, stamped, index = frame.FrameIndex, width,
                  height]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     DESERT_PROFILE_PASS( "Denoise: Temporal Accumulation" );
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( temporalPush );
                     const Common::BoolResultStr dispatched = Renderer::GetInstance().DispatchCompute(
                          bindings, *m_TemporalPipeline, Groups( width ), Groups( height ), 1 );
                     if ( dispatched.IsSuccess() )
                         stamped->Stamp.Stamp( index );
                     return dispatched;
                 } );

            const RDG::TextureRef output =
                 graph.CreateTexture( Desc( width, height, kSignalFormat ), SignalName( m_Signal ) );
            graph.SetFaultDefault( output, RDG::FaultDefault::Black );
            const ShaderPush::SSDHistoryConvolution convolutionPush{
                 .Params = glm::vec4( signalGate, static_cast<float>( m_Signal ), alphaIsSignal,
                                      keepsMoments ? 1.0f : 0.0f ) };
            graph.AddPass(
                 "Denoise: History Convolution", m_PassFlags,
                 [&]( RDG::PassBuilder& pass )
                 {
                     pass.Bindings( m_ConvolutionLayout.Get( m_ConvolutionShader ),
                                    Renderer::GetPipelineRouteFill( *m_ConvolutionPipeline ) )
                          .Texture( ScreenSpaceDenoiserConvolutionShaderParameters::GBufferNormalTexture,
                                    scene.GBufferNormal, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Sampler( ScreenSpaceDenoiserConvolutionShaderParameters::PointClampSampler,
                                    RDG::SamplerDesc::PointClamp() )
                          .Texture( ScreenSpaceDenoiserConvolutionShaderParameters::GBufferDepthTexture,
                                    scene.GBufferDepth, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserConvolutionShaderParameters::AccumulatedSignalTexture,
                                    written.Accumulation, RDG::Access::SampledCompute, RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserConvolutionShaderParameters::HistoryCountTexture,
                                    written.SampleCount, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Texture( ScreenSpaceDenoiserConvolutionShaderParameters::HistoryMomentsTexture,
                                    keepsMoments ? written.Moments : scene.Black, RDG::Access::SampledCompute,
                                    RDG::SubresourceRange::All() )
                          .Storage( ScreenSpaceDenoiserConvolutionShaderParameters::DenoisedSignalTexture, output,
                                    RDG::Access::StorageWrite )
                          .Uniform( ScreenSpaceDenoiserConvolutionShaderParameters::DenoiserViewUB, uniforms )
                          .PushConstants<ShaderPush::SSDHistoryConvolution>();
                 },
                 [this, convolutionPush, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
                 {
                     DESERT_PROFILE_PASS( "Denoise: History Convolution" );
                     RDG::PassBindings bindings( context, context.GetBindingBlock( 0 ) );
                     bindings.PushConstants( convolutionPush );
                     return Renderer::GetInstance().DispatchCompute( bindings, *m_ConvolutionPipeline,
                                                                     Groups( width ), Groups( height ), 1 );
                 } );
            return output;
        }

        DenoiserSignal m_Signal;
        // RunOnAsyncCompute: Compute, or Compute | AsyncCompute.
        RDG::PassFlags m_PassFlags = RDG::PassFlags::Compute;

        std::shared_ptr<Shader>          m_ReconstructShader;
        std::shared_ptr<Shader>          m_TemporalShader;
        std::shared_ptr<Shader>          m_ConvolutionShader;
        std::shared_ptr<ComputePipeline> m_ReconstructPipeline;
        std::shared_ptr<ComputePipeline> m_TemporalPipeline;
        std::shared_ptr<ComputePipeline> m_ConvolutionPipeline;
        // The block layouts, derived from each shader's reflection once per compile (not per frame).
        mutable ShaderBindingLayoutCache m_ReconstructLayout;
        mutable ShaderBindingLayoutCache m_TemporalLayout;
        mutable ShaderBindingLayoutCache m_ConvolutionLayout;

        std::array<HistorySlot, 2> m_Slots;
        uint32_t                   m_Parity = 0; // the slot read this frame; the other is written
    };
} // namespace Desert::Graphic::System
