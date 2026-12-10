#pragma once

#include <Engine/Graphic/Systems/RenderSystem.hpp>

#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/RDG/RDGShaderParameters.hpp>

#include <Engine/Graphic/Materials/PostProcessing/MaterialFXAA.hpp>

namespace Desert::Graphic::System
{
    // The FXAA shader's parameters: the one spelling C++ binds and Initialize checks against the shader.
    struct FXAAShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        static constexpr std::array kAll{ RDG::Erase( SceneColorTexture ), RDG::Erase( LinearClampSampler ) };
    };

    // FXAA post-process pass (GRASS-COVERAGE D9): reads the HDR scene colour at the render extent and writes its
    // anti-aliased copy into a graph transient of ViewTargetFormats::kFXAA (the scene colour's format), before any
    // upscale (SceneRenderer::AddFrameTemporal -> AddFrameFXAA "PostFX: FXAA"; the shader filters in the
    // reversible encoding of Programs/FXAA/PostAAEncoding.glslh). Owns its pipeline only: no image of its own.
    class FXAARenderer final : public RenderSystem
    {
    public:
        using RenderSystem::RenderSystem;

        virtual Common::BoolResultStr Initialize() override;

        // SETUP of "PostFX: FXAA": declares the node's one block (block 0) - @p input (the scene colour) as
        // SceneColorTexture, sampled linear and clamped; the material is the other route. Not initialised: nothing
        // is declared and Record refuses.
        void DeclareBindings( RDG::PassBuilder& pass, RDG::TextureRef input ) const;
        // Records the fullscreen FXAA inside the render pass the frame graph opens on the node's output, drawing
        // the block DeclareBindings declared.
        [[nodiscard]] Common::BoolResultStr Record( const RDG::PassContext& context );

    private:
        std::shared_ptr<GraphicsPipeline> m_Pipeline;
        // The block layout, derived from the pipeline's shader's reflection once per compile (not per frame).
        mutable ShaderBindingLayoutCache  m_BindingLayout;
        std::unique_ptr<MaterialFXAA>     m_MaterialFXAA;
    };
} // namespace Desert::Graphic::System
