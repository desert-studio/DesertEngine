#pragma once

#include <Engine/Core/ShaderCompiler/ShaderVariant.hpp>
#include <Engine/Graphic/RDG/RDGBindingDecl.hpp>
#include <Engine/Graphic/View/TemporalUpscaler.hpp>
#include <Engine/Graphic/View/TemporalAALayout.hpp>

#include <glm/glm.hpp>

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

namespace Desert::Graphic
{
    class ComputePipeline;

    // TAA1-B. The engine's own temporal resolve (UE: TemporalAA.usf), both methods in one class: TAA resolves at
    // RenderExtent (Native; Supersample, where SupersampleResolve follows it), TAAU reconstructs OutputExtent from
    // a smaller RenderExtent. One compute node "TemporalAA" (Programs/TemporalAA/TemporalAA.shader) per frame.
    //
    // TWO OUTPUTS OF ONE DISPATCH. The node writes the new history (HistoryRefs::Current, never touched again this
    // frame: next frame reprojects exactly what was resolved) and, at the same extent and with the same pixels,
    // the post chain's input — a graph transient "TAA.Output" returned in TemporalUpscalerOutputs::SceneColor. The
    // overlays drawn after the temporal pass (Debug, UI) draw into that transient; drawn into the history they
    // would be smeared into the following frames, and their blend would overwrite the history's alpha (the
    // anti-ghost sign, the still-frame count, the CLOSED mark). The two writes are therefore not a duplicate: the
    // post input is a graph transient the RDG aliases, the history is the one target that persists. GRASS-ZERO D8
    // (return the history as the post input) waits for SceneRenderer AddFrameTemporal to give the overlays their
    // own target where nothing after the resolve made one (overlay.Color = resolvedColor).
    //
    // FOUR HISTORIES (HistoryDescs, one TemporalHistory set: made and reset together), all at the resolve extent:
    //   - the colour ("TAA.History", RGBA16F; alpha the anti-ghost flag as its sign, the still-frame count or the
    //     CLOSED-cycle mark as its magnitude);
    //   - the anti-flicker envelope ("TAA.FlickerEnvelope", RGBA16F: the luma box's min / max over the last closed
    //     temporal cycle and over the open one, TemporalAAParams::CycleLength frames each,
    //     Common/TemporalAntiFlicker.glslh), which widens the history clamp on STILL thin geometry
    //     (ThinGeometryCoverage foliage) so a sub-pixel blade's converged history is not clamped to one jittered
    //     frame's box (GRASS-STABLE D6), and says whether a pixel's box stays inside the range of its last cycle;
    //   - the cycle accumulator ("TAA.CycleAccum", RGBA16F: the weighted sum of the filtered frames of the open
    //     cycle and the sum of the weights). The jitter and every per-frame noise repeat together every CycleLength
    //     frames (ViewFrame::NoiseCycleLength), so a pixel at rest through a whole cycle closes it into the exact
    //     mean of one sample sequence, which then stands as its history and output until the next cycle closes
    //     (TAA-CYCLE D1: no running mean of a jittered frame stands still);
    //   - the travel ("TAA.CycleTravel", RG16F: the luma box's travel over the closed cycle and over the open one,
    //     Common/TemporalAntiFlicker.glslh THE STORED TRAVEL): the unit the rest test of the accumulator judges a
    //     box against, measured over the history alone, never from the frame it judges (GRASS-ZERO D1). Two
    //     values: the closed cycle's stands for the whole next cycle while the open one runs.
    // Cost: three RGBA16F image pairs, 2 x 29.5 MB each at 2560x1440, and one RG16F pair, 2 x 14.7 MB; per pixel
    // two more 8-byte and one 4-byte fetch and store than the colour alone, and nine R8 fetches.
    //
    // TAA QUALITY is a shader variant (TAA_QUALITY=0/1/2, ShaderVariant defines): one pipeline per level, made on
    // first use; a quality change switches pipeline and keeps the history (ViewFrame.hpp, TemporalAAQuality).
    class TemporalAA final : public ITemporalUpscaler
    {
    public:
        // @p method TAA or TAAU; CreateTemporalUpscaler is the one caller and never passes None.
        explicit TemporalAA( TemporalMethod method );
        ~TemporalAA() override;

        [[nodiscard]] std::string_view DebugName() const override;
        [[nodiscard]] TemporalMethod   Method() const override
        {
            return m_Method;
        }

        [[nodiscard]] bool                            Supports( const ResolutionSplit& split ) const override;
        [[nodiscard]] std::vector<HistoryTextureDesc>
        HistoryDescs( const ResolutionSplit&                      split,
                      const Common::Scalability::ResolvedQuality& quality ) const override;
        [[nodiscard]] Common::ResultStr<TemporalUpscalerOutputs>
        AddPasses( RDG::Builder& graph, const ViewFrame& frame,
                   const TemporalUpscalerInputs& inputs ) const override;

        // The extent the resolve writes at @p split: Output for TAAU, Render for TAA (equal at Native; under
        // Supersample the downsample follows at Render).
        [[nodiscard]] RDG::Extent3D ResolveExtent( const ResolutionSplit& split ) const;

        // The permutation of quality @p quality (TAA_QUALITY=<quality>), cooked: ShippedByCook - the one statement
        // PipelineFor acquires and ProgramVariants lists.
        [[nodiscard]] static Core::ShaderVariant QualityVariant( uint32_t quality );
        // Every quality's permutation of "TemporalAA", cooked by the package (PackageCook CookShaderVariants).
        [[nodiscard]] static std::vector<Core::CookedProgramVariant> ProgramVariants();

    private:
        // The pipeline of @p quality, created on first use (record time). Null with @p error set when the
        // variant does not compile or the pipeline is refused.
        [[nodiscard]] std::shared_ptr<ComputePipeline> PipelineFor( TemporalAAQuality quality,
                                                                    std::string&      error ) const;

        TemporalMethod                                          m_Method;
        mutable std::mutex                                      m_PipelineMutex;
        mutable std::array<std::shared_ptr<ComputePipeline>, 3> m_Pipelines{};
    };

    // The parameters of this frame's resolve (pure; the suite pins the values the shader relies on).
    [[nodiscard]] TemporalAAParams MakeTemporalAAParams( const ViewFrame& frame, RDG::Extent3D output );

    // The binding layout of TemporalAA.shader as the graph sees it — the C++ mirror of the shader's declarations.
    // The ShaderCacheKey suite pins it against the compiled shader's reflection (MakeShaderBindingLayout), and the
    // backend re-validates it at record time, so the two cannot drift silently.
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& TemporalAALayout();

    // The same for SupersampleResolve.shader (AddSupersampleResolve's two separable passes).
    [[nodiscard]] const std::shared_ptr<const RDG::ShaderBindingLayout>& SupersampleResolveLayout();
} // namespace Desert::Graphic
