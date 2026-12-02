// DesertAsset {"Kind":"Shader","Guid":"072057f1e91046c99255db843f5ea2a0","Versions":{"SHDR":1},"Dependencies":[]}
Shader "TSRDecimateHistory"
{
    Compute
    {
        // TSR.DecimateHistory. Ported from UE 5.8 Engine/Shaders/Private/TemporalSuperResolution/
        // TSRDecimateHistory.usf (reprojection of the input-resolution guide and moire histories) and
        // TSRClosestOccluder.ush ProcessPrevAtomicTexturesSamples :190-330 (parallax disocclusion: the bilinear 2x2
        // of the scattered previous closest occluders against this pixel's own previous depth, DepthRejection =
        // saturate(2 - |delta| / epsilon), epsilon = pixel radius * PixelDepthError 3 * RadiusToDiameter 2 + the
        // world depth error of the pixel's 3x3; the nearest occluder's HOLE-FILLING VELOCITY, which keeps the mask
        // up where it matches this pixel's own (MinParallaxRejectionMask :300-328) and, where the pixel is
        // disoccluded, replaces its reprojection vector and zeroes its jacobian for the passes after this one,
        // TSRDecimateHistory.usf :456-464, :526-533; the histories below are fetched with the dilated vector, as
        // UE's ReprojectAllPrevTextures :357 runs before the hole fill),
        // and the resurrection reprojection :225-250 (r.TSR.Resurrection: this pixel's closest surface through
        // ClipToResurrectionClip into the persistent guide), adapted: one pixel per lane;
        // the persistent guide is kept LINEAR (TSR.RecordPersistentFrame divides out its frame's exposure, leaving the
        // scene colour pre-exposed by that frame's ViewFrame::PreExposure), so the resurrected guide is brought to
        // this frame's pre-exposure (UE ResurrectionPreExposureCorrection) and re-exposed with this frame's exposure.
        // Writes the reprojected guide (rgb) with its validity in a (0: off screen, no history, or parallax
        // disoccluded: UE bIsOffScreen / bIsDisoccluded), the reprojected moire history (all four channels, w its
        // variation count; TSR.RejectShading reads the disocclusion from the guide's a), and the resurrected guide
        // (rgb, GCS) with a = 1 where the resurrection frame sees the pixel on screen (UE !bIsResurrectionOffScreen;
        // 0 everywhere while ResurrectionEnabled is 0).
        // TSR_THIN_GEOMETRY (the project's r.TSR.ThinGeometryDetection, UE DIM_THIN_GEOMETRY_COVERAGE_REPROJECTION,
        // ReprojectPrevHistoryCoverage :65-68): also last frame's coverage history, point-sampled where the pixel
        // was (clamped to the screen, as UE's GlobalPointClampedSampler), 0 without a history.
        LocalSize(8, 8, 1);

        #include <Common/TSRCommon.glslh>
        #include <Common/VFXNoise.glslh>

        #ifndef TSR_THIN_GEOMETRY
        #define TSR_THIN_GEOMETRY 0
        #endif

        // Shared sampler states (UE's shared samplers): every input below is a separate texture read through one
        // of these, bound once by the pass; a same-name macro after each texture keeps the sampled form.
        Uniform(13) sampler LinearClampSampler;
        Uniform(14) sampler PointClampSampler;
        // xyz: NDC velocity (TSR.DilateVelocity); xy rewritten with the hole-filling velocity where it applies.
        layout(binding = 1, rgba16f) restrict uniform image2D DilatedVelocityTexture;
        Uniform(15) utexture2D DepthErrorMovingTexture; // TSR.DilateVelocity: Common/TSRCommon.glslh EncodeDepthErrorMoving
        #define DepthErrorMovingTexture usampler2D(DepthErrorMovingTexture, PointClampSampler)
        layout(binding = 16, r32ui) restrict writeonly uniform uimage2D ReprojectionJacobianTexture;
        Uniform(2) texture2D ClosestDepthTexture;
        #define ClosestDepthTexture sampler2D(ClosestDepthTexture, PointClampSampler)
        layout(std430, binding = 3) restrict readonly buffer TSRPrevAtomicBuffer
        {
            uint PreviousAtomicData[];
        };
        Uniform(4) texture2D PreviousGuideTexture; // previous TSR.History.Guide, RenderExtent (bilinear)
        #define PreviousGuideTexture sampler2D(PreviousGuideTexture, LinearClampSampler)
        Uniform(5) texture2D PreviousMoireTexture; // previous TSR.History.Moire, RenderExtent (stochastic point)
        #define PreviousMoireTexture sampler2D(PreviousMoireTexture, PointClampSampler)
        layout(binding = 6, rgba16f) restrict writeonly uniform image2D ReprojectedGuideTexture;
        layout(binding = 7, rgba16f) restrict writeonly uniform image2D ReprojectedMoireTexture;
        Uniform(8) texture2D ResurrectionGuideTexture; // the persistent TSR.History.Guide.Persistent* frame, LINEAR
        #define ResurrectionGuideTexture sampler2D(ResurrectionGuideTexture, LinearClampSampler)
        Uniform(9) texture2D ExposureTexture;          // 1x1 previous adapted luminance
        layout(binding = 10, rgba16f) restrict writeonly uniform image2D ResurrectedGuideTexture;
#if TSR_THIN_GEOMETRY
        Uniform(11) texture2D PreviousCoverageTexture; // previous TSR.History.Coverage, RenderExtent
        #define PreviousCoverageTexture sampler2D(PreviousCoverageTexture, PointClampSampler)
        layout(binding = 12, r32f) restrict writeonly uniform image2D ReprojectedCoverageTexture;
#endif

        // UE TSRClosestOccluder.ush :277-286 DepthRejection: a scattered previous closest depth against this pixel's
        // own previous depth @p ownDepth (view space, of @p prevDeviceZ). Device depth 0 is a point at infinity here
        // (reversed-Z with an infinite far plane, where UE's far depth is finite): two of them are one surface, one
        // against a finite depth is as far apart as UE's far plane makes them.
        float DepthRejection(float historyClosestDeviceZ, float prevDeviceZ, float ownDepth, float worldDepthError)
        {
            const bool historyAtInfinity = historyClosestDeviceZ <= 0.0;
            const bool ownAtInfinity     = prevDeviceZ <= 0.0;
            if (historyAtInfinity || ownAtInfinity)
                return historyAtInfinity && ownAtInfinity ? 1.0 : 0.0;
            const float historyClosestDepth = TsrPrevViewDepth(historyClosestDeviceZ);
            const float worldDepthEpsilon   = TsrDepthPixelRadius(historyClosestDepth) * 3.0 * 2.0 + worldDepthError;
            return clamp(2.0 - abs(historyClosestDepth - ownDepth) / worldDepthEpsilon, 0.0, 1.0);
        }

        void main()
        {
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            if (any(greaterThanEqual(pixel, ivec2(RenderSize))))
                return;

            const vec4  dilated   = imageLoad(DilatedVelocityTexture, pixel);
            const vec2  velocity  = dilated.xy;
            const float depth     = texelFetch(ClosestDepthTexture, pixel, 0).r;
            const vec2  uv        = TsrSurfaceUv(pixel);
            const vec2  prevUv    = uv - velocity * vec2(0.5, -0.5);
            const bool  offScreen = HistoryValid < 0.5 || any(lessThan(prevUv, vec2(0.0))) ||
                                    any(greaterThan(prevUv, vec2(1.0)));

            // UE TSRDecimateHistory.usf :291-309: this pixel's previous closest depth (TSR.DilateVelocity's
            // ClosestDeviceZ - velocity.z, so it follows the object) and its 3x3's depth error; UE
            // TSRClosestOccluder.ush :202-203: the same error in view depth, which widens the depth tolerance below.
            const float prevDeviceZ  = clamp(depth - dilated.z, 0.0, 1.0);
            const float deviceZError =
                 DecodeDeviceZError(prevDeviceZ, DecodeEncodedDeviceZError(texelFetch(DepthErrorMovingTexture, pixel, 0).r));
            const float ownDepth = TsrPrevViewDepth(prevDeviceZ);
            const float worldDepthError =
                 prevDeviceZ > 0.0 ? abs(ownDepth - TsrPrevViewDepth(prevDeviceZ + deviceZError)) : 0.0;

            // UE ProcessPrevAtomicTexturesSamples (TSRClosestOccluder.ush :205-208; called from
            // TSRDecimateHistory.usf :431-440 with InputPixelPosToScreenPos): the gather position is the one
            // TSR.DilateVelocity scattered from, this pixel's centre in the jittered input minus the
            // reprojection vector. prevUv (the unjittered surface, UE InputPixelPosToReprojectScreenPos :171)
            // is for the histories only: gathering there mixed the neighbours' closest depths by the jitter's
            // fraction and called every pixel behind a thin blade disoccluded at a still camera.
            // UE :263-291: a texel outside the screen adds nothing (the weights are not renormalised); every pixel
            // scattered, so a texel on screen always holds an occluder, the nearest by atomicMax, and the largest of
            // the four is the nearest of them with its velocity.
            const vec2  pixelVelocity = TsrNdcToPixelVelocity(velocity);
            const vec2  prevPixel     = vec2(pixel) - pixelVelocity;
            const ivec2 base          = ivec2(floor(prevPixel));
            const vec2  f             = prevPixel - vec2(base);
            float       parallaxMask  = 0.0;
            bool        validHoleFillingVelocity = false;
            uint        encodedHoleFilling       = 0u;
            for (int i = 0; i < 4; ++i)
            {
                const ivec2 q = base + ivec2(i & 1, i >> 1);
                if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, ivec2(RenderSize))))
                    continue;
                const float w      = ((i & 1) != 0 ? f.x : 1.0 - f.x) * ((i >> 1) != 0 ? f.y : 1.0 - f.y);
                const uint  packed = PreviousAtomicData[q.y * int(RenderSize.x) + q.x];
                parallaxMask += w * DepthRejection(UnpackPrevClosestDeviceZ(packed), prevDeviceZ, ownDepth, worldDepthError);
                encodedHoleFilling       = max(encodedHoleFilling, packed);
                validHoleFillingVelocity = true;
            }

            // UE :293-328: the nearest occluder's velocity; where it is this pixel's own velocity within the
            // encoding's precision (polar for long vectors, cartesian under 2 pixels), the occluder moves with the
            // pixel and the history there is still its own.
            float holeFillingPixelAngle;
            float holeFillingPixelLength;
            DecodeHoleFillingVelocity(encodedHoleFilling, holeFillingPixelAngle, holeFillingPixelLength);
            const bool encodablePixelLength     = holeFillingPixelLength < GetMaxEncodableHoleFillingPixelLength();
            const vec2 holeFillingPixelVelocity = CartesianHoleFillingVelocity(holeFillingPixelAngle, holeFillingPixelLength);
            const bool canHoleFill              = validHoleFillingVelocity && encodablePixelLength;
            if (encodablePixelLength)
            {
                const float anglePrecision = 2.0 * kTsrPi * pow(0.5, float(kVelocityHoleFillingAngleBits));
                float       pixelVelocityAngle;
                float       pixelVelocityLength;
                PolarCoordinateHoleFillingVelocity(pixelVelocity, pixelVelocityAngle, pixelVelocityLength);
                const float cartesianPrecision = anglePrecision * pixelVelocityLength;
                const float pixelLengthDiff    = abs(holeFillingPixelLength - pixelVelocityLength) - 2.0;
                float       pixelAngleDiff     = abs(pixelVelocityAngle - holeFillingPixelAngle);
                pixelAngleDiff                 = min(pixelAngleDiff, 2.0 * kTsrPi - pixelAngleDiff);
                const float velocityDiff       = length(holeFillingPixelVelocity - pixelVelocity);
                const float pixelAngleCompare  = clamp(2.0 - pixelAngleDiff / anglePrecision, 0.0, 1.0);
                const float pixelLengthCompare =
                     clamp(1.0 + 1.0 / kVelocityHoleFillingLengthPrecision - pixelLengthDiff, 0.0, 1.0);
                const float minMaskPolar     = min(pixelLengthCompare, pixelAngleCompare);
                const float minMaskCartesian = clamp(1.0 + cartesianPrecision - velocityDiff, 0.0, 1.0);
                const float minParallaxRejectionMask =
                     mix(minMaskCartesian, minMaskPolar,
                         clamp(min(holeFillingPixelLength, pixelVelocityLength) - 2.0, 0.0, 1.0));
                parallaxMask = max(parallaxMask, minParallaxRejectionMask);
            }

            const bool disoccluded = !offScreen && parallaxMask < 0.5; // UE bIsParallaxDisocclusion :330
            // UE TSRDecimateHistory.usf :456-464, :526-533 (bReprojectionHollFill): a disoccluded pixel extrudes the
            // occluder's motion, and its jacobian is disabled, "since we don't know how they look anyway".
            if (canHoleFill && disoccluded)
            {
                imageStore(DilatedVelocityTexture, pixel,
                           vec4(TsrPixelToNdcVelocity(holeFillingPixelVelocity), dilated.z, 0.0));
                imageStore(ReprojectionJacobianTexture, pixel, uvec4(EncodeReprojectionJacobian(mat2(0.0))));
            }
            const float validity    = (offScreen || disoccluded) ? 0.0 : 1.0;
            const vec4  guide       = offScreen ? vec4(0.0) : textureLod(PreviousGuideTexture, prevUv, 0.0);
            // UE ReprojectPrevHistoryMoire / CorrectMoireExposure (TSRDecimateHistory.usf :100-120, :409): the
            // nearest texel of a point jittered by up to half a texel (Rand3DPCG16 of the pixel and the frame mod 8),
            // as the signed gradient and the count do not interpolate; the flickering luma brought to this frame's
            // pre-exposure, NaN removed. Off screen the history is empty (kAntiFlickerResetHistory).
            vec4 moire = kAntiFlickerResetHistory;
            if (!offScreen)
            {
                const vec2 e = vec2(VFX_Rand3DPCG16(ivec3(pixel, int(ThinGeometryFrameIndex) & 7)).xy) * (1.0 / 65536.0);
                moire        = textureLod(PreviousMoireTexture,
                                          prevUv + (e - 0.5) / vec2(textureSize(PreviousMoireTexture, 0)), 0.0);
                moire.x = max(LinearToGCS(GCSToLinear(vec3(moire.x)) * HistoryPreExposureCorrection).r, 0.0);
            }
            imageStore(ReprojectedGuideTexture, pixel, vec4(guide.rgb, validity));
            imageStore(ReprojectedMoireTexture, pixel, moire);
