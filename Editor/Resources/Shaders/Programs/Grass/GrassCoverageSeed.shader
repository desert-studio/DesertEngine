// DesertAsset {"Kind":"Shader","Guid":"5b0e8c1d7a2f4e6b9c3d1a8f0e7b2c41","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-COVERAGE - "Grass: Coverage Seed" (View/GrassCoverage.hpp ORDER IN A FRAME, step 1): every sample of
// Grass.CoverageDepth takes the view's prepassed depth, every sample of Grass.CoveragePayload the empty payload.
// The grass raster then tests each of its samples against the view, as the one-sample raster did.
Shader "GrassCoverageSeed"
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
        Uniform(1) texture2D ViewDepthTexture; // reversed-Z, the G-buffer's depth at the coverage's extent
        #define ViewDepthTexture sampler2D(ViewDepthTexture, PointClampSampler)

        layout(location = 0) out uint oCoveragePayload;

        void main()
        {
            // No sample shading: the one value goes to every covered sample of the pixel.
            oCoveragePayload = kGrassCoverageNone;
            gl_FragDepth     = texelFetch(ViewDepthTexture, ivec2(gl_FragCoord.xy), 0).r;
        }
    }
}
