// DesertAsset {"Kind":"Shader","Guid":"2a9f05d8c6e3417b9d0a8b1e5f4c3e62","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-COVERAGE - "Grass: Coverage Merge" (View/GrassCoverage.hpp ORDER IN A FRAME, step 6): the grass's own
// surface mixed into the G-buffer by the share of samples the grass owns (C. Crassin et al., "Aggregate G-Buffer
// Anti-Aliasing", I3D 2015). A, B (the normal renormalised) and emissive mix by share; the shading word,
// velocity and thin mark are the grass's where it owns half of the samples or more. A pixel with no grass sample
// is not touched. A pixel with no surface under the grass (the G-buffer's cleared normal) has nothing to mix
// with: the grass replaces it where it owns the pixel, else it stays as it is. The grass normal is the view's
// footprint normal (GRASS-AA-ALL D5, Common/GrassFootprint.glslh): turned to the field's up by NormalTurn in a view
// without history, the blade's own in a view with one (NormalTurn 0).
Shader "GrassCoverageMerge"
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
        #include <Common/GBufferOcclusion.glslh>
        #include <ShadingModels/ShadingModelContract.glslh> // DesertMarkContactShadowCast
        #include <Common/GrassFootprint.glslh>                // GrassFootprintNormal

        Uniform(0) sampler PointClampSampler;
        Uniform(1) utexture2D CoverageRecordTexture;
        Uniform(2) texture2D GrassSurfaceATexture;
        Uniform(3) texture2D GrassSurfaceBTexture;
        Uniform(4) utexture2D GrassSurfaceShadingWordTexture;
        Uniform(5) texture2D GrassSurfaceEmissiveTexture;
        Uniform(6) texture2D GrassSurfaceVelocityTexture;
        Uniform(7) texture2D GrassSurfaceThinTexture;
        #define CoverageRecordTexture usampler2D(CoverageRecordTexture, PointClampSampler)
        #define GrassSurfaceATexture sampler2D(GrassSurfaceATexture, PointClampSampler)
        #define GrassSurfaceBTexture sampler2D(GrassSurfaceBTexture, PointClampSampler)
        #define GrassSurfaceShadingWordTexture usampler2D(GrassSurfaceShadingWordTexture, PointClampSampler)
        #define GrassSurfaceEmissiveTexture sampler2D(GrassSurfaceEmissiveTexture, PointClampSampler)
        #define GrassSurfaceVelocityTexture sampler2D(GrassSurfaceVelocityTexture, PointClampSampler)
        #define GrassSurfaceThinTexture sampler2D(GrassSurfaceThinTexture, PointClampSampler)
        // The G-buffer in place (ViewTargetFormats kGBufferA, kGBufferB, kGBufferShadingWord, kGBufferEmissive,
        // kVelocity, kThinGeometryCoverage).
        layout(binding = 8, rgba8) restrict uniform image2D GBufferA;
        layout(binding = 9, rgba16f) restrict uniform image2D GBufferB;
        layout(binding = 10, rg32ui) restrict writeonly uniform uimage2D GBufferShadingWord;
        layout(binding = 11, rgba16f) restrict uniform image2D GBufferEmissive;
        layout(binding = 12, rgba16f) restrict writeonly uniform image2D GBufferVelocity;
        layout(binding = 13, r8) restrict writeonly uniform image2D GBufferThin;

        // The C++ side is ShaderPush::GrassCoverageMerge (View/GrassCoverage.cpp AddMerge).
        PushConstant PushConstants
        {
            // The view's GrassFieldLens::NormalTurn (GrassFieldLens.hpp): 0 = the blade's own normal.
            float NormalTurn;
        };

        // The slots that are one surface's or the other's, never a mix: the grass's where it owns the pixel. A
        // grass texel casts no contact shadow (GRASS-FLICKER-INDEP: the sun contact trace reads one depth a pixel and a
        // blade is thinner than the pixel, so its occluders flipped with a 0.04 deg turn - Shadow Factor matched 2.655
        // -> 0.040 with the trace off); the blades' own shadow comes from the shadow map.
        void ReplaceOwned(const ivec2 pixel)
        {
            imageStore(GBufferShadingWord, pixel,
                       uvec4(DesertMarkContactShadowCast(texelFetch(GrassSurfaceShadingWordTexture, pixel, 0).rg,
                                                         false),
                             0u, 0u));
            imageStore(GBufferVelocity, pixel, texelFetch(GrassSurfaceVelocityTexture, pixel, 0));
            imageStore(GBufferThin, pixel, texelFetch(GrassSurfaceThinTexture, pixel, 0));
        }

        void main()
        {
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            const ivec2 size  = imageSize(GBufferA);
            if (pixel.x >= size.x || pixel.y >= size.y)
                return;
            // The dominant payload is the visibility words'; the merge reads the counts.
            const GrassCoverageRecord record =
                 GrassCoverageRecordUnpack(texelFetch(CoverageRecordTexture, pixel, 0).rg, kGrassCoverageNone);
            if (record.GrassCount == 0u)
                return;
            const bool owns = GrassCoverageOwnsPixel(record);

            const vec4 grassA        = texelFetch(GrassSurfaceATexture, pixel, 0);
            const vec4 grassSurfaceB = texelFetch(GrassSurfaceBTexture, pixel, 0);
            // The footprint's normal, for both writes below (the replace and the mix); roughness stays the blade's.
            const vec4 grassB = vec4(GrassFootprintNormal(grassSurfaceB.xyz, NormalTurn), grassSurfaceB.w);
            const vec4 grassEmissive = texelFetch(GrassSurfaceEmissiveTexture, pixel, 0);
            const vec4 backB         = imageLoad(GBufferB, pixel);

            // No surface under the grass: the G-buffer clears to 0, and a zero normal is the lighting's own
            // "nothing here" test (Deferred/DeferredLighting.shader).
            if (dot(backB.xyz, backB.xyz) <= 0.001)
            {
                if (!owns)
                    return;
                imageStore(GBufferA, pixel, grassA);
                imageStore(GBufferB, pixel, grassB);
                imageStore(GBufferEmissive, pixel, grassEmissive);
                ReplaceOwned(pixel);
                return;
            }

            const float share = GrassCoverageShare(record);
            const vec4  backA = imageLoad(GBufferA, pixel);
            imageStore(GBufferA, pixel, mix(backA, grassA, share));

            // The mixed normal renormalised; two opposed normals that cancel keep the owner's.
            const vec3  mixedNormal = mix(backB.xyz, grassB.xyz, share);
            const float length2     = dot(mixedNormal, mixedNormal);
            const vec3  normal =
                 length2 > 1e-8 ? mixedNormal * inversesqrt(length2) : (owns ? grassB.xyz : backB.xyz);
            imageStore(GBufferB, pixel, vec4(normal, mix(backB.w, grassB.w, share)));

            // Emission and occlusion mix; whether the pixel transmits is its owner's (Common/GBufferOcclusion.glslh).
            const vec4  backEmissive = imageLoad(GBufferEmissive, pixel);
            const float occlusion =
                 mix(GBufferOcclusion(backEmissive.a), GBufferOcclusion(grassEmissive.a), share);
            const bool transmits = owns ? GBufferTransmits(grassEmissive.a) : GBufferTransmits(backEmissive.a);
            imageStore(GBufferEmissive, pixel,
                       vec4(mix(backEmissive.rgb, grassEmissive.rgb, share), PackGBufferOcclusion(occlusion, transmits)));

            if (owns)
                ReplaceOwned(pixel);
        }
    }
}
