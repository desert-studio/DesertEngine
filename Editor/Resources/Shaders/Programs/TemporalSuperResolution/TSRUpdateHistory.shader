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
        // computed here from the closest depth through ClipToResurrectionClip, with its jacobian by finite
        // differences of the same projection. One invocation per HISTORY pixel; the history is linear HDR (rgb)
        // with its validity (a: the accumulated weight, 1 = HistorySampleCount samples).
        //
        // Responsive translucency (TemporalUpscalerInputs::ResponsiveAA): the previous weight is held at most 3x
        // the current one, so the current frame is at least UE's responsive 1/4.
        //
        // THE CYCLE (GRASS-FLICKER-SRC, not UE): after the history colour is final, a pixel at rest through a whole
        // ViewFrame::NoiseCycleLength closes it into the exact mean of its filtered frames and holds that mean until
        // the next cycle closes (Common/TemporalAntiFlicker.glslh, the functions TemporalAA.shader step 7 calls);
        // motion, a rejection, a reset or a shading change take the running path above.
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

        // Shared sampler states (UE's shared samplers): every input below is a separate texture read through one
        // of these, bound once by the pass; a same-name macro after each texture keeps the sampled form.
        Uniform(14) sampler LinearClampSampler;
        Uniform(15) sampler PointClampSampler;
        Uniform(1) texture2D SceneColorTexture;            // linear HDR, RenderExtent, jittered
        #define SceneColorTexture sampler2D(SceneColorTexture, LinearClampSampler)
        Uniform(2) texture2D ExposureTexture;              // 1x1 previous adapted luminance
        Uniform(3) texture2D ResponsiveAaTexture;          // R8 coverage of responsive translucency, RenderExtent
        #define ResponsiveAaTexture sampler2D(ResponsiveAaTexture, PointClampSampler)
        Uniform(4) texture2D DilatedVelocityTexture;       // TSR.DilateVelocity: the reprojection vector (NDC)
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
        layout(binding = 12, rgba16f) restrict writeonly uniform image2D HistoryOutTexture;
        #if TSR_WRITE_OUTPUT
        layout(binding = 13, rgba16f) restrict writeonly uniform image2D OutputTexture;
        #endif
        // THE CYCLE (GRASS-FLICKER-SRC): the three cycle histories of View/TemporalSuperResolutionLayout.hpp, all at
        // HistoryExtent, linear and pre-exposed as the colour history, read with texelFetch at the pixel (a pixel at
        // rest reads its own texel). Envelope: r,g the luma box over the last closed cycle, b,a over the open one.
        // Accum: rgb the weighted sum of the open cycle's filtered frames, a the weights (a < 0 broken). Travel: r,g
        // the box's travel over the closed / open cycle, b 1 while the colour history holds a closed cycle's mean,
        // a the frames the pixel has stood at rest (0..CycleLength).
        Uniform(16) texture2D PreviousCycleEnvelopeTexture;
        #define PreviousCycleEnvelopeTexture sampler2D(PreviousCycleEnvelopeTexture, PointClampSampler)
        layout(binding = 17, rgba16f) restrict writeonly uniform image2D CycleEnvelopeOutTexture;
        Uniform(18) texture2D PreviousCycleAccumTexture;
        #define PreviousCycleAccumTexture sampler2D(PreviousCycleAccumTexture, PointClampSampler)
        layout(binding = 19, rgba16f) restrict writeonly uniform image2D CycleAccumOutTexture;
        Uniform(20) texture2D PreviousCycleTravelTexture;
        #define PreviousCycleTravelTexture sampler2D(PreviousCycleTravelTexture, PointClampSampler)
        layout(binding = 21, rgba16f) restrict writeonly uniform image2D CycleTravelOutTexture;

        // 5-tap Catmull-Rom (the 4x4 kernel folded onto bilinear taps, corners dropped), as TemporalAA.shader.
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

        vec4 SampleHistory(texture2D history, vec2 uv)
        {
            const vec4 bilinear = textureLod(sampler2D(history, LinearClampSampler), uv, 0.0);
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

        void main()
        {
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            if (any(greaterThanEqual(pixel, ivec2(HistorySize))))
                return;

            const float exposure = TsrExposure(ExposureTexture, PointClampSampler);
            const vec2  uv       = (vec2(pixel) + 0.5) / HistorySize;
            // The history pixel's centre in the JITTERED input (UE ViewportUVToInputPPCo = uv * size + jitter).
            vec2  inputPPCo  = (uv + JitterUv) * RenderSize;
            ivec2 inputPixel = TsrClampRender(ivec2(floor(inputPPCo)));
            const vec2 dInputKOFetch = inputPPCo - (vec2(inputPixel) + 0.5);
            const bool field         = ReprojectionField > 0.5;

            // The reprojection field's boundary: which side of the depth edge this history pixel is on picks the
            // pixel whose reprojection it takes (UE FetchVelocityDilateBoundary, :752-777).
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
                    const ivec2 dilate      = withinBound ? offset : -offset;
                    jacobianCoordinate      = dInputKOFetch - vec2(dilate);
                    fetchPixel              = TsrClampRender(inputPixel + dilate);
                }
            }

            // The rejection (UE :837-864): the field takes the dilated pixel's bits and the worst of both.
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
            vec2  velocity                      = texelFetch(DilatedVelocityTexture, fetchPixel, 0).xy;
            float reprojectionUpscaleCorrection = 1.0;
            mat2  jacobian                      = mat2(0.0);
            vec2  jacobianAt                    = jacobianCoordinate;
            if (resurrected)
            {
                // The resurrection frame's reprojection of this pixel's closest surface, its jacobian by one-pixel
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

            const vec2 prevUv    = uv - velocity * vec2(0.5, -0.5);
            const bool offScreen = HistoryValid < 0.5 || any(lessThan(prevUv, vec2(0.0))) ||
                                   any(greaterThan(prevUv, vec2(1.0)));
            const bool noHistory = offScreen || (parallaxRejected && !resurrected);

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

            // The kernel and the weights (UE :1102-1170).
            float currentWeight;
            float currentAlignment; // the current frame's spatial alignment: currentWeight / HistoryHysteresis
            float prevWeight;
            bool  historyRejected; // THE CYCLE's rejection term, below
            float kernelInputToHistoryFactor;
            {
                float minRejectionBlendFactor =
                     RejectionFactorToBlendFactor(min(lowFrequencyRejection, reprojectionUpscaleCorrection));
                minRejectionBlendFactor = offScreen ? 1.0 : minRejectionBlendFactor;

                const float coarseAlignment  = TsrSampleWeight(1.0, dInputKO, 0.0);
                const float idealAlignment   = TsrSampleWeight(InputToHistoryFactor, dInputKO, 0.0);
                const float coarseCurrent    = coarseAlignment * HistoryHysteresis;
                const float idealCurrent     = idealAlignment * HistoryHysteresis;

                const float maxValidity              = 1.0 - WeightClampingRejection * decreaseValidityMultiplier;
                const float clampedPrevValidity      = min(prevValidity, maxValidity);
                const float refiningHisteresis       = clampedPrevValidity + idealCurrent > 0.0
                                                           ? idealCurrent / (clampedPrevValidity + idealCurrent)
                                                           : 1.0;
                const float coarseRejectedPrevWeight = min(coarseCurrent * ComputePrevWeightMultiplier(minRejectionBlendFactor), 1.0);
                const float coarseRefiningPrevWeight = min(coarseCurrent * ComputePrevWeightMultiplier(refiningHisteresis), 1.0);
                float       isRefining               = coarseRejectedPrevWeight < coarseRefiningPrevWeight ? 0.0 : 1.0;
                isRefining = min(isRefining, clamp(clampedPrevValidity * HistorySampleCount, 0.0, 1.0));

                // Soften the spatial kernel where the input is noisy (UE :1158).
                const float offScreenInputToHistoryFactor = 1.0 - 0.5 * noiseFiltering;
                const float kernelLerp = noHistory ? 0.0 : clamp(lowFrequencyRejection * 16.0 - 13.0, 0.0, 1.0) * isRefining;
                kernelInputToHistoryFactor = mix(offScreenInputToHistoryFactor, InputToHistoryFactor, kernelLerp);
                const float alignmentFactor = mix(1.0, InputToHistoryFactor, kernelLerp);

                const float alignment = TsrSampleWeight(alignmentFactor, dInputKO, 0.0);
                currentAlignment      = alignment;
                currentWeight         = alignment * HistoryHysteresis;
                prevWeight = min((currentWeight > 0.0 ? currentWeight : coarseCurrent) *
                                      ComputePrevWeightMultiplier(minRejectionBlendFactor),
                                 clampedPrevValidity);
                prevWeight = min(prevWeight, 1.0 - currentWeight);
                // THE CYCLE: the history is REJECTED where the rejection terms (the low-frequency rejection's blend
                // factor, the validity's weight clamping) leave the previous frame less weight than its validity
                // alone would, by more than the validity's 8-bit quantum (the least change the history can store).
                historyRejected = prevWeight < min(prevValidity, 1.0 - currentWeight) - 1.0 / 255.0;
            }

            // The filtered input and its clamp box (UE :1202-1236), pre-exposed.
            vec3  filtered       = vec3(0.0);
            float filteredWeight = 0.0;
            const vec3 center    = max(texelFetch(SceneColorTexture, inputPixel, 0).rgb, vec3(0.0)) * exposure;
            vec3  boxMin         = center;
            vec3  boxMax         = center;
            vec2  lumaBox        = vec2(TsrLuma(center)); // THE CYCLE's luma box (x min, y max) of the same samples
            for (int y = -1; y <= 1; ++y)
            {
                for (int x = -1; x <= 1; ++x)
                {
                    const ivec2 offset = ivec2(x, y);
                    const ivec2 q      = inputPixel + offset;
                    // An edge sample is clamped to the border: a duplicate of a sample already counted.
                    const bool duplicated = any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, ivec2(RenderSize)));
                    const vec3 c          = max(texelFetch(SceneColorTexture, TsrClampRender(q), 0).rgb, vec3(0.0)) * exposure;
                    const float spatial   = duplicated ? 0.0
                                                       : TsrSampleWeight(kernelInputToHistoryFactor, vec2(offset) - dInputKO, 0.005);
                    filtered += c * (spatial * TsrHdrWeight(c));
                    filteredWeight += spatial * TsrHdrWeight(c);
                #if TSR_UPDATE_QUALITY == 0
                    const bool inBox = !duplicated && (x == 0 || y == 0);
                #else
                    const bool inBox = !duplicated;
                #endif
                    if (inBox)
                    {
                        boxMin = min(boxMin, c);
                        boxMax = max(boxMax, c);
                        const float l = TsrLuma(c);
                        lumaBox       = vec2(min(lumaBox.x, l), max(lumaBox.y, l));
                    }
                }
            }
            filtered = filteredWeight > 0.0 ? filtered / filteredWeight : center;

            // The history clamped into the box, as much as the rejection allows (UE :1250-1256).
            const vec3 prevExposed  = prevColor * exposure;
            const vec3 clampedPrev  = clamp(prevExposed, boxMin, boxMax);
            const vec2 clampWeights = WeightedLerpFactors(TsrHdrWeight(clampedPrev), TsrHdrWeight(prevExposed), disableHistoryClamp);
            const vec3 blendedPrev  = clampedPrev * clampWeights.x + prevExposed * clampWeights.y;

            // The validity clamped by the output pixel velocity, raised back for stability on high-contrast edges
            // (UE :1262-1282).
            {
                const float outputPixelVelocity = length(velocity * 0.5 * OutputSize);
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
            const vec3  result         = blendSum > 0.0 ? (blendedPrev * blendPrev + filtered * blendInput) / blendSum : filtered;
            const float validity       = ceil(255.0 * clamp(outputValidity, 0.0, 1.0)) / 255.0;

            vec3 linearResult = result / exposure;

            // THE CYCLE (GRASS-FLICKER-SRC; TemporalAA.shader step 7, the same functions of
            // Common/TemporalAntiFlicker.glslh). The jitter and every per-frame noise repeat together every
            // CycleLength frames, so a running mean of them never stands still; a pixel AT REST through a whole
            // cycle closes it into the exact mean, which stands as its history and output until the next cycle
            // closes. The envelope, the travel and the rest test are in the linear, pre-exposed space of the colour
            // history (this frame's luma box / exposure); a reset (CycleHistoryValid 0) reads none of the three
            // histories and opens the cycle broken.
            const vec2  frameBox      = lumaBox / exposure;
            const float velocityPixels = length(velocity * 0.5 * OutputSize);
            // The envelope and the travel are read at the pixel, not reprojected: kept whole only where the pixel is
            // still (AntiFlickerStillness), restarted at this frame's box where it moves.
            const float hold          = AntiFlickerStillness(velocityPixels);
            const bool  keepCycle     = CycleHistoryValid > 0.5 && !noHistory && !resurrected;
            const vec4  prevEnvelope  = keepCycle ? texelFetch(PreviousCycleEnvelopeTexture, pixel, 0) * HistoryPreExposureCorrection
                                                  : frameBox.xyxy;
            const vec4  prevTravel    = keepCycle ? texelFetch(PreviousCycleTravelTexture, pixel, 0) : vec4(0.0);
            const vec4  envelope      = AntiFlickerCycleEnvelope(prevEnvelope, frameBox, CyclePhase);
            const vec2  travel        = AntiFlickerCycleTravel(prevTravel.xy * HistoryPreExposureCorrection, prevEnvelope,
                                                               frameBox, CyclePhase);
            // AT REST: a history kept (on screen, not disoccluded, not resurrected) and not rejected (historyRejected:
            // a rejection breaks the cycle and drops the hold the same frame), not responsive, still for a whole cycle
            // (AntiFlickerCycleRest's travel bound, far below kAntiFlickerStillPixels) and this frame's box within the
            // frame noise of the last closed cycle's range.
            const bool  atRest        = keepCycle && !historyRejected &&
                                        AntiFlickerCycleRest(envelope.xy, travel.x, frameBox, velocityPixels, CycleLength,
                                                             responsive);
            const bool  closedHistory = prevTravel.b > 0.5;
            float       closedMark    = 0.0;
            if (atRest && closedHistory)
            {
                // The closed cycle's mean stands: the history texel as it is, unresampled, no clamp, no blend.
                linearResult = AntiFlickerCycleHold(texelFetch(sampler2D(PreviousHistoryTexture, PointClampSampler), pixel, 0).rgb,
                                                    HistoryPreExposureCorrection);
                closedMark   = 1.0;
            }
            // The accumulator takes the filtered input with the weight the running mean gives it (the current
            // frame's alignment x its tone weight; HistoryHysteresis is common to every frame and cancels). A frame
            // weighs at most 1 (both factors <= 1), inside CycleCapacity / CycleLength.
            const float cycleWeight = currentAlignment * TsrHdrWeight(filtered);
            const vec4  prevAccum   = atRest && CyclePhase > 0.5 ? texelFetch(PreviousCycleAccumTexture, pixel, 0)
                                                                 : kAntiFlickerCycleBroken;
            vec4 cycleAccum = AntiFlickerCycleAccumulate(atRest, prevAccum, filtered / exposure, cycleWeight, CyclePhase,
                                                         CycleHistoryValid, CycleCapacity, HistoryPreExposureCorrection);
            vec3 closedMean;
            if (AntiFlickerCycleClose(cycleAccum, CyclePhase, CycleLength, closedMean))
            {
                linearResult = closedMean;
                closedMark   = 1.0;
            }
            const float restFrames = atRest ? min(prevTravel.a + 1.0, CycleLength) : 0.0;

            imageStore(HistoryOutTexture, pixel, vec4(linearResult, validity));
        #if TSR_WRITE_OUTPUT
            imageStore(OutputTexture, pixel, vec4(linearResult, 1.0));
        #endif
            imageStore(CycleEnvelopeOutTexture, pixel, AntiFlickerEnvelopeToKeep(envelope, frameBox, hold));
            imageStore(CycleAccumOutTexture, pixel, cycleAccum);
            imageStore(CycleTravelOutTexture, pixel, vec4(AntiFlickerTravelToKeep(travel, hold), closedMark, restFrames));
        }
    }
}
