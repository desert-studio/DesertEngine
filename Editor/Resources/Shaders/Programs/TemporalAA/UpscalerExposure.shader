// DesertAsset {"Kind":"Shader","Guid":"986d26a6f61441df87448005a93032af","Versions":{"SHDR":1},"Dependencies":[]}
Shader "UpscalerExposure"
{
    Compute
    {
        // The exposure image a vendor temporal upscaler takes (Graphic::UpscalerExposure, UpscalerExposure.hpp): 1x1,
        // THE MULTIPLIER THE COMPOSITE TONEMAPS THIS FRAME WITH, by the composite's own law
        // (SceneComposite.shader): ExposureScale / LuminanceTexture.g. Auto exposure hands AutoExposure's 1x1 (.g =
        // the adapted luminance x 2^-compensation, AEAverage.shader) and scale 1 (SceneRenderer.cpp says why); manual exposure hands unit
        // luminance and the manual multiplier (TemporalUpscalerInputs::Exposure / ExposureScale). The pass has no
        // number of its own (FidelityFX-SDK super-resolution-upscaler.md: "The exposure value should match that
        // which the application uses during any subsequent tonemapping passes").
        // NOT divided by ViewFrame::PreExposure: FSR3 (dispatch.preExposure) and DLSS (sl preExposure) receive the
        // pre-exposure themselves and divide it out of the colour BEFORE this exposure (UE hands DLSS the absolute
        // eye-adaptation exposure next to View.PreExposure the same way).

        LocalSize(1, 1, 1);

        // Shared sampler states (UE's shared samplers): every input below is a separate texture read through one
        // of these, bound once by the pass; a same-name macro after each texture keeps the sampled form.
        Uniform(2) sampler PointClampSampler;
        Uniform(0) texture2D LuminanceTexture;
        #define LuminanceTexture sampler2D(LuminanceTexture, PointClampSampler)
        layout(binding = 1, r32f) restrict writeonly uniform image2D ExposureTexture;

        // The C++ side is ShaderPush::UpscalerExposure (generated), filled by Graphic::UpscalerExposure::AddPass.
        PushConstant PushConstants
        {
            float ExposureScale; // the composite's scale over the luminance: 1 (auto) or the manual multiplier
        };

        void main()
        {
            const float luminance = texelFetch(LuminanceTexture, ivec2(0), 0).g;
            imageStore(ExposureTexture, ivec2(0), vec4(ExposureScale / max(luminance, 1e-4), 0.0, 0.0, 0.0));
        }
    }
}
