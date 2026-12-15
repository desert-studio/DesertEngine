#pragma once

#include <Common/Core/ResultStr.hpp>
#include <Engine/Graphic/RDG/RDGResources.hpp>

#include <memory>

namespace Desert::Graphic::RDG
{
    class Builder;
    struct ShaderBindingLayout;
} // namespace Desert::Graphic::RDG

namespace Desert::Graphic
{
    // THE EXPOSURE A VENDOR TEMPORAL UPSCALER TAKES (FSR 3.1 `exposure`; the same input DLSS and XeSS name): THE
    // MULTIPLIER THE COMPOSITE TONEMAPS THE FRAME WITH. A vendor SDK accumulates in its own tonemapped space around
    // that number and states the rule itself (FidelityFX-SDK docs/techniques/super-resolution-upscaler.md: "The
    // exposure value should match that which the application uses during any subsequent tonemapping passes").
    // One law, the composite's own (SceneComposite.shader, BloomSetup.shader, LEFusionSetup.shader):
    //     exposure = scale / max( luminance.g, 1e-4 )
    // with the two operands of TemporalUpscalerInputs (Exposure, ExposureScale): auto exposure hands AutoExposure's
    // 1x1 (.g = the adapted luminance x 2^-compensation) and kExposureMiddleGrey; manual exposure hands unit
    // luminance and the manual multiplier. This pass has no number of its own. The engine's own temporal chain
    // (TemporalSuperResolution, every engine method) weighs its samples by a constant instead (MakeTsrParams,
    // WeightExposure) and never reads it. Vendor-neutral, so every vendor implementation shares it instead of each
    // writing its own.
    //
    // One compute node "UpscalerExposure" writing a 1x1 R32F transient (the returned ref). An object, not a free
    // function, because it owns its pipeline (made on first record), like SupersampleResolve. Error (named) when
    // @p luminance is not a texture of the graph or @p scale is not above zero.
    class UpscalerExposure
    {
    public:
        UpscalerExposure();
        ~UpscalerExposure();
        UpscalerExposure( const UpscalerExposure& )            = delete;
        UpscalerExposure& operator=( const UpscalerExposure& ) = delete;

        [[nodiscard]] Common::ResultStr<RDG::TextureRef> AddPass( RDG::Builder& graph, RDG::TextureRef luminance,
                                                                  float scale ) const;

    private:
        struct PipelineHolder;
        std::unique_ptr<PipelineHolder> m_Pipeline;
    };

    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& UpscalerExposureLayout();
} // namespace Desert::Graphic
