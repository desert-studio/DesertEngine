// DesertAsset {"Kind":"Shader","Guid":"6f6c203d33f0435db2ce3f82f9d3ae14","Versions":{"SHDR":1},"Dependencies":[]}
Shader "TSRResolveHistory"
{
    Compute
    {
        // TSR.ResolveHistory, the row half of the separable history -> output resolve. Takes from UE 5.8
        // Engine/Shaders/Private/TemporalSuperResolution/TSRResolveHistory.usf what it computes - the output pixel as
        // the tone-weighted (HdrWeight) average of the history pixels around it - with this engine's kernel
        // (Common/TSRResolveKernel.glslh, its owner) instead of UE's Mitchell-Netravali; no sharpening, no output
        // mips. Only added when the history is larger than the output (TSR_WRITE_OUTPUT 0 in UpdateHistory).
        // One lane per texel of TSR.ResolveRows (Output width x History height): kTsrResolveTaps history texels of
        // its row, written as the transient's numerator and denominator (the format is the kernel header's).
        LocalSize(8, 8, 1);

        #extension GL_EXT_samplerless_texture_functions : require // texelFetch, no sampler
        #include <Common/TSRCommon.glslh>
        #include <Common/TSRResolveKernel.glslh>

        Uniform(2) texture2D CurrentHistoryTexture; // this frame's TSR.History.Color, HistoryExtent
        layout(binding = 3, rgba16f) restrict writeonly uniform image2D ResolveRowsTexture; // TSR.ResolveRows

        void main()
        {
            const ivec2 texel = ivec2(gl_GlobalInvocationID.xy);
            if (texel.x >= int(OutputSize.x) || texel.y >= int(HistorySize.y))
                return;

            const float exposure        = TsrExposure();
            const float historyX        = (float(texel.x) + 0.5) / OutputSize.x * HistorySize.x;
            const int   first           = TsrResolveFirstTap(historyX);
            const float historyToOutput = OutputSize.x / HistorySize.x;
            const int   lastColumn      = int(HistorySize.x) - 1;

            vec3  numerator          = vec3(0.0);
            float denominator        = 0.0;
            float kernelSum          = 0.0;
            float brightestTapWeight = 1.0;
            for (int i = 0; i < kTsrResolveTaps; ++i)
            {
                const int   x = first + i;
                const float k = TsrResolveKernel((float(x) + 0.5 - historyX) * historyToOutput);
                const vec3  c =
                    texelFetch(CurrentHistoryTexture, ivec2(clamp(x, 0, lastColumn), texel.y), 0).rgb * exposure;
                const float w = TsrHdrWeight(c);
                numerator += c * (k * w);
                denominator += k * w;
                kernelSum += k;
                if (k != 0.0)
                    brightestTapWeight = min(brightestTapWeight, w);
            }
            imageStore(ResolveRowsTexture, texel,
                       TsrResolveBoundRinging(numerator / kernelSum, denominator / kernelSum, brightestTapWeight));
        }
    }
}
