// DesertAsset {"Kind":"Shader","Guid":"8e2d6f40a1c94b7d85f3e0b9c2a71d53","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-COVERAGE - "Grass: Coverage Depth Majority" (View/GrassCoverage.hpp ORDER IN A FRAME, step 7): where
// the grass owns half of the samples or more (Grass.CoverageRecord, GrassCoverageOwnsPixel), the view's depth
// takes the dominant blade's nearest sample (reversed-Z: the largest): the pixel the merge gave the grass's
// shading word is the grass's in depth too. Every other pixel is discarded.
Shader "GrassCoverageDepthMajority"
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
        Uniform(1) utexture2D CoverageRecordTexture;
        Uniform(2) texture2DMS CoverageDepthTexture;
        #define CoverageRecordTexture usampler2D(CoverageRecordTexture, PointClampSampler)
        #define CoverageDepthTexture sampler2DMS(CoverageDepthTexture, PointClampSampler)

        // The triangle lies on the far plane (0): the written depth is never below it.
        layout(depth_greater) out float gl_FragDepth;

        void main()
        {
            const ivec2 pixel = ivec2(gl_FragCoord.xy);
            // The dominant payload lives in the visibility words, not in the record; this node reads the masks.
            const GrassCoverageRecord record =
                 GrassCoverageRecordUnpack(texelFetch(CoverageRecordTexture, pixel, 0).rg, kGrassCoverageNone);
            if (!GrassCoverageOwnsPixel(record))
                discard;
            float nearest = 0.0;
            for (int i = 0; i < GRASS_COVERAGE_SAMPLES; ++i)
                if ((record.DominantMask & (1u << uint(i))) != 0u)
                    nearest = max(nearest, texelFetch(CoverageDepthTexture, pixel, i).r);
            gl_FragDepth = nearest;
        }
    }
}