#if TSR_THIN_GEOMETRY
            const ivec2 prevCoveragePixel = clamp(ivec2(floor(prevUv * RenderSize)), ivec2(0), ivec2(RenderSize) - 1);
            const float coverage = HistoryValid > 0.5 ? texelFetch(PreviousCoverageTexture, prevCoveragePixel, 0).r : 0.0;
            imageStore(ReprojectedCoverageTexture, pixel, vec4(coverage));
#endif

            vec4 resurrected = vec4(0.0);
            if (ResurrectionEnabled > 0.5)
            {
                const vec4 resurrectionClip   = ClipToResurrectionClip * vec4(ScreenUVToNdc(uv), depth, 1.0);
                const vec2 resurrectionScreen = resurrectionClip.xy / resurrectionClip.w;
                const bool resurrectionOffScreen =
                     resurrectionClip.w <= 0.0 || any(greaterThan(abs(resurrectionScreen), vec2(1.0)));
                if (!resurrectionOffScreen)
                {
                    const vec2 resurrectionUv =
                         clamp(resurrectionScreen * vec2(0.5, -0.5) + 0.5, 0.5 / RenderSize, 1.0 - 0.5 / RenderSize);
                    const vec3 linearGuide = textureLod(ResurrectionGuideTexture, resurrectionUv, 0.0).rgb;
                    resurrected = vec4(LinearToGCS(linearGuide * ResurrectionPreExposureCorrection * TsrExposure(ExposureTexture, PointClampSampler)), 1.0);
                }
            }
            imageStore(ResurrectedGuideTexture, pixel, resurrected);
        }
    }
}
