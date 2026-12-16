// DesertAsset {"Kind":"Shader","Guid":"1aae729ac1b34d11b79b642f6c9c695c","Versions":{"SHDR":1},"Dependencies":[]}
Shader "TSRUpdateHistory"
{
    Compute
    {
        // TSR.UpdateHistory. Ported from UE 5.8 Engine/Shaders/Private/TemporalSuperResolution/TSRUpdateHistory.usf
        // (the reprojection field :700-834: the boundary's dilating offset, the jacobian correction of the
        // reprojection vector and the reprojection upscale correction; the rejection unpack :837-864 with the
        // dilated rejection; the spatial anti-aliasing offset and noise filtering :866-874, :1093-1100, :1158; the
        // kernel / validity / weight computation :1102-1170; the filtered input and its clamp box :1202-1236; the
        // history clamp and the velocity / stability validity clamp :1250-1290; the tone-weighted blend and the
        // 8-bit validity quantization :1292-1308; the history resurrection :849, :983), adapted: one pixel per lane
        // (no DPV pairs), full precision, a 3x3 input kernel (UE CONFIG_SAMPLES_COUNT 9), no lens distortion, no
        // scene-colour alpha. The resurrection reprojection (UE: written into the field by TSR.RejectShading) is
        // computed here from the representative depth (TSR.ClosestDepth) through ClipToResurrectionClip, with its
        // jacobian by finite differences of the same projection. One invocation per HISTORY pixel; the history is linear HDR (rgb)
        // with its validity (a: the accumulated weight, 1 = HistorySampleCount samples).
        //
        // THE REBUILD (SMEAR-ROOT, not UE :1158-1162): the input of a texel that does not refine its history is
        // INTERPOLATED from the frame (Catmull-Rom over 4x4, Common/TSRRebuild.glslh), not taken through UE's bell
        // widened to 1-2 input pixels - that bell held a walk over dense grass, rejected every frame, at 0.80 of the
        // converged still's detail.
        //
        // Responsive translucency (TemporalUpscalerInputs::ResponsiveAA): the previous weight is held at most 3x
        // the current one, so the current frame is at least UE's responsive 1/4.
        //
        // THE CYCLE (GRASS-FLICKER-SRC, not UE): after the history colour is final, a pixel at rest through a whole
        // ViewFrame::NoiseCycleLength closes it into the exact mean of its filtered frames and holds that mean until
        // the next cycle closes (Common/TemporalAntiFlicker.glslh), under every method the chain resolves (TSR, TAA,
        // TAAU: GRASS-TAA-ZERO). REST IS ONE DEFINITION (GRASS-FLICKER-RESIDUE,
        // View/TemporalSuperResolutionLayout.hpp): a pixel is at rest exactly when AntiFlickerCycleRest says so;
        // the shading rejection, parallax disocclusion and resurrection drive the running blend of a pixel NOT at rest and never enter the rest test.
        // Motion, a reset, leaving the screen or a change of the scene (it leaves the envelope) take the running path.
        //
        // TSR_UPDATE_QUALITY (r.TSR.History.UpdateQuality): 0 bilinear history and a plus-shaped clamp box; 1
        // bilinear history and the 3x3 box; 2 and 3 a 5-tap Catmull-Rom history and the 3x3 box.
        // TSR_WRITE_OUTPUT: 1 when the history is the output's size (r.TSR.History.ScreenPercentage 100) — the
        // same value goes to OutputTexture, the post chain's input; 0 leaves the output to TSR.ResolveHistory.
        // r.TSR.ReprojectionField and r.TSR.Resurrection are uniforms (ReprojectionField, ResurrectionEnabled),
        // as in UE.
        #ifndef TSR_UPDATE_QUALITY
        #define TSR_UPDATE_QUALITY 2
        #endif
        #ifndef TSR_WRITE_OUTPUT
        #define TSR_WRITE_OUTPUT 1
        #endif

        LocalSize(8, 8, 1);

        #include <Common/TSRCommon.glslh>
        #include <Common/TSRRebuild.glslh>
        #include <Common/TSRDrift.glslh>

        // THE CONVERGED HISTORY AT REST (GRASS-AA-ALL D2). A pixel at rest - its output velocity would carry it less
        // than kAntiFlickerRestTravelPixels over a whole cycle, the cycle's own rest bound - weighs the frame at
        // UE's 1 / r.TSR.History.SampleCount times kConvergedRestWeightScale (1/64) and clamps against its box
        // widened up to kConvergedRestBoxScale: at UE's 16 samples the jittered frame swings the still meadow with
        // the Halton phase (GRASS-AA-ALL `tr`: 0.29 at 1/64, 0.75 at 1/16). A moving pixel keeps UE's count and box
        // (scale 1): there the history is resampled every frame, and 1/64 blurred a 5 cm/frame walk to sharp 33.4
        // against 36.5 at 1/16 (KO3, scn-1210-000645) and the slope to -1.04 against -0.72. Only the frame's weight
        // and the box follow the rule; the rejection clamps (WeightClampingRejection, the speed clamp, the
        // responsive floor) keep UE's count.
        // THE UNIT OF THE VALIDITY (SMEAR-WALK D4): a validity written at rest counts frames of the rest weight, one
        // written in motion frames of UE's; CycleTravelTexture's a records which (1 at rest), and the next frame
        // brings the loaded validity into its own unit, so samples of a walk never weigh four times those of rest.
        const float kConvergedRestWeightScale = 0.25;
        const float kConvergedRestBoxScale    = 4.0;

        // Shared sampler states (UE's shared samplers): every input below is a separate texture read through one
        // of these, bound once by the pass; a same-name macro after each texture keeps the sampled form.
        Uniform(14) sampler LinearClampSampler;
        Uniform(15) sampler PointClampSampler;
        Uniform(1) texture2D SceneColorTexture;            // linear HDR, RenderExtent, jittered
        #define SceneColorTexture sampler2D(SceneColorTexture, LinearClampSampler)
        Uniform(3) texture2D ResponsiveAaTexture;          // R8 coverage of responsive translucency, RenderExtent
        #define ResponsiveAaTexture sampler2D(ResponsiveAaTexture, PointClampSampler)
        Uniform(4) texture2D DilatedVelocityTexture;       // TSR.DilateVelocity: rg the reprojection vector (NDC), a the vector error (TSRDrift.glslh)
        #define DilatedVelocityTexture sampler2D(DilatedVelocityTexture, PointClampSampler)
        Uniform(5) texture2D HistoryRejectionTexture;      // TSR.RejectShading
        #define HistoryRejectionTexture sampler2D(HistoryRejectionTexture, PointClampSampler)
        Uniform(6) utexture2D AntiAliasingTexture;         // TSR.SpatialAntiAliasing: offset | noise << 8
        #define AntiAliasingTexture usampler2D(AntiAliasingTexture, PointClampSampler)
        Uniform(7) texture2D PreviousHistoryTexture;           // previous TSR.History.Color, HistoryExtent (bilinear)
        Uniform(8) texture2D ClosestDepthTexture;          // TSR.DilateVelocity
        #define ClosestDepthTexture sampler2D(ClosestDepthTexture, PointClampSampler)
        Uniform(9) utexture2D ReprojectionJacobianTexture; // TSR.DilateVelocity (r.TSR.ReprojectionField)
        #define ReprojectionJacobianTexture usampler2D(ReprojectionJacobianTexture, PointClampSampler)
        Uniform(10) utexture2D ReprojectionBoundaryTexture;
        #define ReprojectionBoundaryTexture usampler2D(ReprojectionBoundaryTexture, PointClampSampler)
        Uniform(11) texture2D ResurrectionHistoryTexture;  // the persistent TSR.History.Color.Persistent* frame
        Uniform(2) utexture2D DepthErrorMovingTexture;     // TSR.DilateVelocity: Common/TSRCommon.glslh DecodeWorldMoving
        #define DepthErrorMovingTexture usampler2D(DepthErrorMovingTexture, PointClampSampler)
        layout(binding = 12, rgba16f) restrict writeonly uniform image2D HistoryOutTexture;
        #if TSR_WRITE_OUTPUT
        layout(binding = 13, rgba16f) restrict writeonly uniform image2D OutputTexture;
        #endif
        // THE CYCLE (GRASS-FLICKER-SRC, GRASS-FLICKER-RESIDUE): the three cycle histories of
        // View/TemporalSuperResolutionLayout.hpp, all at HistoryExtent, linear and pre-exposed as the colour history,
        // each ONE persistent image: every pixel loads last frame's value at its own texel and stores this frame's
        // into the same texel. Envelope: r,g the luma box over the last closed cycle, b,a over the open one. Accum:
        // rgb the weighted sum of the open cycle's filtered frames, a the weights (a < 0 broken). Travel: r,g the
        // box's travel over the closed / open cycle, b 1 while the colour history holds a closed cycle's mean, a the unit
        // of the colour history's validity (1: written at rest, kConvergedRestWeightScale; 0: in motion).
        layout(binding = 16, rgba16f) restrict uniform image2D CycleEnvelopeTexture;
        layout(binding = 17, rgba16f) restrict uniform image2D CycleAccumTexture;
        layout(binding = 18, rgba16f) restrict uniform image2D CycleTravelTexture;
        #if TSR_PROBE == 1
        // THE PROBE (Common/TSRRebuild.glslh): TsrProbePack of every history texel, for the "TSR Probe" view.
        layout(binding = TSR_PROBE_BINDING, rgba16f) restrict writeonly uniform image2D ProbeOutTexture;
        #endif

        // 5-tap Catmull-Rom (the 4x4 kernel folded onto bilinear taps, corners dropped).
        const bool kCompensatedHistory = true;

        vec3 SampleHistoryCatmullRom(texture2D history, vec2 uv)
        {
            const vec2 size     = HistorySize;
            const vec2 position = uv * size;
            const vec2 texPos1  = floor(position - 0.5) + 0.5;
            const vec2 f        = position - texPos1;
            const vec2 w0       = f * (-0.5 + f * (1.0 - 0.5 * f));
            const vec2 w1       = 1.0 + f * f * (-2.5 + 1.5 * f);
            const vec2 w2       = f * (0.5 + f * (2.0 - 1.5 * f));
            const vec2 w3       = f * f * (-0.5 + 0.5 * f);
            const vec2 w12      = w1 + w2;
            const vec2 tex0     = (texPos1 - 1.0) / size;
            const vec2 tex3     = (texPos1 + 2.0) / size;
            const vec2 tex12    = (texPos1 + w2 / w12) / size;
            vec3 result = textureLod(sampler2D(history, LinearClampSampler), vec2(tex12.x, tex0.y), 0.0).rgb * (w12.x * w0.y) +
                          textureLod(sampler2D(history, LinearClampSampler), vec2(tex0.x, tex12.y), 0.0).rgb * (w0.x * w12.y) +
                          textureLod(sampler2D(history, LinearClampSampler), vec2(tex12.x, tex12.y), 0.0).rgb * (w12.x * w12.y) +
                          textureLod(sampler2D(history, LinearClampSampler), vec2(tex3.x, tex12.y), 0.0).rgb * (w3.x * w12.y) +
                          textureLod(sampler2D(history, LinearClampSampler), vec2(tex12.x, tex3.y), 0.0).rgb * (w12.x * w3.y);
            const float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
            return max(result / weight, vec3(0.0)); // the negative lobes may undershoot
        }

        // Catmull-Rom with its own resampling loss compensated (BFECC).
        void CompensatedWeights1D(float f, out float w[10])
        {
            const float c[4] = float[4](f * (-0.5 + f * (1.0 - 0.5 * f)), 1.0 + f * f * (-2.5 + 1.5 * f),
                                        f * (0.5 + f * (2.0 - 1.5 * f)), f * f * (-0.5 + 0.5 * f));
            float g[7];
            for (int k = -3; k <= 3; ++k)
            {
                float s = 0.0;
                for (int j = 0; j < 4; ++j)
                {
                    const int jk = j + k;
                    if (jk >= 0 && jk < 4)
                        s += c[j] * c[jk];
                }
                g[k + 3] = -0.5 * s + (k == 0 ? 1.5 : 0.0);
            }
            for (int i = 0; i < 10; ++i)
                w[i] = 0.0;
            for (int j = 0; j < 4; ++j)
                for (int k = 0; k < 7; ++k)
                    w[j + k] += c[j] * g[k];
        }

        vec3 SampleHistoryCompensated(texture2D history, vec2 uv)
        {
            const ivec2 isize    = ivec2(HistorySize);
            const vec2  position = uv * HistorySize;
            const vec2  base     = floor(position - 0.5);
            const vec2  f        = position - 0.5 - base;
            float wx[10];
            float wy[10];
            CompensatedWeights1D(f.x, wx);
            CompensatedWeights1D(f.y, wy);
            // Taps -3..4 of the 10 carry all but < 0.02 % of the kernel; the 8x8 is renormalised to sum 1.
            float sx = 0.0;
            float sy = 0.0;
            for (int i = 1; i < 9; ++i)
            {
                sx += wx[i];
                sy += wy[i];
            }
            const ivec2 origin = ivec2(base) - 4;
            vec3 sum = vec3(0.0);
            for (int y = 1; y < 9; ++y)
            {
                vec3 row = vec3(0.0);
                for (int x = 1; x < 9; ++x)
                    row += texelFetch(sampler2D(history, PointClampSampler), clamp(origin + ivec2(x, y), ivec2(0), isize - 1), 0).rgb * wx[x];
                sum += row * wy[y];
            }
            return max(sum / (sx * sy), vec3(0.0));
        }

        vec4 SampleHistory(texture2D history, vec2 uv)
        {
            const vec4 bilinear = textureLod(sampler2D(history, LinearClampSampler), uv, 0.0);
            if (kCompensatedHistory)
                return vec4(SampleHistoryCompensated(history, uv), bilinear.a);
        #if TSR_UPDATE_QUALITY >= 2
            return vec4(SampleHistoryCatmullRom(history, uv), bilinear.a);
        #else
            return bilinear;
        #endif
        }

        // The NDC reprojection vector of the render pixel @p p's surface at device depth @p depth into the
        // resurrection frame (UE OverwriteReprojectionFieldWithResurrection :334).
        vec2 ResurrectionVector(vec2 uv, float depth)
        {
            const vec2 screenPos        = ScreenUVToNdc(uv);
            const vec4 resurrectionClip = ClipToResurrectionClip * vec4(screenPos, depth, 1.0);
            return screenPos - resurrectionClip.xy / resurrectionClip.w;
        }

        // THE INPUT FILTER (UE :1202-1236), one function for both samples of a history pixel (the running path's and
        // the cycle's), pre-exposed by @p exposure, about the sample position @p dKO (input pixels from p's centre):
        //   tight   - the 3x3 of @p p under the bell of InputToHistoryFactor and the tone weight (a refining history);
        //   soft    - the same 3x3 under the bell of kTsrSoftInputToHistoryFactor (the noise filter);
        //   rebuilt - Catmull-Rom over the 4x4 from TsrRebuildFirstTap(dKO), in the tone-weighted space, clamped to
        //             the box (Common/TSRRebuild.glslh);
        // boxMin / boxMax the clamp box of the 3x3, lumaBox its luma box (x min, y max).
        struct TsrFilteredInput
        {
            vec3 tight;
            vec3 soft;
            vec3 rebuilt;
            vec3 boxMin;
            vec3 boxMax;
            vec2 lumaBox;
        };

        TsrFilteredInput TsrFilterInput(ivec2 p, vec2 dKO, float exposure)
        {
            vec3  tight       = vec3(0.0);
            float tightWeight = 0.0;
            vec3  soft        = vec3(0.0);
            float softWeight  = 0.0;
            vec3  rebuildSum  = vec3(0.0);
            const vec3 center = max(texelFetch(SceneColorTexture, p, 0).rgb, vec3(0.0)) * exposure;
            TsrFilteredInput result;
            result.boxMin  = center;
            result.boxMax  = center;
            result.lumaBox = vec2(TsrLuma(center));
            // The 4x4 of the rebuild holds the 3x3 wherever |dKO| < 1. On the frame's first and last pixel the jitter
            // and the spatial anti-aliasing offset push dKO up to 1.25 past the clamped pixel; there the loop is
            // widened to the 3x3 and the samples outside the 4x4 weigh 0 in the rebuild (TsrCatmullRom at |d| >= 2).
            const ivec2 firstTap = TsrRebuildFirstTap(dKO);
            const ivec2 lo       = min(firstTap, ivec2(-1));
            const ivec2 hi       = max(firstTap + ivec2(kTsrRebuildTaps - 1), ivec2(1));
            for (int oy = lo.y; oy <= hi.y; ++oy)
            {
                for (int ox = lo.x; ox <= hi.x; ++ox)
                {
                    const ivec2 offset = ivec2(ox, oy);
                    const ivec2 q      = p + offset;
                    const vec3  c      = max(texelFetch(SceneColorTexture, TsrClampRender(q), 0).rgb, vec3(0.0)) * exposure;
                    // The rebuild keeps the weight of a sample clamped to the border (its kernel sums to 1 over 4x4).
                    rebuildSum += TsrRebuildEncode(c) * TsrRebuildWeight(offset, dKO);
                    if (any(lessThan(offset, ivec2(-1))) || any(greaterThan(offset, ivec2(1))))
                        continue;
                    // The bells and the box: an edge sample is clamped to the border, a duplicate of a sample already
                    // counted.
                    const bool  duplicated = any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, ivec2(RenderSize)));
                    const vec2  d          = vec2(offset) - dKO;
                    const float hdrWeight  = TsrHdrWeight(c);
                    const float tightBell  = duplicated ? 0.0 : TsrSampleWeight(InputToHistoryFactor, d, 0.005);
                    const float softBell   = duplicated ? 0.0 : TsrSampleWeight(kTsrSoftInputToHistoryFactor, d, 0.005);
                    tight       += c * (tightBell * hdrWeight);
                    tightWeight += tightBell * hdrWeight;
                    soft        += c * (softBell * hdrWeight);
                    softWeight  += softBell * hdrWeight;
                #if TSR_UPDATE_QUALITY == 0
                    const bool inBox = !duplicated && (offset.x == 0 || offset.y == 0);
                #else
                    const bool inBox = !duplicated;
                #endif
                    if (inBox)
                    {
                        result.boxMin  = min(result.boxMin, c);
                        result.boxMax  = max(result.boxMax, c);
                        const float l  = TsrLuma(c);
                        result.lumaBox = vec2(min(result.lumaBox.x, l), max(result.lumaBox.y, l));
                    }
                }
            }
            // The centre sample is never a duplicate and its bell weight is at least 0.005: both sums are positive.
            result.tight   = tight / tightWeight;
            result.soft    = soft / softWeight;
            result.rebuilt = TsrRebuildDecode(rebuildSum, result.boxMin, result.boxMax);
            return result;
        }

        void main()
        {
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            if (any(greaterThanEqual(pixel, ivec2(HistorySize))))
                return;

            const float exposure = TsrExposure();
            const vec2  uv       = (vec2(pixel) + 0.5) / HistorySize;
            // The history pixel's centre in the JITTERED input (UE ViewportUVToInputPPCo = uv * size + jitter).
            vec2  inputPPCo  = (uv + JitterUv) * RenderSize;
            ivec2 inputPixel = TsrClampRender(ivec2(floor(inputPPCo)));
            const vec2 dInputKOFetch = inputPPCo - (vec2(inputPixel) + 0.5);
            const bool field         = ReprojectionField > 0.5;

            // The reprojection field's boundary: which side of the depth edge this history pixel is on picks the
            // pixel whose reprojection it takes (UE FetchVelocityDilateBoundary, :752-777). The near side takes the
            // pixel at the dilating offset, as UE; the far side takes the input pixel itself, whose vector is its
            // representative surface's (TSR.DilateVelocity, Common/TSRCommon.glslh), where UE :776 takes the
            // opposite neighbour (-offset): in dense grass that neighbour has a nearer blade of its own, and its
            // dilated vector is a foreign one in most cases.
            ivec2 fetchPixel         = inputPixel;
            vec2  jacobianCoordinate = dInputKOFetch;
            if (field)
            {
                const uint encodedBoundary = texelFetch(ReprojectionBoundaryTexture, inputPixel, 0).r;
                if (encodedBoundary != EncodeReprojectionBoundary(ivec2(0), kFullDilateBoundary))
                {
                    const ivec2 offset      = DecodeReprojectionOffset(encodedBoundary);
                    const vec2  boundary    = DecodeReprojectionBoundary(encodedBoundary);
                    const bool  withinBound = IsHistoryPixelWithinOffsetBoundary(dInputKOFetch, boundary,
                                                                                1.0 / InputToHistoryFactor);
                    const ivec2 dilate      = withinBound ? offset : ivec2(0);
                    jacobianCoordinate      = dInputKOFetch - vec2(dilate);
                    fetchPixel              = TsrClampRender(inputPixel + dilate);
                }
            }

            // The rejection (UE :837-864): the field takes the dilated pixel's bits and the worst of both (on the far
            // side both are the input pixel's own).
            const vec4 rawRejection     = texelFetch(HistoryRejectionTexture, inputPixel, 0);
            const vec4 dilatedRejection = texelFetch(HistoryRejectionTexture, fetchPixel, 0);
            float      lowFrequencyRejection      = rawRejection.x;
            float      disableHistoryClamp        = rawRejection.y;
            float      decreaseValidityMultiplier = rawRejection.z;
            const uint bits = TsrRejectionBits(field ? dilatedRejection.w : rawRejection.w);
            if (field)
            {
                lowFrequencyRejection      = min(lowFrequencyRejection, dilatedRejection.x);
                disableHistoryClamp        = min(disableHistoryClamp, dilatedRejection.y);
                decreaseValidityMultiplier = max(decreaseValidityMultiplier, dilatedRejection.z);
            }
            const bool parallaxRejected = (bits & kRejectionNotDisoccluded) == 0u;
            const bool resurrected = ResurrectionEnabled > 0.5 && (bits & kRejectionResurrected) != 0u;

            // The reprojection vector, corrected by the jacobian across the input pixel (UE :797-834).
            const vec4 dilatedVelocity          = texelFetch(DilatedVelocityTexture, fetchPixel, 0);
            vec2  velocity                      = dilatedVelocity.xy;
            float reprojectionUpscaleCorrection = 1.0;
            mat2  jacobian                      = mat2(0.0);
            vec2  jacobianAt                    = jacobianCoordinate;
            if (resurrected)
            {
                // The resurrection frame's reprojection of this pixel's representative surface, its jacobian by one-pixel
                // finite differences (UE ResurrectionJacobian: the projection's derivative, the depth's ignored).
                const float depth   = texelFetch(ClosestDepthTexture, inputPixel, 0).r;
                const vec2  surface = TsrSurfaceUv(inputPixel);
                const vec2  texel   = 1.0 / RenderSize;
                const vec2  centre  = ResurrectionVector(surface, depth);
                velocity            = centre;
                jacobian[0] = TsrNdcToPixelVelocity(ResurrectionVector(surface + vec2(texel.x, 0.0), depth) - centre);
                jacobian[1] = TsrNdcToPixelVelocity(ResurrectionVector(surface + vec2(0.0, texel.y), depth) - centre);
                jacobianAt  = dInputKOFetch;
            }
            else if (field)
            {
                jacobian = DecodeReprojectionJacobian(texelFetch(ReprojectionJacobianTexture, fetchPixel, 0).r);
            }
            if (field)
            {
                velocity += TsrPixelToNdcVelocity(TsrMulRowJacobian(jacobianAt, jacobian));
                reprojectionUpscaleCorrection = 1.0 / max(ComputeReprojectionUpscaleFactorFromJacobian(jacobian), 1.0);
            }

            // The output pixel velocity: the speed clamp, the converged-history rule and the cycle all read it.
            const float outputPixelVelocity = length(velocity * 0.5 * OutputSize);
            // The vector error of the fetched render pixel (Common/TSRDrift.glslh, TSR.DilateVelocity's .a, render
            // pixels per frame) in output pixels, by the same ratio of sizes: the drift budget of the blend reads it.
            const float vectorError = dilatedVelocity.a * (OutputSize.x / RenderSize.x);
            // The converged history at rest (kConvergedRestWeightScale): UE's count and box on a moving pixel.
            const bool  convergedAtRest     = outputPixelVelocity * CycleLength < kAntiFlickerRestTravelPixels;
            const float convergedHysteresis = HistoryHysteresis * (convergedAtRest ? kConvergedRestWeightScale : 1.0);
            const float convergedBoxScale   = convergedAtRest ? kConvergedRestBoxScale : 1.0;

            const vec2 prevUv    = uv - velocity * vec2(0.5, -0.5);
            const bool offScreen = HistoryValid < 0.5 || any(lessThan(prevUv, vec2(0.0))) ||
                                   any(greaterThan(prevUv, vec2(1.0)));
            const bool noHistory = offScreen || (parallaxRejected && !resurrected);
            // THE CYCLE's histories are kept exactly while the pixel is on screen with a valid history; the travel is
            // loaded here, before the validity, because its a is the unit the previous validity was written in.
            const bool keepCycle  = CycleHistoryValid > 0.5 && !offScreen;
            const vec4 prevTravel = keepCycle ? imageLoad(CycleTravelTexture, pixel) : vec4(0.0);

            // THE CYCLE's sample position: the jitter's alone (:135-137), taken before the spatial anti-aliasing offset
            // below moves the running path's position by the history's rejection.
            const ivec2 cyclePixel = inputPixel;
            const vec2  dCycleKO   = dInputKOFetch;

            // The spatial anti-aliasing offset, the more the history is rejected (UE :866-874, :1093-1100).
            const uint  encodedAntiAliasing     = texelFetch(AntiAliasingTexture, inputPixel, 0).r;
            const float noiseFiltering          = float((encodedAntiAliasing >> 8u) & 0xFFu) / 255.0;
            const float spatialAntiAliasingLerp = noHistory ? 1.0 : clamp(1.0 - lowFrequencyRejection * 4.0, 0.0, 1.0);
            inputPPCo += DecodeSpatialAntiAliasingOffset(encodedAntiAliasing & 0xFFu) * spatialAntiAliasingLerp;
            inputPixel = TsrClampRender(ivec2(floor(inputPPCo)));
            const vec2 dInputKO = inputPPCo - (vec2(inputPixel) + 0.5);

            // The previous history: the last frame's, or the persistent frame's where resurrected.
            vec3  prevColor    = vec3(0.0);
            float prevValidity = 0.0;
            if (!offScreen)
            {
                const vec4 history = resurrected ? SampleHistory(ResurrectionHistoryTexture, prevUv)
                                                 : SampleHistory(PreviousHistoryTexture, prevUv);
                // Stored pre-exposed by its own frame: brought to this frame's pre-exposure (UE
                // HistoryPreExposureCorrection / ResurrectionPreExposureCorrection).
                prevColor    = history.rgb * (resurrected ? ResurrectionPreExposureCorrection : HistoryPreExposureCorrection);
                prevValidity = history.a;
            }
            // The previous validity in this frame's unit (kConvergedRestWeightScale): the first frame at rest after
            // motion counts the walk's samples at the rest weight, the first frame of motion after rest counts the
            // rest's samples at UE's (up to a full history). Without a kept history the mark is 0 and the validity 0.
            const bool prevAtRestUnit = prevTravel.a > 0.5;
            if (convergedAtRest && !prevAtRestUnit)
                prevValidity *= kConvergedRestWeightScale;
            else if (!convergedAtRest && prevAtRestUnit)
                prevValidity = min(prevValidity / kConvergedRestWeightScale, 1.0);

            // The kernel and the weights (UE :1102-1170).
            float currentWeight;
            float prevWeight;
            float refineShare;
            {
                float minRejectionBlendFactor =
                     RejectionFactorToBlendFactor(min(lowFrequencyRejection, reprojectionUpscaleCorrection));
                minRejectionBlendFactor = offScreen ? 1.0 : minRejectionBlendFactor;

                const float coarseAlignment  = TsrSampleWeight(1.0, dInputKO, 0.0);
                const float idealAlignment   = TsrSampleWeight(InputToHistoryFactor, dInputKO, 0.0);
                const float coarseCurrent    = coarseAlignment * convergedHysteresis;
                const float idealCurrent     = idealAlignment * convergedHysteresis;

                const float maxValidity              = 1.0 - WeightClampingRejection * decreaseValidityMultiplier;
                const float clampedPrevValidity      = min(prevValidity, maxValidity);
                const float refiningHisteresis       = clampedPrevValidity + idealCurrent > 0.0
                                                           ? idealCurrent / (clampedPrevValidity + idealCurrent)
                                                           : 1.0;
                const float coarseRejectedPrevWeight = min(coarseCurrent * ComputePrevWeightMultiplier(minRejectionBlendFactor), 1.0);
                const float coarseRefiningPrevWeight = min(coarseCurrent * ComputePrevWeightMultiplier(refiningHisteresis), 1.0);
                float       isRefining               = coarseRejectedPrevWeight < coarseRefiningPrevWeight ? 0.0 : 1.0;
                isRefining = min(isRefining, clamp(clampedPrevValidity * HistorySampleCount, 0.0, 1.0));

                // How much of the input is one tight sample of a refining history (UE :1160, Common/TSRRebuild.glslh);
                // the rest is rebuilt from the frame and softened by the noise filter (TsrComposeInput below).
                refineShare                 = TsrRefineShare(lowFrequencyRejection, isRefining, noHistory);
                const float alignmentFactor = mix(1.0, InputToHistoryFactor, refineShare);

                const float alignment = TsrSampleWeight(alignmentFactor, dInputKO, 0.0);
                currentWeight         = alignment * convergedHysteresis;
                prevWeight = min((currentWeight > 0.0 ? currentWeight : coarseCurrent) *
                                      ComputePrevWeightMultiplier(minRejectionBlendFactor),
                                 clampedPrevValidity);
                prevWeight = min(prevWeight, 1.0 - currentWeight);
            }

            // The filtered input and its clamp box (UE :1202-1236), pre-exposed: the running path's sample, at the
            // shifted pixel: the tight sample where the history refines, the rebuild (softened by the noise filter)
            // where it does not.
            const TsrFilteredInput frameInput = TsrFilterInput(inputPixel, dInputKO, exposure);
            // The rebuild is for content the camera moves over (SMEAR-WALK); a surface that moves on its own (grass in
            // the wind) is rejected every frame, and its sharp, jitter-phased rebuild of sub-pixel blades would go
            // straight into the history (GRASS-ROOT w_47, GRASS-WIND-REBUILD 12-16): it takes the soft bell, as UE
            // (TSRUpdateHistory.usf :1158-1161).
            const float worldMoving  = DecodeWorldMoving(texelFetch(DepthErrorMovingTexture, inputPixel, 0).r);
            const vec3  rebuildInput = mix(frameInput.rebuilt, frameInput.soft, noHistory ? 0.0 : worldMoving);
            const vec3 filtered = TsrComposeInput(rebuildInput, frameInput.soft, frameInput.tight, noiseFiltering,
                                                  refineShare);
            vec3       boxMin   = frameInput.boxMin;
            vec3       boxMax   = frameInput.boxMax;
            const vec2 lumaBox  = frameInput.lumaBox;
            // THE CONVERGED BOX: a history as valid as it gets clamps
            // against its box widened up to convergedBoxScale times - the box of one jittered frame moves with the
            // jitter's sample of every sub-pixel blade, and a converged history clamped to it carries that phase
            // into a pan. A rejection lowers the validity first, and the box narrows back with it.
            {
                const vec3 centre   = 0.5 * (boxMin + boxMax);
                const vec3 halfSize = 0.5 * (boxMax - boxMin) * mix(1.0, convergedBoxScale, clamp(prevValidity, 0.0, 1.0));
                boxMin = centre - halfSize;
                boxMax = centre + halfSize;
            }

            // THE CYCLE SAMPLE (GRASS-FLICKER-TSR50 D1, D2): UE's fully accepted ("refining") history sample - the
            // input about the jitter's own pixel, no spatial anti-aliasing offset, the kernel of InputToHistoryFactor
            // (TSRUpdateHistory.usf :1093-1097, :1160-1164) - and its luma box. Nothing of it reads the history, so
            // the mean a cycle closes on is a mean of the input. Where the running path took the same position (no
            // spatial anti-aliasing offset) its tight sample is that sample, bit for bit, and is reused.
            vec3 cycleFiltered = frameInput.tight;
            vec2 cycleLumaBox  = lumaBox;
            if (cyclePixel != inputPixel || dCycleKO != dInputKO)
            {
                const TsrFilteredInput cycleInput = TsrFilterInput(cyclePixel, dCycleKO, exposure);
                cycleFiltered = cycleInput.tight;
                cycleLumaBox  = cycleInput.lumaBox;
            }

            // The history clamped into the box, as much as the rejection allows (UE :1250-1256).
            const vec3 prevExposed  = prevColor * exposure;
            const vec3 clampedPrev  = clamp(prevExposed, boxMin, boxMax);
            const vec2 clampWeights = WeightedLerpFactors(TsrHdrWeight(clampedPrev), TsrHdrWeight(prevExposed), disableHistoryClamp);
            const vec3 blendedPrev  = clampedPrev * clampWeights.x + prevExposed * clampWeights.y;

            // The validity clamped by the output pixel velocity, raised back for stability on high-contrast edges
            // (UE :1262-1282).
            {
                float       maxValidity         = 1.0 - WeightClampingPixelSpeedAmplitude *
                                                            clamp(outputPixelVelocity * InverseWeightClampingPixelSpeed, 0.0, 1.0);
                const float prevLuma            = TsrLuma(blendedPrev);
                const float filteredLuma        = TsrLuma(filtered);
                const float largest             = max(filteredLuma, prevLuma);
                maxValidity = max(maxValidity, largest > 0.0 ? abs(filteredLuma - prevLuma) / largest : 0.0);
                prevWeight  = min(prevWeight, maxValidity);
            }

            // Responsive translucency: the current frame is at least a quarter of the result.
            const float responsive = texelFetch(ResponsiveAaTexture, inputPixel, 0).r;
            prevWeight = mix(prevWeight, min(prevWeight, 3.0 * max(currentWeight, HistoryHysteresis)), responsive);

            // The tone-weighted blend and the 8-bit validity quantization (UE :1284-1308).
            const float outputValidity = currentWeight + prevWeight;
            const float blendPrev      = prevWeight * TsrHdrWeight(blendedPrev);
            const float blendInput     = currentWeight * TsrHdrWeight(filtered);
            const float blendSum       = blendPrev + blendInput;
            const float historyShare   = blendSum > 0.0 ? blendPrev / blendSum : 0.0;
            const float inputShare     = blendSum > 0.0 ? blendInput / blendSum : 1.0;
            // THE DRIFT BUDGET (SMEAR-HUNT D2, Common/TSRDrift.glslh): the history keeps at most
            // TsrDriftHistoryShare(vectorError) of the result, so the content it stores slides at most
            // kTsrDriftBudgetPixels against the frame; the share it gives up goes to the frame's own rebuilt value,
            // no other history fetch. A vector error of 0 (a plane, a camera at rest, a rotation) bounds nothing. Off
            // screen or without a blend the history's share is already 0.
            const float keptShare      = min(historyShare, TsrDriftHistoryShare(vectorError));
            const vec3  result         = blendedPrev * keptShare + filtered * inputShare +
                                         frameInput.rebuilt * (historyShare - keptShare);
            const float validity       = ceil(255.0 * clamp(outputValidity, 0.0, 1.0)) / 255.0;

            vec3 linearResult = result / exposure;

            // THE CYCLE (GRASS-FLICKER-SRC; Common/TemporalAntiFlicker.glslh). The jitter and every per-frame noise repeat together every
            // CycleLength frames, so a running mean of them never stands still; a pixel AT REST through a whole
            // cycle closes it into the exact mean, which stands as its history and output until the next cycle
            // closes. The envelope, the travel and the rest test are in the linear, pre-exposed space of the colour
            // history (the cycle sample's luma box / exposure); a reset (CycleHistoryValid 0) or a pixel off screen
            // loads none of the three histories and opens the cycle broken.
            // THE CYCLE'S INPUTS ARE HISTORY-FREE (GRASS-FLICKER-TSR50): the box, the sample and its weight are the
            // cycle sample's above, a function of this frame's input and jitter alone; the running path's filtered
            // colour, alignment and shifted box are not read here.
            // REST IS ONE DEFINITION (View/TemporalSuperResolutionLayout.hpp): the cycle is kept exactly while the
            // pixel is on screen with a valid history, and the pixel is at rest exactly when AntiFlickerCycleRest
            // says so. The chain's shading rejection, parallax disocclusion and resurrection
            // are left out on purpose: at zero velocity they measure the jitter on thin geometry, not a change of the
            // scene; a real change of a still pixel leaves the envelope and breaks rest through the shared test.
            const vec2  frameBox      = cycleLumaBox / exposure;
            // The envelope and the travel are read at the pixel, not reprojected: kept whole only where the pixel is
            // still (AntiFlickerStillness), restarted at this frame's box where it moves.
            const float hold          = AntiFlickerStillness(outputPixelVelocity);
            const vec4  prevEnvelope  = keepCycle ? imageLoad(CycleEnvelopeTexture, pixel) * HistoryPreExposureCorrection
                                                  : frameBox.xyxy;
            const vec4  envelope      = AntiFlickerCycleEnvelope(prevEnvelope, frameBox, CyclePhase);
            const vec2  travel        = AntiFlickerCycleTravel(prevTravel.xy * HistoryPreExposureCorrection, prevEnvelope,
                                                               frameBox, CyclePhase);
            // AT REST: the cycle kept, not responsive, still for a whole cycle (AntiFlickerCycleRest's travel bound,
            // far below kAntiFlickerStillPixels) and this frame's box within the frame noise of the last closed
            // cycle's range.
            const bool  atRest        = keepCycle && AntiFlickerCycleRest(envelope.xy, travel.x, frameBox, outputPixelVelocity,
                                                                          CycleLength, responsive);
            const bool  closedHistory = prevTravel.b > 0.5;
            float       closedMark    = 0.0;
            if (atRest && closedHistory)
            {
                // The closed cycle's mean stands: the history texel as it is, unresampled, no clamp, no blend.
                linearResult = AntiFlickerCycleHold(texelFetch(sampler2D(PreviousHistoryTexture, PointClampSampler), pixel, 0).rgb,
                                                    HistoryPreExposureCorrection);
                closedMark   = 1.0;
            }
            // The accumulator takes the cycle sample with the weight UE's refining history gives the frame
            // (ComputeSampleWeigth(InputToHistoryFactor, dInputKO, 0) x the tone weight, TSRUpdateHistory.usf :1187;
            // HistoryHysteresis is common to every frame and cancels). Not the running path's alignment and filtered
            // colour: their kernel and offset follow the rejection against the history, so a mean of them is a
            // function of the mean it replaces (m(N+1) = F(m(N), rejection)) and never closes once the factor is
            // above 1. A frame weighs at most 1 (both factors <= 1), inside CycleCapacity / CycleLength.
            const float cycleWeight = TsrSampleWeight(InputToHistoryFactor, dCycleKO, 0.0) * TsrHdrWeight(cycleFiltered);
            const vec4  prevAccum   = atRest && CyclePhase > 0.5 ? imageLoad(CycleAccumTexture, pixel)
                                                                 : kAntiFlickerCycleBroken;
            vec4 cycleAccum = AntiFlickerCycleAccumulate(atRest, prevAccum, cycleFiltered / exposure, cycleWeight, CyclePhase,
                                                         CycleHistoryValid, CycleCapacity, HistoryPreExposureCorrection);
            vec3 closedMean;
            if (AntiFlickerCycleClose(cycleAccum, CyclePhase, CycleLength, closedMean))
            {
                linearResult = closedMean;
                closedMark   = 1.0;
            }

            imageStore(HistoryOutTexture, pixel, vec4(linearResult, validity));
        #if TSR_PROBE == 1
            // The shares of this texel under the final blend (Common/TSRRebuild.glslh TsrProbePack): the history's is
            // the one the blend took after the drift budget.
            imageStore(ProbeOutTexture, pixel, TsrProbePack(refineShare, keptShare, noiseFiltering, lowFrequencyRejection));
        #endif
        #if TSR_WRITE_OUTPUT
            imageStore(OutputTexture, pixel, vec4(linearResult, 1.0));
        #endif
            // Every pixel stores all three every frame (after its loads above, its own texel only), so they hold the
            // previous frame exactly when the colour history does.
            imageStore(CycleEnvelopeTexture, pixel, AntiFlickerEnvelopeToKeep(envelope, frameBox, hold));
            imageStore(CycleAccumTexture, pixel, cycleAccum);
            // a: the unit of this frame's validity, the one the weights above were computed in (kConvergedRestWeightScale).
            imageStore(CycleTravelTexture, pixel,
                       vec4(AntiFlickerTravelToKeep(travel, hold), closedMark, convergedAtRest ? 1.0 : 0.0));
        }
    }
}
