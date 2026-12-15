#include <Engine/Runtime/ResourceRegistry.hpp>
#include <Engine/Runtime/Services/Texture/TextureService.hpp>
#include <Engine/Runtime/Services/Image/ImageService.hpp>
#include <Engine/Graphic/SceneRendererImpl.hpp>
#include <Engine/Graphic/SceneRendererBetweenRecordings.hpp>
#include <Engine/Graphic/RDG/GpuStat.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/PostProcessing/LensFlareRules.hpp>
#include <Engine/Graphic/PostProcessing/LightShaftRules.hpp>
#include <Engine/Graphic/PostProcessing/LocalExposureRules.hpp>
#include <Engine/Graphic/Systems/Scene/PostProcessing/LocalExposureRenderer.hpp>
#include <Engine/Graphic/Systems/Scene/PostProcessing/CombineLUTsRenderer.hpp>


#include <algorithm>
#include <array>
#include <cmath>
#include <span>



#include <algorithm>
#include <functional>
#include <memory>
#include <format>
#include <cmath>
#include <string_view>
#include <vector>
#include <Engine/Graphic/SceneRendererFrame.hpp>
#include <Engine/Graphic/Systems/Scene/Mesh/MeshRenderer.hpp>
#include <Common/Core/DevInstruments.hpp>
#include <Engine/Graphic/ViewTargetFormats.hpp>
#include <Engine/Assets/SyncLoadLedger.hpp>
#include <Engine/Graphic/ViewSettings.hpp>
#include <Engine/Graphic/ResourceLedger.hpp>
#include <Engine/Graphic/RenderConfig.hpp>
#include <Engine/Core/Application.hpp>
#include <Engine/Core/EngineContext.hpp>
#include <Engine/Graphic/ViewBudgetGate.hpp>
#include <mutex>
#include <Common/Core/Units.hpp>
#include <Common/Core/Profiler.hpp>
#include <glm/glm.hpp>
#include <initializer_list>
#include <map>
#include <atomic>
#include <chrono>
#include <string>
#include <Common/Core/ResultStr.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Shader.hpp>
#include <optional>
#include <Common/Core/TemplateHelpers.hpp>
#include <Common/Core/Memory/Buffer.hpp>
#include <Engine/Graphic/RendererContext.hpp>
#include <Engine/Graphic/DefaultTextures.hpp>
#include <Engine/Graphic/FallbackTextures.hpp>
#include <cstdio>

