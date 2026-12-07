// DesertAsset {"Kind":"Shader","Guid":"776fc7073b084c7f9be8f5f48f72ccea","Versions":{"SHDR":1},"Dependencies":[]}
Shader "TSRResolveHistoryVertical"
{
    Compute
    {
        // TSR.ResolveHistoryVertical, the column half of the separable history -> output resolve (after
        // TSR.ResolveHistory, the row half; the kernel and the transient's format are Common/TSRResolveKernel.glslh's).
        // One lane per output pixel: kTsrResolveTaps texels of its column of TSR.ResolveRows, the numerator and the
        // denominator folded alike, then their ratio back out of the TSR working space.
        LocalSize(8, 8, 1);

        #extension GL_EXT_samplerless_texture_functions : require // texelFetch, no sampler
        #include <Common/TSRCommon.glslh>
        #include <Common/TSRResolveKernel.glslh>

        Uniform(2) texture2D ResolveRowsTexture; // TSR.ResolveRows, Output width x History height
        layout(binding = 3, rgba16f) restrict writeonly uniform image2D OutputTexture;

        void main()
        {
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            if (any(greaterThanEqual(pixel, ivec2(OutputSize))))
                return;

            const float exposure        = TsrExposure();
            const float historyY        = (float(pixel.y) + 0.5) / OutputSize.y * HistorySize.y;
            const int   first           = TsrResolveFirstTap(historyY);
            const float historyToOutput = OutputSize.y / HistorySize.y;
            const int   lastRow         = int(HistorySize.y) - 1;

            vec4  sum                = vec4(0.0);
            float kernelSum          = 0.0;
            float brightestTapWeight = 1.0;
            for (int i = 0; i < kTsrResolveTaps; ++i)
            {
                const int   y   = first + i;
                const float k   = TsrResolveKernel((float(y) + 0.5 - historyY) * historyToOutput);
                const vec4  row = texelFetch(ResolveRowsTexture, ivec2(pixel.x, clamp(y, 0, lastRow)), 0);
                sum += row * k;
                kernelSum += k;
                if (k != 0.0)
                    brightestTapWeight = min(brightestTapWeight, row.a);
            }
            const vec4 bounded = TsrResolveBoundRinging(sum.rgb / kernelSum, sum.a / kernelSum, brightestTapWeight);
            imageStore(OutputTexture, pixel,
                       vec4(max(bounded.rgb, vec3(0.0)) / (max(bounded.a, kTsrResolveMinWeight) * exposure), 1.0));
        }
    }
}
