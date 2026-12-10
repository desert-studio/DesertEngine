#pragma once

#include <Engine/Graphic/Systems/RenderSystem.hpp>

#include <Engine/Graphic/Renderer.hpp>
#include <Engine/Graphic/RDG/RDGBuilder.hpp>
#include <Engine/Graphic/ShaderBindingLayoutCache.hpp>

namespace Desert::Graphic::System
{
    // SMAA 1x post-process (GRASS-COVERAGE D9; 4 passes: encode -> edge detection -> blend-weight calculation ->
    // neighborhood blending). Reads the HDR scene colour at the render extent, encodes it into the [0, 1) values
    // the passes were written for (Programs/FXAA/PostAAEncoding.glslh) and writes the decoded anti-aliased scene
    // colour into a graph transient of ViewTargetFormats::kSMAABlend, before any upscale (SceneRenderer::
    // AddFrameTemporal -> AddFrameSMAA). Runs only when this machine's post AA is SMAA. Uses the precomputed
    // AreaTex/SearchTex LUTs (the official bytes, embedded). Owns its pipelines and the LUTs: no frame image.
    // The Encode shader's parameters: the one spelling the pass binds and Initialize checks.
    struct SMAAEncodeShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, SceneColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        static constexpr std::array kAll{ RDG::Erase( SceneColorTexture ), RDG::Erase( LinearClampSampler ) };
    };

    // The Edges shader's parameters: the one spelling the pass binds and Initialize checks.
    struct SMAAEdgesShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, ColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        static constexpr std::array kAll{ RDG::Erase( ColorTexture ), RDG::Erase( LinearClampSampler ) };
    };

    // The Weights shader's parameters: the one spelling the pass binds and Initialize checks.
    struct SMAAWeightsShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, EdgesTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, AreaTexture );
        DESERT_SHADER_PARAMETER( Texture, SearchTexture );
        static constexpr std::array kAll{ RDG::Erase( EdgesTexture ), RDG::Erase( LinearClampSampler ), RDG::Erase( AreaTexture ), RDG::Erase( SearchTexture ) };
    };

    // The Blend shader's parameters: the one spelling the pass binds and Initialize checks.
    struct SMAABlendShaderParameters
    {
        DESERT_SHADER_PARAMETER( Texture, ColorTexture );
        DESERT_SHADER_PARAMETER( Sampler, LinearClampSampler );
        DESERT_SHADER_PARAMETER( Texture, BlendTexture );
        DESERT_SHADER_PARAMETER( Texture, EdgesTexture );
        DESERT_SHADER_PARAMETER( Texture, AreaTexture );
        static constexpr std::array kAll{ RDG::Erase( ColorTexture ), RDG::Erase( LinearClampSampler ), RDG::Erase( BlendTexture ), RDG::Erase( EdgesTexture ), RDG::Erase( AreaTexture ) };
    };

    class SMAARenderer final : public RenderSystem
    {
    public:
        using RenderSystem::RenderSystem;

        virtual Common::BoolResultStr Initialize() override;

        // Each pass is a raster node of the frame graph (SceneRendererFramePostFX.cpp "PostFX: SMAA*"), which
        // opens the render pass on the step's output. Every target - the encoded colour, the edges, the blend
        // weights and the output - is a transient of that graph at the scene colour's extent; the renderer keeps
        // no image for them. Error (named) when a LUT or a pipeline is missing.
        [[nodiscard]] Common::BoolResultStr CheckReady() const;
        // Every Declare* adds block 0 to the node's setup; its Record* draws from that block only.
        // Pass 0, into the encoded target (ViewTargetFormats::kSMAAEncoded): @p sceneColor encoded.
        void DeclareEncodeBindings( RDG::PassBuilder& pass, RDG::TextureRef sceneColor ) const;
        [[nodiscard]] Common::BoolResultStr RecordEncode( const RDG::PassContext& context );
        // Pass 1, into the edges target the node declared: edge detection on @p input (the encoded colour).
        void DeclareEdgesBindings( RDG::PassBuilder& pass, RDG::TextureRef input ) const;
        [[nodiscard]] Common::BoolResultStr RecordEdges( const RDG::PassContext& context );
        // Pass 2, into the weights target: blend weights from @p edges + AreaTex + SearchTex.
        void DeclareWeightsBindings( RDG::PassBuilder& pass, RDG::TextureRef edges, RDG::TextureRef area,
                                     RDG::TextureRef search ) const;
        [[nodiscard]] Common::BoolResultStr RecordWeights( const RDG::PassContext& context );
        // Pass 3, into the output target (ViewTargetFormats::kSMAABlend): neighbourhood blending of @p input (the
        // encoded colour) with @p weights, decoded (@p edges and @p area are the shader's diagnostic views).
        void DeclareBlendBindings( RDG::PassBuilder& pass, RDG::TextureRef input, RDG::TextureRef weights,
                                   RDG::TextureRef edges, RDG::TextureRef area ) const;
        [[nodiscard]] Common::BoolResultStr RecordBlend( const RDG::PassContext& context );

        [[nodiscard]] const std::shared_ptr<Image2D>& GetAreaTex() const
        {
            return m_AreaTex;
        }
        [[nodiscard]] const std::shared_ptr<Image2D>& GetSearchTex() const
        {
            return m_SearchTex;
        }

    private:
        void LoadLUTs();

        std::shared_ptr<GraphicsPipeline> m_EncodePipeline;
        std::shared_ptr<GraphicsPipeline> m_EdgesPipeline;
        std::shared_ptr<GraphicsPipeline> m_WeightsPipeline;
        std::shared_ptr<GraphicsPipeline> m_BlendPipeline;
        // The four pipelines' shaders' layouts, kept between frames (keyed on GetSpecification().Shader).
        mutable ShaderBindingLayoutCache m_EncodeLayout;
        mutable ShaderBindingLayoutCache m_EdgesLayout;
        mutable ShaderBindingLayoutCache m_WeightsLayout;
        mutable ShaderBindingLayoutCache m_BlendLayout;

        std::shared_ptr<Image2D> m_AreaTex;
        std::shared_ptr<Image2D> m_SearchTex;
    };
} // namespace Desert::Graphic::System