namespace Desert::Graphic
{
    RDG::TextureRef SceneRendererImpl::AddFrameJumpFlood( RDG::Builder& graph, FrameTextures& textures,
                                                          const RDG::TextureRef scene )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        auto* jfa = m_Systems.JumpFlood.get();
        if ( jfa == nullptr || !scene.IsValid() )
            return {};
        // Whether anything is outlined is known once the mesh draws of this frame are gathered, before the
        // graph is built: it decides which nodes exist.
        jfa->SetOutlineActive(
             m_Systems.Mesh->HasOutline() );
        // NOTHING OUTLINED, NO NODE AND NO TARGET: the composite would only copy the scene (width 0), so the tonemap
        // reads the scene itself (the caller's fallback for an invalid result). This is every frame of a game and
        // every editor frame without a selection; the seeds and the output exist only while something is outlined.
        if ( !jfa->RunsSteps() )
            return {};
        if ( !jfa->Prepare() )
            return {};
        // The seeds and the output live within this graph: transients of the scene's size. Init writes seed[0];
        // the steps ping-pong between seed[0] and seed[1]; the composite writes the output the tonemap reads.
        const std::optional<RDG::TextureDesc> desc = jfa->GetSeedDesc();
        if ( !desc )
            return {};
        RDG::TextureRef seeds[2];
        seeds[0] = graph.CreateTexture( *desc, "JumpFlood.Seed0" );
        seeds[1] = graph.CreateTexture( *desc, "JumpFlood.Seed1" );
        // The old passes cleared every target (RenderPassSpecification's default clear, black); kept.
        const RDG::LoadOp clear = RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f );

        if ( jfa->RunsInit() )
        {
            const RDG::TextureRef mask = textures.Import( jfa->GetMaskImage(), "JumpFlood.Mask" );
            graph.AddPass(
                 "PostFX: JumpFloodInit", RDG::PassFlags::Raster,
                 [&]( RDG::PassBuilder& pass )
                 {
                     jfa->DeclareInitBindings( pass, mask );
                     pass.ColorTarget( 0, seeds[0], clear );
                 },
                 [jfa]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return jfa->RecordInit( context ); } );
        }
        // Ping-pong propagation: one node per step, each sampling the seed the previous one wrote.
        if ( jfa->RunsSteps() )
            for ( uint32_t step = 0; step < jfa->GetStepCount(); ++step )
            {
                const RDG::TextureRef source = seeds[System::JumpFloodOutlineRenderer::GetStepSource( step )];
                const RDG::TextureRef target = seeds[1 - System::JumpFloodOutlineRenderer::GetStepSource( step )];
                graph.AddPass(
                     std::format( "PostFX: JumpFloodStep{}", step ), RDG::PassFlags::Raster,
                     [&]( RDG::PassBuilder& pass )
                     {
                         jfa->DeclareStepBindings( pass, source );
                         pass.ColorTarget( 0, target, clear );
                     },
                     [jfa, step]( RDG::PassContext& context ) -> Common::BoolResultStr
                     { return jfa->RecordStep( context, step ); } );
            }
        // The composite: the outlined scene, which the tonemap reads in place of the scene.
        const RDG::TextureRef output = graph.CreateTexture( *desc, "Tonemap.Source" );
        const RDG::TextureRef seed   = seeds[jfa->GetFinalSeedIndex()];
        graph.AddPass(
             "PostFX: JumpFloodFinal", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 // The composite's uniforms are the frame's, filled before the block naming them is declared.
                 jfa->FillFinalMaterial();
                 jfa->DeclareFinalBindings( pass, seed, scene );
                 pass.ColorTarget( 0, output, clear );
             },
             [jfa]( RDG::PassContext& context ) -> Common::BoolResultStr { return jfa->RecordFinal( context ); } );
        return output;
    }

    void SceneRendererImpl::SettleExposure()
    {
        BetweenRecordings(
             [this]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::SettleExposure" );
                 // A view still building its systems has no adaptation yet to settle.
                 if ( auto* autoExposure = m_Systems.AutoExposure.get() )
                     autoExposure->SettleAdaptation();
             } );
    }

    RDG::TextureRef SceneRendererImpl::PrepareFrameAutoExposure( FrameTextures& textures )
    {
        auto* autoExp = m_Systems.AutoExposure.get();
        if ( autoExp == nullptr )
            return {};
        // Prepare picks which 1x1 image this frame writes, which the graph must know to import it and the tonemap
        // to sample it: a build-time decision. After it, GetPreviousLuminanceImage() is last frame's adapted
        // luminance - what the temporal node weights its samples with and what this frame adapts from.
        if ( !autoExp->Prepare() )
            return {};
        // The tonemap samples the luminance this frame writes; that image is known when the graph is built.
        m_Systems.Tonemap
             ->SetAutoExposureImage( autoExp->GetAdaptedLuminanceImage() );
        return textures.Import( autoExp->GetPreviousLuminanceImage(), "AutoExposure.Previous" );
    }

    void SceneRendererImpl::AddFrameAutoExposure( RDG::Builder& graph, FrameTextures& textures,
                                                  const std::vector<RDG::TextureRef>& sceneColor,
                                                  const RDG::TextureRef               previous )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        auto* autoExp = m_Systems.AutoExposure.get();
        if ( autoExp == nullptr || sceneColor.empty() || !previous.IsValid() )
            return;
        const RDG::TextureRef adapted =
             textures.Import( autoExp->GetAdaptedLuminanceImage(), "AutoExposure.Adapted" );
        // Next frame adapts from this luminance: if a fault removes its writer, the next adaptation snaps.
        if ( adapted.IsValid() )
            textures.MarkHistory( adapted, [autoExp]() { autoExp->OnTemporalHistoryReset(); } );
        // The histogram lives within this frame: a transient buffer of this graph, cleared, filled and resolved by
        // the three nodes below. Nothing reads it the next frame.
        const RDG::BufferRef histogram =
             graph.CreateBuffer( System::AutoExposureRenderer::GetHistogramDesc(), "AutoExposure.Histogram" );
        // The adapted luminance for the CPU (ScenePreExposure's source), read FramesInFlight frames later.
        const RDG::BufferRef readback = autoExp->ImportReadback( graph );
        if ( !readback.IsValid() )
            return;
        // Prepare refused a frame without a scene image, so the dispatch size is this frame's scene size.
        const RDG::TextureRef scene      = sceneColor.front();
        // The dispatch covers the texture the nodes read (the temporal output at the output extent, or the scene
        // colour at the render extent), never the scene target's image.
        const Common::ResultStr<RDG::TextureDesc> sceneDesc = graph.GetTextureDesc( scene );
        if ( !sceneDesc )
        {
            LOG_ERROR( "[SceneRenderer] auto exposure skipped this frame: {}", sceneDesc.GetError() );
            return;
        }
        const uint32_t width  = sceneDesc.GetValue().Size.Width;
        const uint32_t height = sceneDesc.GetValue().Size.Height;

        // Clear and Histogram write the histogram, Average reads it: the graph orders the three and places their
        // barriers, and Average's write of the adapted image keeps all three alive.
        graph.AddPass(
             "PostFX: AutoExposureClear", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass ) { autoExp->DeclareClearBindings( pass, histogram ); },
             [autoExp]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return autoExp->RecordClear( context ); } );
        graph.AddPass(
             "PostFX: AutoExposureHistogram", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass ) { autoExp->DeclareHistogramBindings( pass, scene, histogram ); },
             [autoExp, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return autoExp->RecordHistogram( context, width, height ); } );
        graph.AddPass(
             "PostFX: AutoExposureAverage", RDG::PassFlags::Compute, [&]( RDG::PassBuilder& pass )
             { autoExp->DeclareAverageBindings( pass, histogram, previous, adapted, readback ); },
             [autoExp]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return autoExp->RecordAverage( context ); } );
    }

    void SceneRendererImpl::AddFrameLocalExposure( RDG::Builder& graph, FrameTextures& textures,
                                                   const std::vector<RDG::TextureRef>& sceneColor )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        auto* le = m_Systems.LocalExposure.get();
        auto* tonemap = m_Systems.Tonemap.get();
        if ( tonemap == nullptr )
            return;
        const bool visualize = m_DebugView.DeferredDebug == DeferredDebugMode::LocalExposure;
        System::TonemapRenderer::LocalExposureFrame frame{ .Visualize = visualize };
        tonemap->SetLocalExposure( frame );
        // Identity settings: every pixel's local exposure is exactly 1 and nothing runs (UE PostProcessing.cpp:799).
        if ( le == nullptr || !le->IsReady() || sceneColor.empty() || IsLocalExposureIdentity( le->GetParams() ) )
            return;
        const RDG::TextureRef                      scene     = sceneColor.front();
        const Common::ResultStr<RDG::TextureDesc> sceneDesc = graph.GetTextureDesc( scene );
        if ( !sceneDesc )
        {
            LOG_ERROR( "[SceneRenderer] local exposure skipped this frame: {}", sceneDesc.GetError() );
            return;
        }
        const uint32_t width  = sceneDesc.GetValue().Size.Width;
        const uint32_t height = sceneDesc.GetValue().Size.Height;

        if ( IsLocalExposureFusion( le->GetParams() ) )
        {
            if ( !le->IsFusionReady() )
                return;
            AddFrameLocalExposureFusion( graph, textures, *le, *tonemap, scene, width, height );
            frame.Produced      = true;
            frame.Params        = le->GetParams();
            frame.LogMiddleGrey = le->GetLogMiddleGrey();
            tonemap->SetLocalExposure( frame );
            return;
        }

        const RDG::TextureRef grid =
             graph.CreateTexture( System::LocalExposureRenderer::GetGridDesc( width, height ), "LocalExposure.Grid" );
        const RDG::TextureDesc logLumDesc = System::LocalExposureRenderer::GetLogLumDesc( width, height );
        const RDG::TextureRef  logLum     = graph.CreateTexture( logLumDesc, "LocalExposure.LogLuminance" );
        graph.AddPass(
             "PostFX: LocalExposureSetup", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass ) { le->DeclareSetupBindings( pass, scene, grid, logLum ); },
             [le, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return le->RecordSetup( context, width, height ); } );

        // The blur runs only when the base layer uses it (UE PostProcessing.cpp:870); otherwise the base is the grid
        // alone and the blurred input is the graph's black (read with weight 0, or as an empty cell's fallback 0).
        RDG::TextureRef blurred = textures.System.Black;
        if ( LocalExposureNeedsBlur( le->GetParams() ) )
        {
            const uint32_t blurW  = logLumDesc.Size.Width;
            const uint32_t blurH  = logLumDesc.Size.Height;
            const float    radius = LocalExposureBlurRadius( blurW, le->GetParams().BlurKernelSizePercent );
            const RDG::TextureRef blurX = graph.CreateTexture( logLumDesc, "LocalExposure.BlurH" );
            blurred                     = graph.CreateTexture( logLumDesc, "LocalExposure.Blurred" );
            graph.AddPass(
                 "PostFX: LocalExposureBlurH", RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass ) { le->DeclareBlurBindings( pass, logLum, blurX ); },
                 [le, radius, blurW, blurH]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return le->RecordBlur( context, true, radius, blurW, blurH ); } );
            graph.AddPass(
                 "PostFX: LocalExposureBlurV", RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass ) { le->DeclareBlurBindings( pass, blurX, blurred ); },
                 [le, radius, blurW, blurH]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return le->RecordBlur( context, false, radius, blurW, blurH ); } );
        }
        textures.Transients.LocalExposureGrid   = grid;
        textures.Transients.BlurredLogLuminance = blurred;

        frame.Produced      = true;
        frame.Params        = le->GetParams();
        frame.LogMiddleGrey = le->GetLogMiddleGrey();
        frame.SliceLogMin   = le->GetSliceLogMin();
        frame.GridUVScale   = LocalExposureGridUVScale( width, height );
        frame.BlurUVScale   = LocalExposureBlurUVScale( width, height );
        tonemap->SetLocalExposure( frame );
    }

    void SceneRendererImpl::AddFrameLocalExposureFusion( RDG::Builder& graph, FrameTextures& textures,
                                                         System::LocalExposureRenderer& le,
                                                         const System::TonemapRenderer& tonemap,
                                                         RDG::TextureRef scene, uint32_t width, uint32_t height )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        // UE 5.4 AddLocalExposureFusionPass: setup at full resolution, the exposures and weights downsampled to a
        // texel (two Gaussian pyramids), then the blend coarsest-first through the Laplacian bands. The setup
        // exposes with the composite's own inputs (the same 1x1 adapted luminance the tonemap imports).
        const RDG::TextureRef adaptedImport =
             textures.Import( tonemap.GetInputs().AutoExposure, "AutoExposure.Adapted" );
        const RDG::TextureRef adapted = adaptedImport.IsValid() ? adaptedImport : textures.System.White;
        const System::LocalExposureRenderer::FusionExposure exposure{
             .ManualExposure = tonemap.GetExposure(),
             .AutoExposure   = tonemap.IsAutoExposureEnabled() && adaptedImport.IsValid(),
             .Reinhard       = tonemap.GetTonemapOperator() == Core::TonemapOperator::Reinhard };
        auto* lePtr = &le;

        const uint32_t               levels = LocalExposureFusionLevels( width, height );
        std::vector<RDG::TextureRef> exposures( levels );
        std::vector<RDG::TextureRef> weights( levels );
        std::vector<glm::uvec2>      sizes( levels );
        for ( uint32_t level = 0; level < levels; ++level )
        {
            const RDG::TextureDesc desc =
                 System::LocalExposureRenderer::GetFusionLevelDesc( width, height, level );
            sizes[level] = LocalExposureFusionLevelExtent( width, height, level );
            exposures[level] =
                 graph.CreateTexture( desc, std::format( "LocalExposure.FusionExposures{}", level ) );
            weights[level] = graph.CreateTexture( desc, std::format( "LocalExposure.FusionWeights{}", level ) );
        }
        graph.AddPass(
             "PostFX: LocalExposureFusionSetup", RDG::PassFlags::Compute, [&]( RDG::PassBuilder& pass )
             { le.DeclareFusionSetupBindings( pass, scene, adapted, exposures[0], weights[0] ); },
             [lePtr, exposure, width, height]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return lePtr->RecordFusionSetup( context, exposure, width, height ); } );
        for ( uint32_t level = 1; level < levels; ++level )
            graph.AddPass(
                 std::format( "PostFX: LocalExposureFusionDownsample{}", level ), RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 {
                     le.DeclareFusionDownsampleBindings( pass, exposures[level - 1], weights[level - 1],
                                                         exposures[level], weights[level] );
                 },
                 [lePtr, in = sizes[level - 1],
                  out = sizes[level]]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return lePtr->RecordFusionDownsample( context, in, out ); } );

        RDG::TextureRef result;
        for ( uint32_t i = levels; i-- > 0; )
        {
            const bool            laplacian = i + 1 < levels;
            const RDG::TextureRef out =
                 graph.CreateTexture( System::LocalExposureRenderer::GetFusionResultDesc( width, height, i ),
                                      std::format( "LocalExposure.FusionResult{}", i ) );
            // The coarsest level has no coarser band: its own exposures and the graph's black stand in, unread.
            const RDG::TextureRef coarser     = laplacian ? exposures[i + 1] : exposures[i];
            const RDG::TextureRef prev        = laplacian ? result : textures.System.Black;
            const glm::uvec2      coarserSize = laplacian ? sizes[i + 1] : sizes[i];
            graph.AddPass(
                 std::format( "PostFX: LocalExposureFusionBlend{}", i ), RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 { le.DeclareFusionBlendBindings( pass, exposures[i], weights[i], coarser, prev, out ); },
                 [lePtr, size = sizes[i], coarserSize,
                  laplacian]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return lePtr->RecordFusionBlend( context, size, coarserSize, laplacian ); } );
            result = out;
        }
        textures.Transients.ExposureFusion = result;
    }

    void SceneRendererImpl::AddFrameBloom( RDG::Builder& graph, FrameTextures& textures,
                                           const std::vector<RDG::TextureRef>& sceneColor )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        auto* bloom = m_Systems.Bloom.get();
        if ( bloom == nullptr || sceneColor.empty() || !bloom->GetFrameParams().On )
            return;
        const std::optional<RDG::TextureDesc> setupDesc = bloom->GetSetupDesc();
        if ( !setupDesc )
            return;
        const System::BloomFrameParams& frame = bloom->GetFrameParams();
        // CONVOLUTION BLOOM (the view's BloomMethod, UE PostProcessFFTBloom): the setup texture is the
        // convolution's input, and its result replaces it there - no chain, no Gaussian stages.
        std::optional<System::BloomRenderer::ConvolutionPlan> convolution;
        RDG::TextureRef                                       kernelImage;
        RDG::TextureRef                                       kernelSpectrum;
        {
            auto*                     textureService = Runtime::ResourceRegistry::GetTextureService();
            const Assets::AssetHandle kernelHandle   = bloom->GetConvolutionKernel();
            const bool       named  = static_cast<uint64_t>( kernelHandle ) != 0 && textureService != nullptr;
            const Texture2D* kernel = named ? textureService->Get( kernelHandle ) : nullptr;

            convolution = bloom->PrepareConvolution(
                 *setupDesc, kernel, named ? textureService->GetSourcePath( kernelHandle ) : std::string{} );
            if ( convolution )
                kernelImage = textures.Import(
                     Runtime::GetImageService()->Share( kernel->GetImageHandle() ), "Bloom.Kernel" );
            if ( convolution )
                kernelSpectrum = textures.Import( bloom->GetKernelSpectrum(), "Bloom.KernelSpectrum" );
            if ( convolution && ( !kernelImage.IsValid() || !kernelSpectrum.IsValid() ) )
            {
                // Warned once per reason (BloomRenderer::DropConvolution), not every frame the cause persists.
                bloom->DropConvolution( !kernelImage.IsValid() ? "the kernel's image did not import"
                                                               : "the kernel spectrum did not import" );
                convolution.reset();
            }
        }
        // A Gaussian frame whose every kept stage is skipped (Size ~0) has no bloom (UE: the additive is null).
        const uint32_t stageCount = std::min( frame.StageCount, BloomGaussian::kStageCount );
        bool           anyStage   = false;
        for ( uint32_t i = 0; i < stageCount; ++i )
            anyStage = anyStage || frame.Stages[i].Tint != glm::vec3( 0.0f );
        if ( !convolution && !anyStage )
            return;

        const RDG::TextureRef setup = graph.CreateTexture( *setupDesc, "Bloom.Setup" );
        graph.SetFaultDefault( setup, RDG::FaultDefault::Black ); // lost bloom adds nothing (RDG-FAULT1)
        const RDG::TextureRef scene = sceneColor.front();
        // The adapted luminance the composite exposes with (the same import AddFrameTonemap makes), so the
        // threshold under auto-exposure is compared after exposure; white when there is no auto-exposure node.
        auto* autoExp = m_Systems.AutoExposure.get();
        const RDG::TextureRef adaptedImport =
             autoExp ? textures.Import( autoExp->GetAdaptedLuminanceImage(), "AutoExposure.Adapted" )
                     : RDG::TextureRef{};
        const RDG::TextureRef adapted = adaptedImport.IsValid() ? adaptedImport : textures.System.White;
        // Local exposure (UE r.Bloom.ApplyLocalExposure): AddFrameLocalExposure ran first and handed the tonemap
        // this frame's numbers; the setup applies the same ones, so the bloom is exposed like its source.
        auto* tonemap = m_Systems.Tonemap.get();
        // Fusion is not applied to the bloom (UE PostProcessing.cpp:1522-1525: Bilateral only).
        if ( tonemap != nullptr )
        {
            System::TonemapRenderer::LocalExposureFrame bloomLE = tonemap->GetLocalExposure();
            if ( IsLocalExposureFusion( bloomLE.Params ) )
                bloomLE.Produced = false;
            bloom->SetLocalExposure( bloomLE, tonemap->GetExposure() );
        }
        const RDG::TextureRef leGrid    = textures.Transients.LocalExposureGrid.IsValid()
                                               ? textures.Transients.LocalExposureGrid
                                               : textures.System.Black3D;
        const RDG::TextureRef leBlurred = textures.Transients.BlurredLogLuminance.IsValid()
                                               ? textures.Transients.BlurredLogLuminance
                                               : textures.System.Black;

        graph.AddPass(
             "PostFX: BloomSetup", RDG::PassFlags::Compute, [&]( RDG::PassBuilder& pass )
             { bloom->DeclareSetupBindings( pass, scene, setup, adapted, leGrid, leBlurred ); },
             [bloom, desc = *setupDesc]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return bloom->RecordSetup( context, desc ); } );
        if ( convolution )
        {
            bloom->AddConvolutionPasses( graph, *convolution, setup, *setupDesc, kernelImage, kernelSpectrum );
            textures.Transients.Bloom = setup;
            return;
        }

        // Gaussian (UE AddGaussianBloomPasses): the chain 1/2 (the setup) .. 1/64, one node per step...
        std::array<RDG::TextureRef, BloomGaussian::kStageCount> chain{};
        chain[0] = setup;
        for ( uint32_t stage = 1; stage < BloomGaussian::kStageCount; ++stage )
        {
            const RDG::TextureDesc sourceDesc = System::BloomRenderer::GetStageDesc( *setupDesc, stage - 1 );
            const RDG::TextureDesc stageDesc  = System::BloomRenderer::GetStageDesc( *setupDesc, stage );
            chain[stage] = graph.CreateTexture( stageDesc, std::format( "Bloom.Stage{}", stage ) );
            graph.AddPass(
                 std::format( "PostFX: BloomDownsample{}", stage ), RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass )
                 { bloom->DeclareDownsampleBindings( pass, chain[stage - 1], chain[stage] ); },
                 [bloom, sourceDesc, stageDesc]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return bloom->RecordDownsample( context, sourceDesc, stageDesc ); } );
        }
        // ...then each kept stage, coarsest first: H blur, V blur x tint + the coarser stage's result.
        RDG::TextureRef additive;
        for ( uint32_t i = 0; i < stageCount; ++i )
        {
            const BloomGaussian::Stage& stage = frame.Stages[i];
            if ( stage.Tint == glm::vec3( 0.0f ) )
                continue; // UE skips a stage of Size ~0: the additive passes through
            const uint32_t         index     = BloomGaussian::kStageCount - 1 - i;
            const RDG::TextureDesc stageDesc = System::BloomRenderer::GetStageDesc( *setupDesc, index );
            // Kept by the renderer: computed and uploaded only when the stage's width or size changes.
            RDG::BufferRef               kernelBuffer;
            const BloomGaussian::Kernel& kernel =
                 bloom->AcquireKernel( graph, index, stageDesc.Size.Width, stage.KernelSizePercent, kernelBuffer );
            const RDG::TextureRef horizontal =
                 graph.CreateTexture( stageDesc, std::format( "Bloom.Stage{}H", index ) );
            const RDG::TextureRef vertical =
                 graph.CreateTexture( stageDesc, std::format( "Bloom.Stage{}V", index ) );
            for ( const bool isVertical : { false, true } )
            {
                const RDG::TextureRef source = isVertical ? horizontal : chain[index];
                const RDG::TextureRef target = isVertical ? vertical : horizontal;
                const RDG::TextureRef added  = isVertical && additive.IsValid() ? additive : textures.System.Black;
                const ShaderPush::BloomGaussianBlur push = System::BloomRenderer::MakeBlurPush(
                     stageDesc, kernel, isVertical, stage.Tint, additive.IsValid() );
                graph.AddPass(
                     std::format( "PostFX: BloomBlur{}{}", index, isVertical ? 'V' : 'H' ),
                     RDG::PassFlags::Compute, [&]( RDG::PassBuilder& pass )
                     { bloom->DeclareBlurBindings( pass, source, added, target, kernelBuffer ); },
                     [bloom, push, stageDesc]( RDG::PassContext& context ) -> Common::BoolResultStr
                     { return bloom->RecordBlur( context, push, stageDesc ); } );
            }
            additive = vertical;
        }
        graph.SetFaultDefault( additive, RDG::FaultDefault::Black );
        textures.Transients.Bloom = additive;
    }

    void SceneRendererImpl::AddFrameLightShafts( RDG::Builder& graph, FrameTextures& textures,
                                                 const std::vector<RDG::TextureRef>& sceneColor,
                                                 const std::shared_ptr<FrameValues>& values )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        // The sun's screen position is the frame's, known when the graph is built (the camera and the atmosphere
        // are); the shafts here and the lens flare after them read it from the frame's shared values, whether or
        // not the shafts run.
        const AtmosphereEnv& atmosphere = GetAtmosphere();
        if ( m_SceneInfo.ActiveCamera != nullptr && atmosphere.Valid )
        {
            const glm::mat4 viewProjection =
                 m_SceneInfo.ActiveCamera->GetProjectionMatrix() * m_SceneInfo.ActiveCamera->GetViewMatrix();
            values->Sun = ComputeSunScreen( viewProjection, atmosphere.SunDirection );
        }

        auto* shafts = m_Systems.LightShaft.get();
        auto* tonemap = m_Systems.Tonemap.get();
        if ( shafts == nullptr || tonemap == nullptr || sceneColor.empty() )
            return;

        // The params and the tonemap's shaft intensity come from the same numbers that decide whether the nodes
        // exist, so a frame without shaft nodes is also a frame whose tonemap reads System.Black at intensity 0.
        const SunScreen& sun = values->Sun;
        shafts->SetParams( System::LightShaftRenderer::Params{
             .Enabled       = m_SunLightFx.LightShaftBloom,
             .BloomScale    = m_SunLightFx.BloomScale,
             .Threshold     = m_SunLightFx.BloomThreshold,
             .MaxBrightness = m_SunLightFx.BloomMaxBrightness,
             .BloomTint     = m_SunLightFx.BloomTint,
        } );
        const float intensity = m_SunLightFx.LightShaftBloom ? m_SunLightFx.BloomScale * sun.Fade : 0.0f;
        tonemap->SetLightShafts( intensity, m_SunLightFx.BloomTint );
        if ( !shafts->IsActive( sun.Fade ) )
            return;
        const std::optional<RDG::TextureDesc> desc = shafts->GetTargetDesc();
        if ( !desc )
            return;

        // Two half-resolution transients of this graph; mask -> ping, then ping -> pong, pong -> ping, ping ->
        // pong.
        const RDG::TextureRef scene = sceneColor.front();
        const RDG::TextureRef ping  = graph.CreateTexture( *desc, "LightShaft.Ping" );
        const RDG::TextureRef pong  = graph.CreateTexture( *desc, "LightShaft.Pong" );
        // Lost light shafts add nothing to the scene (RDG-FAULT1).
        graph.SetFaultDefault( ping, RDG::FaultDefault::Black );
        graph.SetFaultDefault( pong, RDG::FaultDefault::Black );
        const glm::vec2       sunUv = sun.Uv;

        graph.AddPass(
             "PostFX: LightShaftMask", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass ) { shafts->DeclareMaskBindings( pass, scene, ping ); },
             [shafts, desc = *desc, sunUv]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return shafts->RecordMask( context, desc, sunUv ); } );
        // Radial blur ping-pong: one node per pass, each sampling the previous pass's target.
        RDG::TextureRef last = ping;
        for ( uint32_t blur = 0; blur < System::LightShaftRenderer::GetBlurPassCount(); ++blur )
        {
            const RDG::TextureRef source = blur % 2 == 0 ? ping : pong;
            const RDG::TextureRef target = blur % 2 == 0 ? pong : ping;
            graph.AddPass(
                 std::format( "PostFX: LightShaftBlur{}", blur ), RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass ) { shafts->DeclareBlurBindings( pass, source, target ); },
                 [shafts, desc = *desc, blur, sunUv]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return shafts->RecordBlur( context, desc, blur, sunUv ); } );
            last = target;
        }
        textures.Transients.LightShafts = last;
    }

    void SceneRendererImpl::AddFrameLensFlare( RDG::Builder& graph, FrameTextures& textures,
                                               const std::vector<RDG::TextureRef>& sceneColor,
                                               const std::shared_ptr<FrameValues>& values )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        auto* flare = m_Systems.LensFlare.get();
        auto* tonemap = m_Systems.Tonemap.get();
        if ( flare == nullptr || tonemap == nullptr || sceneColor.empty() )
            return;

        // The sun is the frame's (AddFrameLightShafts put it in the shared values when the graph was built).
        // The intensity is derived HERE, from the same two numbers that decide whether the nodes exist; a frame
        // without flare nodes has the tonemap read System.Black at intensity 0.
        const SunScreen& sun = values->Sun;
        // The bright pass thresholds the STORED scene colour, which is radiance x ViewFrame::PreExposure: the
        // authored threshold (normalised to the exposure in OnUpdate) and the energy cap are scaled into that
        // same space here.
        System::LensFlareRenderer::Params params = m_LensFlare;
        if ( const ViewFrame* view = GetViewFrame() )
        {
            params.Threshold *= view->PreExposure;
            params.MaxBrightness *= view->PreExposure;
        }
        flare->SetParams( params );
        const float intensity = m_LensFlare.Enabled ? LensFlareStrength( sun.Fade, m_LensFlare.Intensity ) : 0.0f;
        tonemap->SetLensFlare( intensity, m_LensFlareTint );
        if ( !flare->Prepare( sun.Fade ) )
            return;
        const std::optional<RDG::TextureDesc> sourceDesc = flare->GetSourceDesc();
        const std::optional<RDG::TextureDesc> flareDesc  = flare->GetFlareDesc();
        if ( !sourceDesc || !flareDesc )
            return;

        // Two transients of this graph: the half-resolution source chain and the quarter-resolution flare image.
        const RDG::TextureRef scene  = sceneColor.front();
        const RDG::TextureRef source = graph.CreateTexture( *sourceDesc, "LensFlare.Source" );
        const RDG::TextureRef image  = graph.CreateTexture( *flareDesc, "LensFlare" );
        graph.SetFaultDefault( image, RDG::FaultDefault::Black ); // a lost flare adds nothing (RDG-FAULT1)
        const glm::vec2       sunUv  = sun.Uv;

        // Bright pass: scene -> source mip 0 (thresholded), then mip i-1 -> mip i. One node per dispatch, each
        // declaring the one mip it samples and the one it writes.
        for ( uint32_t mip = 0; mip < sourceDesc->Mips; ++mip )
            graph.AddPass(
                 std::format( "PostFX: LensFlareBright{}", mip ), RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass ) { flare->DeclareBrightPassBindings( pass, scene, source, mip ); },
                 [flare, desc = *sourceDesc, mip]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return flare->RecordBrightPass( context, desc, mip ); } );
        // Features: every ghost reads the source mip its magnification picks, so the whole chain is sampled.
        graph.AddPass(
             "PostFX: LensFlareFeatures", RDG::PassFlags::Compute,
             [&]( RDG::PassBuilder& pass ) { flare->DeclareFeaturesBindings( pass, source, image ); },
             [flare, desc = *flareDesc, sunUv]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return flare->RecordFeatures( context, desc, sunUv ); } );
        textures.Transients.LensFlare = image;
    }

    void SceneRendererImpl::AddFrameTonemap( RDG::Builder& graph, FrameTextures& textures,
                                             const RDG::TextureRef source, const ViewFrame& frame )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        auto* tonemap = m_Systems.Tonemap.get();
        if ( tonemap == nullptr )
            return;
        // The lens's view (LENS-POST): the projection's [0][0] / [1][1] are 1 / tan(half FOV), signed by the
        // flips. The grain's seed is the view's noise frame (NG-MEASURE: frozen by FrameDeterminism), not
        // ViewNoiseFrame: grain is a display term no integrator converges, so it animates on a view without a
        // temporal method too.
        tonemap->SetLensView( glm::vec2( 1.0f / std::max( std::abs( frame.Projection[0][0] ), 1e-6f ),
                                         1.0f / std::max( std::abs( frame.Projection[1][1] ), 1e-6f ) ),
                              frame.NoiseIndex );
        const System::TonemapRenderer::Inputs inputs = tonemap->GetInputs();
        // Without an auto-exposure node the shader's AverageLuminanceTexture reads System.White; the manual exposure is
        // used then (the auto flag is off), so the value is never read as a measurement.
        const RDG::TextureRef adapted      = textures.Import( inputs.AutoExposure, "AutoExposure.Adapted" );
        const RDG::TextureRef avgLuminance = adapted.IsValid() ? adapted : textures.System.White;
        // Bloom is this graph's transient when the chain ran; otherwise the graph's system black texture with
        // zero intensity (TonemapRenderer::GraphInputs), an explicit choice rather than a stale image.
        const bool bloomProduced = textures.Transients.Bloom.IsValid();
        // The view's bloom dirt mask (UE BloomDirtMask): its image when the view names one with an intensity and
        // it is loaded, else System.Black with the mask's intensity 0 for this draw.
        RDG::TextureRef dirtMask;
        if ( const Assets::AssetHandle dirtHandle = tonemap->GetBloomDirtMask();
             bloomProduced && static_cast<uint64_t>( dirtHandle ) != 0 )
        {
            auto*            textureService = Runtime::ResourceRegistry::GetTextureService();
            const Texture2D* dirt           = textureService ? textureService->Get( dirtHandle ) : nullptr;
            if ( dirt != nullptr && dirt->GetImageHandle().IsValid() )
                dirtMask = textures.Import(
                     Runtime::GetImageService()->Share( dirt->GetImageHandle() ),
                     "Bloom.DirtMask" );
        }
        const bool dirtProduced = dirtMask.IsValid();
        // The light shafts and the lens flare follow the same rule.
        const bool                           shaftsProduced = textures.Transients.LightShafts.IsValid();
        const bool                           flareProduced  = textures.Transients.LensFlare.IsValid();
        System::TonemapRenderer::GraphInputs graphInputs{
             .Source                = source,
             .AvgLuminance          = avgLuminance,
             .Bloom                 = bloomProduced ? textures.Transients.Bloom : textures.System.Black,
             .BloomProduced         = bloomProduced,
             .BloomDirtMask         = dirtProduced ? dirtMask : textures.System.Black,
             .BloomDirtMaskProduced = dirtProduced,
             .LightShafts           = shaftsProduced ? textures.Transients.LightShafts : textures.System.Black,
             .LightShaftsProduced   = shaftsProduced,
             .LensFlare             = flareProduced ? textures.Transients.LensFlare : textures.System.Black,
             .LensFlareProduced     = flareProduced,
             .LocalExposureGrid     = textures.Transients.LocalExposureGrid.IsValid()
                                           ? textures.Transients.LocalExposureGrid
                                           : textures.System.Black3D,
             .BlurredLogLuminance   = textures.Transients.BlurredLogLuminance.IsValid()
                                           ? textures.Transients.BlurredLogLuminance
                                           : textures.System.Black,
             .ExposureFusion = textures.Transients.ExposureFusion.IsValid() ? textures.Transients.ExposureFusion
                                                                            : textures.System.Black };
        if ( !graphInputs.Source.IsValid() || !graphInputs.AvgLuminance.IsValid() ||
             !graphInputs.Bloom.IsValid() || !graphInputs.BloomDirtMask.IsValid() ||
             !graphInputs.LightShafts.IsValid() || !graphInputs.LensFlare.IsValid() ||
             !graphInputs.LocalExposureGrid.IsValid() || !graphInputs.BlurredLogLuminance.IsValid() ||
             !graphInputs.ExposureFusion.IsValid() )
        {
            LOG_ERROR( "[SceneRenderer] the tonemap is missing a graph input (no scene colour, or System.Black / "
                       "System.White is not in this graph); the tonemap pass is not recorded this frame" );
            return;
        }
        // HDR-OUTPUT p3: decided before FillMaterial, which gives the output the SDR transform when it is on.
        const bool hdrRendition = tonemap->PrepareHdrRendition();
        // THE GRADE TABLE (UE CombineLUTs) of every target this frame writes, baked at that output's headroom.
        auto* combine = m_Systems.CombineLUTs.get();
        if ( combine == nullptr )
        {
            LOG_ERROR( "[SceneRenderer] no colour-grading table system; the tonemap pass is not recorded" );
            return;
        }
        const auto bakeLUT = [&]( const float headroom, const char* lutName, const char* gradeName )
        {
            const RDG::TextureRef lut = graph.CreateTexture( System::CombineLUTsRenderer::GetLUTDesc(), lutName );
            const RDG::BufferRef  grade =
                 graph.CreateBuffer( RDG::BufferDesc{ sizeof( Graphic::FilmGradeParams ) }, gradeName );
            const Graphic::FilmGradeParams params = combine->GradeFor( headroom );
            graph.QueueBufferUpload( grade, std::as_bytes( std::span( &params, 1 ) ) );
            graph.AddPass(
                 std::format( "PostFX: CombineLUTs ({})", lutName ), RDG::PassFlags::Compute,
                 [&]( RDG::PassBuilder& pass ) { combine->DeclareBindings( pass, lut, grade ); },
                 [combine]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return combine->Record( context ); } );
            return lut;
        };
        const float outputHeadroom  = tonemap->TargetHeadroom( false );
        graphInputs.ColorGradingLUT = bakeLUT( outputHeadroom, "ColorGrading.LUT", "ColorGrading.Grade" );
        const RDG::TextureRef output = textures.Import( tonemap->GetOutputImage(), "Tonemap" );
        graph.AddPass(
             "PostFX: Tonemap", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 tonemap->FillMaterial( graphInputs );
                 tonemap->DeclareBindings( pass, graphInputs );
                 // A fullscreen triangle writes every pixel: the old contents are not loaded.
                 pass.ColorTarget( 0, output, RDG::LoadOp::DontCare() );
             },
             [tonemap]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return tonemap->Record( context ); } );
        if ( !hdrRendition )
            return;
        // THE HDR RENDITION of the same frame (a window capture of an HDR output is pending): the same pipeline,
        // inputs and values, with the HDR transform, into the second target the capture measures its peak on.
        // Nothing in this graph reads it (NeverCull: a readback root); the capture reads it back after the
        // present.
        System::TonemapRenderer::GraphInputs hdrInputs = graphInputs;
        const float                          hdrHeadroom = tonemap->TargetHeadroom( true );
        hdrInputs.ColorGradingLUT = bakeLUT( hdrHeadroom, "ColorGrading.LUT.Hdr", "ColorGrading.Grade.Hdr" );
        const RDG::TextureRef hdr = textures.Import( tonemap->GetHdrRenditionImage(), "Tonemap.HdrRendition" );
        graph.AddPass(
             "PostFX: Tonemap (HDR rendition)", RDG::PassFlags::Raster | RDG::PassFlags::NeverCull,
             [&]( RDG::PassBuilder& pass )
             {
                 tonemap->DeclareBindings( pass, hdrInputs, true );
                 pass.ColorTarget( 0, hdr, RDG::LoadOp::DontCare() );
             },
             [tonemap]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return tonemap->Record( context, true ); } );
    }

    Common::ResultStr<RDG::TextureRef> SceneRendererImpl::AddFrameFXAA( RDG::Builder&         graph,
                                                                       const RDG::TextureRef sceneColor )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::AntiAliasing );
        auto* fxaa = m_Systems.FXAA.get();
        if ( fxaa == nullptr )
            return Common::MakeError<RDG::TextureRef>( "PostFX: FXAA: the FXAA renderer is not registered" );
        const Common::ResultStr<RDG::TextureDesc> inputDesc = graph.GetTextureDesc( sceneColor );
        if ( !inputDesc )
            return Common::MakeFormattedError<RDG::TextureRef>( "PostFX: FXAA: {}", inputDesc.GetError() );
        // The scene colour again, at its extent: the spatial upscale, the SSAA downsample or the post chain read it.
        const RDG::TextureRef output = graph.CreateTexture(
             RDG::TextureDesc{ .Size = inputDesc.GetValue().Size, .Format = ViewTargetFormats::kFXAA }, "FXAA" );
        graph.AddPass(
             "PostFX: FXAA", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 fxaa->DeclareBindings( pass, sceneColor );
                 pass.ColorTarget( 0, output, RDG::LoadOp::DontCare() );
             },
             [fxaa]( RDG::PassContext& context ) -> Common::BoolResultStr { return fxaa->Record( context ); } );
        return Common::MakeSuccess( output );
    }

    Common::ResultStr<RDG::TextureRef> SceneRendererImpl::AddFrameSMAA( RDG::Builder& graph, FrameTextures& textures,
                                                                       const RDG::TextureRef sceneColor )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::AntiAliasing );
        auto* smaa = m_Systems.SMAA.get();
        if ( smaa == nullptr )
            return Common::MakeError<RDG::TextureRef>( "PostFX: SMAA: the SMAA renderer is not registered" );
        if ( const Common::BoolResultStr ready = smaa->CheckReady(); !ready )
            return Common::MakeFormattedError<RDG::TextureRef>( "PostFX: SMAA: {}", ready.GetError() );
        const Common::ResultStr<RDG::TextureDesc> inputDesc = graph.GetTextureDesc( sceneColor );
        if ( !inputDesc )
            return Common::MakeFormattedError<RDG::TextureRef>( "PostFX: SMAA: {}", inputDesc.GetError() );
        const RDG::Extent3D extent = inputDesc.GetValue().Size;
        // Every target lives within this graph, at the scene colour's extent (ViewTargetFormats kSMAAEncoded,
        // kSMAAEdges, kSMAABlend).
        const RDG::TextureRef encoded =
             graph.CreateTexture( RDG::TextureDesc{ .Size = extent, .Format = ViewTargetFormats::kSMAAEncoded },
                                  "SMAA.Encoded" );
        const RDG::TextureRef edges =
             graph.CreateTexture( RDG::TextureDesc{ .Size = extent, .Format = ViewTargetFormats::kSMAAEdges },
                                  "SMAA.Edges" );
        const RDG::TextureRef weights =
             graph.CreateTexture( RDG::TextureDesc{ .Size = extent, .Format = ViewTargetFormats::kSMAAEdges },
                                  "SMAA.Weights" );
        const RDG::TextureRef output =
             graph.CreateTexture( RDG::TextureDesc{ .Size = extent, .Format = ViewTargetFormats::kSMAABlend }, "SMAA" );
        const RDG::TextureRef area   = textures.Import( smaa->GetAreaTex(), "SMAA.AreaTex" );
        const RDG::TextureRef search = textures.Import( smaa->GetSearchTex(), "SMAA.SearchTex" );
        graph.AddPass(
             "PostFX: SMAAEncode", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 smaa->DeclareEncodeBindings( pass, sceneColor );
                 pass.ColorTarget( 0, encoded, RDG::LoadOp::DontCare() );
             },
             [smaa]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return smaa->RecordEncode( context ); } );
        // The edge shader discards pixels without an edge, so edges and weights are cleared (black) first.
        graph.AddPass(
             "PostFX: SMAAEdges", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 smaa->DeclareEdgesBindings( pass, encoded );
                 pass.ColorTarget( 0, edges, RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) );
             },
             [smaa]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return smaa->RecordEdges( context ); } );
        graph.AddPass(
             "PostFX: SMAAWeights", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 smaa->DeclareWeightsBindings( pass, edges, area, search );
                 pass.ColorTarget( 0, weights, RDG::LoadOp::ClearColor( 0.0f, 0.0f, 0.0f, 0.0f ) );
             },
             [smaa]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return smaa->RecordWeights( context ); } );
        graph.AddPass(
             "PostFX: SMAABlend", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 smaa->DeclareBlendBindings( pass, encoded, weights, edges, area );
                 pass.ColorTarget( 0, output, RDG::LoadOp::DontCare() );
             },
             [smaa]( RDG::PassContext& context ) -> Common::BoolResultStr
             { return smaa->RecordBlend( context ); } );
        return Common::MakeSuccess( output );
    }

    RDG::TextureRef SceneRendererImpl::AddFrameBackdropBlur( RDG::Builder& graph, FrameTextures& textures,
                                                             const std::vector<RDG::TextureRef>& sceneColor )
    {
        const RDG::GpuStatScope gpuStat( RDG::GpuStat::PostProcess );
        auto* backdrop = m_Systems.BackdropBlur.get();
        if ( backdrop == nullptr || sceneColor.empty() )
            return {};
        const std::optional<RDG::TextureDesc> desc = backdrop->GetPyramidDesc();
        if ( !desc )
            return {};
        // A transient of this graph, sized from this frame's view; the UI glass samples every mip of it.
        const RDG::TextureRef pyramid    = graph.CreateTexture( *desc, "BackdropBlur" );
        const RDG::TextureRef scene      = sceneColor.front();
        textures.Transients.BackdropBlur = pyramid;

        // Scene -> pyramid mip 0, then mip i-1 -> mip i: one node per dispatch, declaring the one mip it samples
        // and the one it writes.
        for ( uint32_t mip = 0; mip < desc->Mips; ++mip )
            graph.AddPass(
                 std::format( "UI: BackdropBlur{}", mip ), RDG::PassFlags::Compute, [&]( RDG::PassBuilder& pass )
                 { backdrop->DeclareDownsampleBindings( pass, scene, pyramid, mip ); },
                 [backdrop, pyramidDesc = *desc, mip]( RDG::PassContext& context ) -> Common::BoolResultStr
                 { return backdrop->RecordDownsample( context, pyramidDesc, mip ); } );
        // The UI extension point samples the pyramid: the caller declares that read on the UI passes.
        return pyramid;
    }
    void SceneRendererImpl::AddFrameLinearCapture( RDG::Builder& graph, FrameTextures& textures,
                                                   const RDG::TextureRef source, const ViewFrame& frame )
    {
        if ( !m_LinearCaptureRequested )
            return;
        m_LinearCaptureRequested = false;
        // THE MEASURE'S LINEAR IMAGE (NG-MEASURE): the post chain's input resampled to the OUTPUT extent into the
        // view's own RGBA16F image, by the scene-colour copy's full-screen draw (same RGBA16F texel, so at equal
        // extents a texel-exact copy). Published only by the recorded copy: a refused frame leaves the image null
        // (RequestLinearCapture cleared it), never the last capture passed off as this one's.
        auto* const    copy   = m_Systems.SceneColorCopy.get();
        const uint32_t width  = frame.Split.Output.Width;
        const uint32_t height = frame.Split.Output.Height;
        if ( copy == nullptr || !source.IsValid() || width == 0 || height == 0 )
        {
            LOG_ERROR( "[SceneRenderer] {}: no linear capture this frame: {}", m_ViewResources.GetName(),
                       copy == nullptr ? "no scene-colour copy system" : "the frame has no post input or no extent" );
            return;
        }
        if ( !m_LinearCaptureTarget || m_LinearCaptureTarget->GetWidth() != width ||
             m_LinearCaptureTarget->GetHeight() != height )
        {
            // Reused across captures (a measure run asks for one every step); made again only on a new extent.
            m_LinearCaptureTarget = Image2D::Create( Core::Formats::Image2DSpecification{
                 .Tag        = m_ViewResources.GetName() + ".LinearCapture",
                 .Width      = width,
                 .Height     = height,
                 .Format     = ViewTargetFormats::kSceneColorCopy,
                 .Mips       = 1,
                 .Samples    = 1,
                 .Usage      = Core::Formats::Image2DUsage::Attachment,
                 .Properties = Core::Formats::Sample } );
            if ( !m_LinearCaptureTarget )
            {
                LOG_ERROR( "[SceneRenderer] {}: no linear capture this frame: the {}x{} RGBA16F image was not made",
                           m_ViewResources.GetName(), width, height );
                return;
            }
        }
        // Left shader-readable at the graph's end: the editor reads it back after the frame.
        const RDG::TextureRef target =
             textures.Import( m_LinearCaptureTarget, "Measure.LinearCapture", RDG::Access::SampledGraphics );
        if ( !target.IsValid() )
            return; // Import logged the refusal
        graph.AddPass(
             "Measure: LinearCapture", RDG::PassFlags::Raster,
             [&]( RDG::PassBuilder& pass )
             {
                 copy->DeclareBindings( pass, source );
                 pass.ColorTarget( 0, target, RDG::LoadOp::DontCare() ); // the full-screen draw writes every texel
             },
             [this, copy, image = m_LinearCaptureTarget,
              preExposure = frame.PreExposure]( RDG::PassContext& context ) -> Common::BoolResultStr
             {
                 Common::BoolResultStr recorded = copy->Record( context );
                 if ( recorded.IsSuccess() )
                 {
                     m_LinearCaptureImage       = image;
                     m_LinearCapturePreExposure = preExposure;
                 }
                 return recorded;
             } );
    }

    void SceneRendererImpl::SetFrameDeterminism( const FrameDeterminism& determinism )
    {
        BetweenRecordings(
             [this, determinism]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::SetFrameDeterminism" );
                 m_FrameDeterminism = determinism;
             } );
    }

    void SceneRendererImpl::RequestLinearCapture()
    {
        BetweenRecordings(
             [this]
             {
                 CheckWriteBetweenRecordings( "SceneRendererImpl::RequestLinearCapture" );
                 // Null until the asked frame's copy is recorded (AddFrameLinearCapture publishes it).
                 m_LinearCaptureRequested = true;
                 m_LinearCaptureImage.reset();
             } );
    }

    std::shared_ptr<Image2D> SceneRendererImpl::GetLinearCaptureImage() const
    {
        return m_LinearCaptureImage;
    }

    float SceneRendererImpl::GetLinearCapturePreExposure() const
    {
        return m_LinearCapturePreExposure;
    }
} // namespace Desert::Graphic
