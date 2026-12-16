// DesertAsset {"Kind":"Shader","Guid":"f13b7c95e0a846d2b7c1d4e8a96f20b7","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-COVERAGE - "Grass: Coverage Classify" (View/GrassCoverage.hpp ORDER IN A FRAME, step 4): per pixel, the
// grass samples grouped by blade (GrassCoverageSameBlade); the dominant blade owns the most samples (a tie goes
// to the nearer), the second the next most. The dominant's nearest sample goes into the grass visibility words
// the resolves read, the masks and the grass count into Grass.CoverageRecord. A pixel with no grass sample gets
// record 0 and its word stays as cleared.
Shader "GrassCoverageClassify"
{
    Compute
    {
        LocalSize(8, 8, 1);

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
        layout(binding = 3, rg32ui) restrict writeonly uniform uimage2D CoverageRecord;

        // The grass visibility buffer as 32-bit words (VisibilityClassify.shader's view of it): Words[0], Words[1]
        // the extent, the pixels' 64-bit words from word 4 on - the low half the payload, the high half the
        // depth's bits (Common/VisibilityBuffer.glslh DesertPackVisibility).
        Buffer(4) Visibility
        {
            uint Words[];
        };
        // The G-buffer's depth after the base pass (reversed-Z). The raster's seed held only the early-Z's
        // occluders, so a mesh it lacked (a thin fence post, a wall small on screen) was drawn in front of grass
        // samples it hides; those samples are not the grass's. Where no such mesh is, this depth is the seed's or
        // "Grass: Coverage Depth Full"'s farthest grass sample, never nearer than a grass sample.
        Uniform(5) texture2D ViewDepthTexture;
        #define ViewDepthTexture sampler2D(ViewDepthTexture, PointClampSampler)

        // Does a blade of @p count samples, nearest at @p nearest, rank above one of @p otherCount at @p otherNearest?
        bool Outranks(const uint count, const float nearest, const uint otherCount, const float otherNearest)
        {
            return count > otherCount || (count == otherCount && nearest > otherNearest);
        }

        void main()
        {
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            const ivec2 size  = imageSize(CoverageRecord);
            if (pixel.x >= size.x || pixel.y >= size.y)
                return;

            uint  payloads[GRASS_COVERAGE_SAMPLES];
            float depths[GRASS_COVERAGE_SAMPLES];
            uint  grassMask = 0u;
            const float viewDepth = texelFetch(ViewDepthTexture, pixel, 0).r;
            for (int i = 0; i < GRASS_COVERAGE_SAMPLES; ++i)
            {
                payloads[i] = texelFetch(CoveragePayloadTexture, pixel, i).r;
                depths[i]   = texelFetch(CoverageDepthTexture, pixel, i).r;
                if (payloads[i] != kGrassCoverageNone && depths[i] >= viewDepth)
                    grassMask |= 1u << uint(i);
            }
            if (grassMask == 0u)
            {
                imageStore(CoverageRecord, pixel, uvec4(0u));
                return;
            }

            uint  firstMask     = 0u;
            uint  firstPayload  = kGrassCoverageNone;
            float firstNearest  = 0.0;
            uint  secondMask    = 0u;
            uint  secondPayload = kGrassCoverageNone;
            float secondNearest = 0.0;
            uint  remaining     = grassMask;
            while (remaining != 0u)
            {
                // One blade: every remaining sample of the lowest remaining sample's row.
                const uint lead    = payloads[findLSB(remaining)];
                uint       mask    = 0u;
                float      nearest = 0.0;
                uint       payload = lead; // the payload at the blade's nearest sample (its triangle there)
                for (int i = 0; i < GRASS_COVERAGE_SAMPLES; ++i)
                {
                    const uint bit = 1u << uint(i);
                    if ((remaining & bit) == 0u || !GrassCoverageSameBlade(payloads[i], lead))
                        continue;
                    mask |= bit;
                    if (depths[i] > nearest)
                    {
                        nearest = depths[i];
                        payload = payloads[i];
                    }
                }
                remaining &= ~mask;
                const uint count = uint(bitCount(mask));
                if (Outranks(count, nearest, uint(bitCount(firstMask)), firstNearest))
                {
                    secondMask    = firstMask;
                    secondPayload = firstPayload;
                    secondNearest = firstNearest;
                    firstMask     = mask;
                    firstPayload  = payload;
                    firstNearest  = nearest;
                }
                else if (Outranks(count, nearest, uint(bitCount(secondMask)), secondNearest))
                {
                    secondMask    = mask;
                    secondPayload = payload;
                    secondNearest = nearest;
                }
            }

            GrassCoverageRecord record;
            record.DominantPayload = firstPayload;
            record.SecondPayload   = secondPayload;
            record.DominantMask    = firstMask;
            record.SecondMask      = secondMask;
            record.GrassCount      = uint(bitCount(grassMask));
            imageStore(CoverageRecord, pixel, uvec4(GrassCoverageRecordPack(record), 0u, 0u));

            // The dominant blade's word, DesertPackVisibility(nearest, row, triangle): its low half is the payload
            // less one (GrassCoveragePayloadOf).
            if (uint(pixel.x) < Words[0] && uint(pixel.y) < Words[1])
            {
                const uint at  = 4u + 2u * (uint(pixel.y) * Words[0] + uint(pixel.x));
                Words[at]      = firstPayload - 1u;
                Words[at + 1u] = floatBitsToUint(firstNearest);
            }
        }
    }
}
