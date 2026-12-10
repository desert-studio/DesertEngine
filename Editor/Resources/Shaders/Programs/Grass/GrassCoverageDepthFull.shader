// DesertAsset {"Kind":"Shader","Guid":"c47a19e3b5d24f08a6e2913d7b0f5c86","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-COVERAGE - "Grass: Coverage Depth Full" (View/GrassCoverage.hpp ORDER IN A FRAME, step 3): where EVERY
// sample of the pixel is grass, the view's depth takes the farthest of them (reversed-Z: the smallest), so the
// ground under a covered pixel is not shaded. A pixel the grass covers in part keeps its ground: discarded.
Shader "GrassCoverageDepthFull"
{
    Vertex
    {
        #include <Common/FullscreenTriangle.glslh>

        void main()
        {
            gl_Position = vec4(FullscreenTriangleNdc(), 0.0, 1.0);
        }
    }

    Fragment
    {
        // C++ always acquires a variant with GRASS_COVERAGE_SAMPLES = 2, 4 or 8 (View/GrassCoverage.cpp); the
        // value here is the registration compile's only.
        #ifndef GRASS_COVERAGE_SAMPLES
        #define GRASS_COVERAGE_SAMPLES 8
        #endif
        #include <Common/GrassCoverage.glslh>

        Uniform(0) sampler PointClampSampler;
        Uniform(1) utexture2DMS CoveragePayloadTexture;
        Uniform(2) texture2DMS CoverageDepthTexture;
        #define CoveragePayloadTexture usampler2DMS(CoveragePayloadTexture, PointClampSampler)
        #define CoverageDepthTexture sampler2DMS(CoverageDepthTexture, PointClampSampler)

        // The triangle lies on the far plane (0): the written depth is never below it.
        layout(depth_greater) out float gl_FragDepth;

        void main()
        {
            const ivec2 pixel    = ivec2(gl_FragCoord.xy);
            float       farthest = 1.0;
            for (int i = 0; i < GRASS_COVERAGE_SAMPLES; ++i)
            {
                if (texelFetch(CoveragePayloadTexture, pixel, i).r == kGrassCoverageNone)
                    discard;
                farthest = min(farthest, texelFetch(CoverageDepthTexture, pixel, i).r);
            }
            gl_FragDepth = farthest;
        }
    }
}
