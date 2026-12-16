#pragma once

#include <Engine/Graphic/Systems/RenderSystem.hpp>
#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/Image.hpp>
#include <Engine/Graphic/Pipeline.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/ShaderResources/StorageBuffer.hpp>
#include <Engine/Graphic/PostProcessing/AutoExposureRules.hpp>
#include <Engine/Graphic/PostProcessing/LocalExposureRules.hpp>

#include <array>
#include <memory>

namespace Desert::Graphic::System
{
    // The view's metering (UE AutoExposureSpeedUp / SpeedDown in stops per second, Min/Max brightness as
    // luminance, Low/High percent of the histogram in %, clamped to [1, 99] with Low <= High by
    // MakeAutoExposureWindow).
    struct AutoExposureParams
    {
        float SpeedUp     = 3.0f;
        float SpeedDown   = 1.0f;
        float MinLuma     = 0.02f;
        float MaxLuma     = 8.0f;
        float LowPercent  = 10.0f;
        float HighPercent = 90.0f;
    };

    // Eye-adaptation via a COMPUTE log-luminance histogram (UE/Frostbite-style): each frame clears a
    // 256-bin histogram, builds it from the full HDR scene (atomic adds), then resolves it to an average
    // luminance with percentile clipping (rejects bright/dark outliers) and temporally adapts a 1x1
    // luminance image that tonemap turns into exposure. Replaces the old 8x8-grid fragment pass. Runs in
    // the explicit post-process chain (before tonemap), outside any render pass.
    // The Clear shader's parameters: the one spelling the pass binds and Initialize checks.
    struct AutoExposureClearShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, Histogram );
        static constexpr std::array kAll{ RDG::Erase( Histogram ) };
    };

    // The Histogram shader's parameters: the one spelling the pass binds and Initialize checks.
    struct AutoExposureHistogramShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageBuffer, Histogram );
        static constexpr std::array kAll{ RDG::Erase( SceneColorTexture ), RDG::Erase( PointClampSampler ), RDG::Erase( Histogram ) };
    };

    // The Average shader's parameters: the one spelling the pass binds and Initialize checks.
    struct AutoExposureAverageShaderParameters
    {
        DESERT_SHADER_PARAMETER( StorageBuffer, Histogram );
        DESERT_SHADER_PARAMETER( Texture, PreviousLuminanceTexture );
        DESERT_SHADER_PARAMETER( Sampler, PointClampSampler );
        DESERT_SHADER_PARAMETER( StorageTexture, OutLuminanceTexture );
        DESERT_SHADER_PARAMETER( StorageBuffer, Readback );
        static constexpr std::array kAll{ RDG::Erase( Histogram ), RDG::Erase( PreviousLuminanceTexture ), RDG::Erase( PointClampSampler ), RDG::Erase( OutLuminanceTexture ), RDG::Erase( Readback ) };
    };

    class AutoExposureRenderer final : public RenderSystem
    {
    public:
        using RenderSystem::RenderSystem;

        virtual Common::BoolResultStr Initialize() override;

        // The histogram's bins: one uint per bin, 256 bins (AEHistogram*.shader `uint Bins[256]`).
        static constexpr uint32_t kBins           = 256;
        static constexpr uint64_t kHistogramBytes = kBins * sizeof( uint32_t );
        // The histogram is a transient of each frame graph (Builder::CreateBuffer with this desc): it is written
        // and read within one frame (Clear -> Histogram -> Average) and nothing reads it the next frame.
        static RDG::BufferDesc GetHistogramDesc()
        {
            return RDG::BufferDesc{ .Bytes = kHistogramBytes };
        }

        // Three compute nodes of the frame graph (SceneRendererFramePostFX.cpp "PostFX: AutoExposure*"). Prepare
        // runs when the graph is built: it advances the 1x1 ping-pong, so GetAdaptedLuminanceImage() is the image
        // this frame's RecordAverage writes and GetPreviousLuminanceImage() the one it adapts from. False:
        // nothing to record (no scene colour or pipelines), and the ping-pong does not move.
        bool Prepare();
        // Each node's SETUP declares its one block (block 0; the pipeline is the only other route, no material)
        // and its EXEC dispatches from that block plus this frame's push constants.
        // 1) Zero @p histogram ("Histogram", StorageWrite).
        void DeclareClearBindings( RDG::PassBuilder& pass, RDG::BufferRef histogram ) const;
        [[nodiscard]] Common::BoolResultStr RecordClear( const RDG::PassContext& context );
        // 2) Histogram of @p scene (texelFetch, so PointClamp), atomic adds into @p histogram. @p width x @p
        // height
        //    is the scene's size this frame (one thread per texel).
        void DeclareHistogramBindings( RDG::PassBuilder& pass, RDG::TextureRef scene,
                                       RDG::BufferRef histogram ) const;
        [[nodiscard]] Common::BoolResultStr RecordHistogram( const RDG::PassContext& context, uint32_t width,
                                                             uint32_t height );
        // 3) Percentile-clipped average + temporal adaptation: reads @p histogram, samples @p previous (the
        //    imported GetPreviousLuminanceImage(), PointClamp at its one texel), writes @p adapted (the imported
        //    GetAdaptedLuminanceImage()).
        //    Also writes the adapted luminance into @p readback (ImportReadback) for the CPU.
        void DeclareAverageBindings( RDG::PassBuilder& pass, RDG::BufferRef histogram, RDG::TextureRef previous,
                                     RDG::TextureRef adapted, RDG::BufferRef readback ) const;
        // The per-frame host-readable copy of the adapted luminance, imported into this frame's graph (invalid
        // ref + LOG_ERROR when the import fails).
        [[nodiscard]] RDG::BufferRef ImportReadback( RDG::Builder& graph );
        // The adapted luminance the Average pass wrote FramesInFlight frames ago into this frame's copy (UE
        // FViewInfo::UpdatePreExposure). Call before this frame's graph binds the copy. 0 = nothing written yet.
        [[nodiscard]] float                 ReadBackAdaptedLuminance();
        // The measured luminance (percentile-trimmed average before clamp and adaptation) of the same read-back;
        // 0 when none was written or the histogram was empty.
        [[nodiscard]] float GetLastMeasuredLuminance() const
        {
            return m_LastMeasuredLuminance;
        }
        [[nodiscard]] Common::BoolResultStr RecordAverage( const RDG::PassContext& context );

        [[nodiscard]] std::shared_ptr<Image2D> GetSceneColorImage() const
        {
            const auto scene = m_TargetFramebuffer.lock();
            return scene ? scene->GetColorAttachmentImage() : nullptr;
        }
        [[nodiscard]] const std::shared_ptr<Image2D>& GetPreviousLuminanceImage() const
        {
            return m_LumImage[1 - m_ReadIndex];
        }
        void Resize( uint32_t, uint32_t )
        {
        } // histogram + 1x1 buffers are viewport-independent

        // The adapted luminance IS a temporal history — see IRenderSystem::OnSceneReplaced, kind 1 — and
        // the one it now holds belongs to a world that is gone. Adapting out of it would be a ~1 s ramp
        // from the old scene's brightness, which is right when a player walks out of a cave and wrong when
        // a level is loaded. Handled as a one-frame snap rather than by writing the 1x1 image from the CPU:
        // the adaptation is UE's log2 law on the GPU (AEAverage AdaptLog2), so an effectively infinite speed with
        // an exponential slope of 1 for one dispatch lands exactly on the new scene's own measured luminance.
        void OnSceneReplaced() override
        {
            m_SnapNextAdaptation = true;
        }

        // Camera cut — see IRenderSystem::OnTemporalHistoryReset. The same one-dispatch snap: the first
        // frame after the cut is exposed for what it shows, not ramped from what the frames before it did.
        void OnTemporalHistoryReset() override
        {
            m_SnapNextAdaptation = true;
        }

        // SETTLED EXPOSURE without a cut (SceneRenderer::SettleExposure, UE bResetExposure): the same one-dispatch
        // snap, and every other history is kept.
        void SettleAdaptation()
        {
            m_SnapNextAdaptation = true;
        }

        // The world's step this frame (Core::WorldTime::GetDeltaSeconds): the eye adapts in game time, so
        // it holds on pause and follows dilation, as UE's eye adaptation does.
        void SetDeltaSeconds( float seconds )
        {
            m_DeltaSeconds = seconds;
        }

        // This frame's ViewFrame::PreExposure (> 0): the scene colour the histogram reads is stored multiplied by it.
        void SetPreExposure( float preExposure )
        {
            m_PreExposure = preExposure;
        }
        // Local exposure (UE PostProcessEyeAdaptation.usf:202-248): the Average pass also resolves the histogram's
        // AverageLocalExposure into the readback; pre-exposure multiplies by it (UE EyeAdaptation.cpp:1559,1587).
        void SetLocalExposure( const LocalExposureParams& params, float logMiddleGrey )
        {
            m_LocalExposure        = params;
            m_LocalExposureLogGrey = logMiddleGrey;
        }
        // The AverageLocalExposure read back with the adapted luminance (1 when none was written or identity).
        [[nodiscard]] float GetLastAverageLocalExposure() const
        {
            return m_LastAverageLocalExposure;
        }
        void SetParams( const AutoExposureParams& params )
        {
            m_Params = params;
            m_Window = MakeAutoExposureWindow( params.LowPercent, params.HighPercent );
        }
        // The window this frame meters with (its tails clamped as UE clamps them).
        [[nodiscard]] const AutoExposureWindow& GetWindow() const
        {
            return m_Window;
        }

        // UE's exposure compensation (PostProcessSettings::AutoExposureBias + the compensation curve): AEAverage
        // writes the adapted average over 2^(bias + curve(EV100)) into .g of the adapted image (and into the
        // read-back), the luminance every exposure is computed from; .r stays the smoothing state.
        void SetCompensation( float bias, int curveKeys, const glm::vec4& curveEV100, const glm::vec4& curveBias )
        {
            m_CompensationBias = bias;
            m_CurveKeys        = curveKeys;
            m_CurveEV100       = curveEV100;
            m_CurveBias        = curveBias;
        }

        // The 1x1 image holding the latest adapted luminance (sampled by tonemap); after Prepare, the one this
        // frame writes.
        const std::shared_ptr<Image2D>& GetAdaptedLuminanceImage() const
        {
            return m_LumImage[m_ReadIndex];
        }

    private:
        bool CreateResources();

        // History (read by the next frame's Average and by the tonemap): stays external, imported every frame.
        std::array<std::shared_ptr<Image2D>, 2> m_LumImage; // ping-pong 1x1
        // Per-frame-in-flight (not persistent): each frame's copy is read back FramesInFlight frames later.
        std::shared_ptr<ShaderResources::StorageBuffer> m_Readback;
        RDG::ExternalBuffer                             m_ReadbackImport;

        std::shared_ptr<ComputePipeline> m_ClearPipeline;
        std::shared_ptr<ComputePipeline> m_HistogramPipeline;
        std::shared_ptr<ComputePipeline> m_AveragePipeline;
        mutable ShaderBindingLayoutCache m_ClearLayout; // the three shaders' layouts, kept between frames
        mutable ShaderBindingLayoutCache m_HistogramLayout;
        mutable ShaderBindingLayoutCache m_AverageLayout;

        int m_ReadIndex = 0; // holds the latest adapted luminance; Prepare points it at this frame's write
        // Set by OnSceneReplaced, OnTemporalHistoryReset and SettleAdaptation; consumed and cleared by the next
        // RecordAverage — see OnSceneReplaced.
        bool               m_SnapNextAdaptation = false;
        AutoExposureParams m_Params;
        AutoExposureWindow m_Window =
             MakeAutoExposureWindow( AutoExposureParams{}.LowPercent, AutoExposureParams{}.HighPercent );
        float               m_LastMeasuredLuminance = 0.0f;
        float m_DeltaSeconds       = 0.0f;
        float m_PreExposure        = 1.0f;
        LocalExposureParams m_LocalExposure;
        float               m_LocalExposureLogGrey     = -2.4739312f;
        float               m_CompensationBias         = 0.0f;
        int                 m_CurveKeys                = 0;
        glm::vec4           m_CurveEV100{ 0.0f };
        glm::vec4           m_CurveBias{ 0.0f };
        float               m_LastAverageLocalExposure = 1.0f;
    };
} // namespace Desert::Graphic::System
