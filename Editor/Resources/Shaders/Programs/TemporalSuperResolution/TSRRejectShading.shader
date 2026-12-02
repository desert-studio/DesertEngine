// DesertAsset {"Kind":"Shader","Guid":"a187cddc15cb4fa886534def869569e8","Versions":{"SHDR":1},"Dependencies":[]}
Shader "TSRRejectShading"
{
    Compute
    {
        // TSR.RejectShading. Ported from UE 5.8 Engine/Shaders/Private/TemporalSuperResolution/TSRRejectShading.usf
        // (the pass :452-910) and TSRShadingAnalysis.ush MeasureRejection :496-644, in UE's shading-measurement
        // colour space (SMCS, the guide colour squared): the input and the reprojected history are first made
        // consistent by mutual annihilation (RejectShadingCS :704-709: InputC2 = Clamp3x3(Input, Clamp3x3(History,
        // Input)), HistoryC2 = Clamp3x3(History, Clamp3x3(Input, History))); then the 3x3-blurred HistoryC2 is
        // clamped into the min/max box of the 3x3-blurred InputC2, widened by the clamp error (quantization,
        // Blur3x3(min(|TotalVariation3x3(|InputC0 - InputC2|)|, |TotalVariation3x3(InputC2)|)) :513-517, the box
        // size of InputC2) and the moire error; rejection = 1 - clamped energy / delta, median-filtered.
        // Adapted: the convolutions run on a 16x16 shared-memory tile per 8x8 group instead of UE's tensor
        // registers / wave ops; a convolution reading past the tile clamps at its edge, as UE's do at its 32x32
        // tile's (r.TSR.ShadingRejection.TileOverscan 3: UE's chain is deeper than its overscan too); the
        // annihilated tiles and the flicker chain are held as halves (UE's tsr_half) to fit 32 KB of shared memory.
        // The new guide is the input itself.
        //
        // FLICKERING (r.TSR.ShadingRejection.Flickering, EnableFlickeringHeuristic; a uniform as in UE): UE
        // ComputeMoireError (Common/TemporalAntiFlicker.glslh) runs first on the same tile, from this frame's
        // opaque luma (TSR.MeasureFlickeringLuma, UE InputMoireLumaTexture) and the reprojected flickering history:
        // it tracks each pixel's gradient sign flips over time, spreads them over the neighbourhood
        // (Max3x3(Max3x3)) and turns their running mean into this frame's moire error, which widens the clamp box
        // of the reprojected measure. Off, the moire error is 0 and the history is reset. The pass has one
        // composed input (no separate translucency texture): InputLumaModification compares the opaque luma with
        // it, which covers UE's translucency change. A pixel is static by 1 - IsMovingMask (UE :239; the mask is
        // TSR.DilateVelocity's, UE TSRDilateVelocity.usf :333-366).
        //
        // THIN GEOMETRY (TSR_THIN_GEOMETRY, the project's r.TSR.ThinGeometryDetection; UE DIM_THIN_GEOMETRY_DETECTION,
        // TSRRejectShading.usf FetchThinGeometryEdge :123-140 and :497-505 / :644-666, TSRShadingAnalysis.ush
        // MeasureRejection :530-560 and ComputeMoireError :416-424): ThinGeometryTexture is TSR.DetectThinGeometry's
        // weight (UE R8Output[ThinGeometryTextureIndex]: weight * 127 << 1 | cluster-hole bit). Where it is above
        // 1/127 the clamp box of the filtered input is relaxed toward the 3x3 box of the filtered history by that
        // weight, then replaced by the 3x3 box of the history clamped into the relaxed box, so a sub-pixel wire or
        // leaf that the input catches only on some frames keeps its history instead of being rejected. That last
        // Min/Max3x3 is one more apron: the group writes a 6x6 tile (apron 5) instead of 8x8 (apron 4), from the
        // same 16x16 load. The flickering history counts a thin pixel's small gradients as flicker (UE
        // r.TSR.ThinGeometryDetection.AntiFlickering 1, its default). The resurrected frame is measured without the
        // relaxation, as in UE (:776).
        //
        // HISTORY RESURRECTION (r.TSR.Resurrection; UE IsResurrectedFrameCloserThanPreviousFrame :263,
        // IsWorthMeasuringRejectionOfResurrectedFrame :286, ShouldResurrectHistory :308, the pass :716-790): where
        // the resurrected guide (TSR.DecimateHistory, from the persistent frame) is closer to the input than the
        // reprojected one over a 3x3 of 3x3 sums, and the reprojected one is rejected (< 0.5) anywhere in the group,
        // the rejection is measured again against the resurrected guide; a pixel whose rejection improves by more
        // than 0.1 takes the resurrected rejection and is flagged resurrected (bit 1 of the mask), and
        // TSR.UpdateHistory then reprojects the persistent colour frame instead of the previous one. Adapted: UE
        // overwrites the reprojection field here (OverwriteReprojectionFieldWithResurrection :334); UpdateHistory
        // computes the resurrection reprojection itself from the closest depth instead, so the field stays one
        // pass's output.
        //
        // SPATIAL ANTI-ALIASING INPUT (UE ComputeSpatialAntiAliaserLumaLDR / IsAliasingVisible /
        // ShouldSpatialAntiAlias, TSRShadingAnalysis.ush :171-212): AntiAliasInputTexture.x the input's LDR luma
        // l / (0.5 + l), .y 1 where TSR.SpatialAntiAliasing must run.
        //
        // In UE's guide colour space (TSRColorSpace.ush: c / (c + 0.17) of the pre-exposed colour). Writes:
        //   HistoryRejectionTexture: x LowFrequencyRejection (UE RejectionBlendFinal), y DisableHistoryClamp (UE
        //                       RejectionClampBlend), z DecreaseValidityMultiplier, w the bit mask / 255 (TSRCommon
        //                       kRejectionNotDisoccluded / kRejectionResurrected); a pixel off screen or parallax
        //                       disoccluded and not resurrected has 0 / 0 / 1;
        //   GuideOutTexture / MoireOutTexture: this frame's guide and moire histories;
        //   AntiAliasInputTexture: above.
        //
        LocalSize(8, 8, 1);

        #include <Common/TSRCommon.glslh>

        // Shared sampler states (UE's shared samplers): every input below is a separate texture read through one
        // of these, bound once by the pass; a same-name macro after each texture keeps the sampled form.
        Uniform(11) sampler PointClampSampler;
        Uniform(1) texture2D SceneColorTexture;       // linear HDR, RenderExtent, jittered
        #define SceneColorTexture sampler2D(SceneColorTexture, PointClampSampler)
        Uniform(2) texture2D ExposureTexture;         // 1x1 previous adapted luminance
        Uniform(3) texture2D ReprojectedGuideTexture; // rgb guide (GCS), a validity
        #define ReprojectedGuideTexture sampler2D(ReprojectedGuideTexture, PointClampSampler)
        Uniform(4) texture2D ReprojectedMoireTexture; // the flickering history (Common/TemporalAntiFlicker.glslh)
        #define ReprojectedMoireTexture sampler2D(ReprojectedMoireTexture, PointClampSampler)
        Uniform(12) texture2D FlickeringLumaTexture;  // TSR.MeasureFlickeringLuma: the opaque luma, GCS (UE MoireInput)
        #define FlickeringLumaTexture sampler2D(FlickeringLumaTexture, PointClampSampler)
        Uniform(13) utexture2D DepthErrorMovingTexture; // TSR.DilateVelocity: Common/TSRCommon.glslh DecodeIsMovingMask
        #define DepthErrorMovingTexture usampler2D(DepthErrorMovingTexture, PointClampSampler)
        Uniform(5) texture2D ResurrectedGuideTexture; // rgb guide (GCS), a 1 on screen in the resurrection frame
        #define ResurrectedGuideTexture sampler2D(ResurrectedGuideTexture, PointClampSampler)
        layout(binding = 6, rgba16f) restrict writeonly uniform image2D HistoryRejectionTexture;
        layout(binding = 7, rgba16f) restrict writeonly uniform image2D GuideOutTexture;
        layout(binding = 8, rgba16f) restrict writeonly uniform image2D MoireOutTexture;
        layout(binding = 9, rgba16f) restrict writeonly uniform image2D AntiAliasInputTexture;

        #ifndef TSR_THIN_GEOMETRY
        #define TSR_THIN_GEOMETRY 0
        #endif

        #if TSR_THIN_GEOMETRY
        Uniform(10) utexture2D ThinGeometryTexture; // TSR.DetectThinGeometry: weight * 127 << 1 | cluster-hole bit
        #define ThinGeometryTexture usampler2D(ThinGeometryTexture, PointClampSampler)
        const int kTile  = 6;
        const int kApron = 5; // Blur3x3 -> MinMax3x3 -> lerp-clamped history's MinMax3x3 -> Median3x3 -> Min/Max3x3
        #else
        const int kTile  = 8;
        const int kApron = 4; // Blur3x3 -> MinMax3x3 -> Median3x3 -> Min/Max3x3
        #endif
        const int kLanes      = 8; // LocalSize per side; a lane past kTile only loads and filters
        const int kLaneCount  = kLanes * kLanes;
        const int kLoad       = kTile + 2 * kApron;     // 16
        const int kBlur       = kLoad - 2;              // 14, at 1 in the load tile
        const int kRawOffset  = kApron - 2;             // the raw factors' offset in the load tile: 2, or 3 thin
        const int kRaw        = kLoad - 2 * kRawOffset; // 12, or 10 thin
        const int kMedian     = kRaw - 2;               // 10, or 8 thin
        const int kMatch      = kTile + 2;              // the match sums' region, at kApron - 1 in the load tile
        const int kLerpClamp  = kBlur - 2;              // the lerp-clamped history's region (thin), at 2

        const int   kTexels   = kLoad * kLoad;
        const int   kPerLane  = kTexels / kLaneCount; // 4: a lane's tile entries, i = lane + k * kLaneCount

        shared vec3  s_Input[kTexels];       // GCS
        shared vec3  s_History[kTexels];     // GCS
        shared vec3  s_Resurrected[kTexels]; // the resurrected guide, GCS
        // Four half2 planes of the 16x16 tile (UE's tsr_half tensors), reused by each chain: the moire chain's
        // single-channel pairs, then the measure's planes A (s_Half0/1) and B (s_Half2/3), SMCS rgb each.
        shared uint  s_Half0[kTexels];
        shared uint  s_Half1[kTexels];
        shared uint  s_Half2[kTexels];
        shared uint  s_Half3[kTexels];
        shared vec3  s_BlurInput[kBlur * kBlur];
        shared vec3  s_BlurHistory[kBlur * kBlur];
        shared vec4  s_Raw[kRaw * kRaw];   // rgb RawClampedEnergy, a RawRejection
        shared vec3  s_Delta[kRaw * kRaw];
        shared vec4  s_Median[kMedian * kMedian];
        shared float s_MoireError[kRaw * kRaw];   // UE MoireError on the raw factors' region
        shared float s_MatchSum[kMatch * kMatch]; // UE TotalMatchDiff (Sum3x3 of MatchDiff) around the output tile
        #if TSR_THIN_GEOMETRY
        shared vec3 s_LerpClamped[kLerpClamp * kLerpClamp]; // the filtered history clamped into the relaxed box
        #endif
        shared uint  s_WantResurrection;

        ivec2 TileCoord(int i)
        {
            return ivec2(i % kLoad, i / kLoad);
        }

        // A 3x3 tap of the 16x16 tile, clamped at its edge (UE's convolutions at its tile's overscan edge).
        int TileTap(ivec2 c, int x, int y)
        {
            const ivec2 t = clamp(c + ivec2(x, y), ivec2(0), ivec2(kLoad - 1));
            return t.y * kLoad + t.x;
        }

        vec2 Half2At(uint packed)
        {
            return unpackHalf2x16(packed);
        }

        vec3 PlaneA(int j)
        {
            return vec3(unpackHalf2x16(s_Half0[j]), unpackHalf2x16(s_Half1[j]).x);
        }

        vec3 PlaneB(int j)
        {
            return vec3(unpackHalf2x16(s_Half2[j]), unpackHalf2x16(s_Half3[j]).x);
        }

        void StorePlaneA(int j, vec3 c)
        {
            s_Half0[j] = packHalf2x16(c.xy);
            s_Half1[j] = packHalf2x16(vec2(c.z, 0.0));
        }

        void StorePlaneB(int j, vec3 c)
        {
            s_Half2[j] = packHalf2x16(c.xy);
            s_Half3[j] = packHalf2x16(vec2(c.z, 0.0));
        }

        // The guide measured against the input, in SMCS (UE ExposedHistory / ExposedResurrectedHistory).
        vec3 GuideSMCS(int j, bool resurrected)
        {
            return GCSToSMCS(resurrected ? s_Resurrected[j] : s_History[j]);
        }

        void Sort(inout vec4 a, inout vec4 b)
        {
            const vec4 lo = min(a, b);
            b             = max(a, b);
            a             = lo;
        }

        // Per-channel median of nine (the opt_med9 exchange network on component-wise min/max).
        vec4 Median9(vec4 p[9])
        {
            Sort(p[1], p[2]); Sort(p[4], p[5]); Sort(p[7], p[8]);
            Sort(p[0], p[1]); Sort(p[3], p[4]); Sort(p[6], p[7]);
            Sort(p[1], p[2]); Sort(p[4], p[5]); Sort(p[7], p[8]);
            Sort(p[0], p[3]); Sort(p[5], p[8]); Sort(p[4], p[7]);
            Sort(p[3], p[6]); Sort(p[1], p[4]); Sort(p[2], p[5]);
            Sort(p[4], p[7]); Sort(p[4], p[2]); Sort(p[6], p[4]);
            Sort(p[4], p[2]);
            return p[4];
        }

        #if TSR_THIN_GEOMETRY
        // UE FetchThinGeometryEdge's HistoryRelaxationWeight, with MeasureRejection's cut at one code (:533).
        float ThinGeometryRelaxationAt(ivec2 p)
        {
            const float weight = float(texelFetch(ThinGeometryTexture, TsrClampRender(p), 0).r >> 1u) * (1.0 / 127.0);
            return weight > 1.0 / 127.0 ? weight : 0.0;
        }
        #endif

        // UE ComputeMoireError (TSRShadingAnalysis.ush :215-491; RejectShadingCS :470-531) over the group's tile: its
        // convolutions here, every per-pixel step in Common/TemporalAntiFlicker.glslh, in UE's order. Every lane
        // calls it (it has barriers). Writes s_MoireError on the raw factors' region and this frame's flickering
        // history (MoireOutTexture) on the output tile.
        void ComputeMoireErrorTile(int lane, ivec2 origin)
        {
            const bool cameraCut = HistoryValid < 0.5;
            vec4       prevMoire[kPerLane];
            float      isStatic[kPerLane]; // UE bIsStatic :239

            // 1. UE :235-270: InputLuma = GCSToSMCS(MoireInput), the previous flickering luma (SMCS) and how much the
            // colour changed since the luma was measured (the pass's one composed input stands for both of UE's).
            for (int k = 0; k < kPerLane; ++k)
            {
                const int   i          = lane + k * kLaneCount;
                const ivec2 p          = TsrClampRender(origin + TileCoord(i));
                const float moireInput = texelFetch(FlickeringLumaTexture, p, 0).r;
                const float inputLuma  = moireInput * moireInput; // GCSToSMCS
                prevMoire[k]           = texelFetch(ReprojectedMoireTexture, p, 0);
                isStatic[k]            = 1.0 - DecodeIsMovingMask(texelFetch(DepthErrorMovingTexture, p, 0).r);
                const vec3  composed   = GCSToSMCS(s_Input[i]);
                s_Half0[i] = packHalf2x16(vec2(inputLuma, AntiFlickerUnpackHistory(prevMoire[k], isStatic[k]).Flickering));
                s_Half1[i] = packHalf2x16(vec2(AntiFlickerInputLumaModification(inputLuma, composed, composed, 1.0), 0.0));
            }
            barrier();

            // 2. UE :286 AnnihilateMutuallySingleChannel3x3 = AnnihilateToGuide3x3((Input, History), (History,
            // Input)) = Clamp3x3(ToClamp, Clamp3x3(Guide, ToClamp)): the inner clamp into s_Half2, the outer one,
            // (InputC2, HistoryC2), into s_Half3.
            for (int i = lane; i < kTexels; i += kLaneCount)
            {
                const ivec2 c      = TileCoord(i);
                const vec2  center = Half2At(s_Half0[i]);
                vec2        lo     = center;
                vec2        hi     = center;
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const vec2 v = Half2At(s_Half0[TileTap(c, x, y)]);
                        lo           = min(lo, v);
                        hi           = max(hi, v);
                    }
                }
                s_Half2[i] = packHalf2x16(clamp(center.yx, lo, hi));
            }
            barrier();
            for (int i = lane; i < kTexels; i += kLaneCount)
            {
                const ivec2 c  = TileCoord(i);
                vec2        lo = Half2At(s_Half2[i]);
                vec2        hi = lo;
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const vec2 v = Half2At(s_Half2[TileTap(c, x, y)]);
                        lo           = min(lo, v);
                        hi           = max(hi, v);
                    }
                }
                s_Half3[i] = packHalf2x16(clamp(Half2At(s_Half0[i]), lo, hi));
            }
            barrier();

            // 3. UE :291 Blur3x3((InputC2, HistoryC2)): (FilteredInput, FilteredHistory) into s_Half2 (the blur of
            // InputLumaModification is taken where step 7 uses it).
            for (int i = lane; i < kTexels; i += kLaneCount)
            {
                const ivec2 c   = TileCoord(i);
                vec2        sum = vec2(0.0);
                for (int y = -1; y <= 1; ++y)
                    for (int x = -1; x <= 1; ++x)
                        sum += (x == 0 ? 1.0 : 0.5) * (y == 0 ? 1.0 : 0.5) * Half2At(s_Half3[TileTap(c, x, y)]);
                s_Half2[i] = packHalf2x16(sum * kFilteringWeight);
            }
            barrier();

        #if TSR_THIN_GEOMETRY
            // 4. UE :303-327: the filtered history clamped into the filtered input's 3x3 box lerped toward the
            // filtered history's by the relaxation weight, into s_Half1.y.
            for (int i = lane; i < kTexels; i += kLaneCount)
            {
                const ivec2 c          = TileCoord(i);
                const float relaxation = ThinGeometryRelaxationAt(origin + c);
                const vec2  center     = Half2At(s_Half2[i]);
                vec2        lo         = center;
                vec2        hi         = center;
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const vec2 v = Half2At(s_Half2[TileTap(c, x, y)]);
                        lo           = min(lo, v);
                        hi           = max(hi, v);
                    }
                }
                const float lerpClamped = clamp(center.y, mix(lo.x, lo.y, relaxation), mix(hi.x, hi.y, relaxation));
                s_Half1[i] = packHalf2x16(vec2(Half2At(s_Half1[i]).x, lerpClamped));
            }
            barrier();
        #endif

            // 5. UE :297-370: the filtered input's 3x3 box (a relaxed pixel's: the lerp-clamped history's), InputC2's
            // 3x3 box size and the raw rejection; held in registers, as the step reads its neighbours' s_Half3.
            vec2  raw[kPerLane];
            float delta[kPerLane];
            for (int k = 0; k < kPerLane; ++k)
            {
                const int   i        = lane + k * kLaneCount;
                const ivec2 c        = TileCoord(i);
                const vec2  filtered = Half2At(s_Half2[i]);
                float       boxMin   = filtered.x;
                float       boxMax   = boxMin;
                float       c2Min    = Half2At(s_Half3[i]).x;
                float       c2Max    = c2Min;
        #if TSR_THIN_GEOMETRY
                float lerpMin = Half2At(s_Half1[i]).y;
                float lerpMax = lerpMin;
        #endif
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const int   j  = TileTap(c, x, y);
                        const float fi = Half2At(s_Half2[j]).x;
                        const float c2 = Half2At(s_Half3[j]).x;
                        boxMin         = min(boxMin, fi);
                        boxMax         = max(boxMax, fi);
                        c2Min          = min(c2Min, c2);
                        c2Max          = max(c2Max, c2);
        #if TSR_THIN_GEOMETRY
                        const float lc = Half2At(s_Half1[j]).y;
                        lerpMin        = min(lerpMin, lc);
                        lerpMax        = max(lerpMax, lc);
        #endif
                    }
                }
        #if TSR_THIN_GEOMETRY
                if (ThinGeometryRelaxationAt(origin + c) > 0.0)
                {
                    boxMin = lerpMin;
                    boxMax = lerpMax;
                }
        #endif
                const vec3 r = AntiFlickerRawRejection(filtered.x, filtered.y, boxMin, boxMax, c2Max - c2Min,
                                                       kQuantizationError, kFilteringWeight);
                raw[k]   = r.xy;
                delta[k] = r.z;
            }
            barrier();
            for (int k = 0; k < kPerLane; ++k)
                s_Half3[lane + k * kLaneCount] = packHalf2x16(raw[k]);
            barrier();

            // 6. UE :374 Median3x3((RawClampedEnergy, RawRejection)) into s_Half2.
            for (int i = lane; i < kTexels; i += kLaneCount)
            {
                const ivec2 c = TileCoord(i);
                vec4        taps[9];
                for (int t = 0; t < 9; ++t)
                    taps[t] = vec4(Half2At(s_Half3[TileTap(c, t % 3 - 1, t / 3 - 1)]), 0.0, 0.0);
                s_Half2[i] = packHalf2x16(Median9(taps).xy);
            }
            barrier();

            // 7. UE :374-442: MaxRMinG3x3 of the median, ClampPlus3x3(PrevFlickeringHistory, InputLuma), Blur3x3 of
            // InputLumaModification, the simulated history update and the gradient variation; (GradientVariation,
            // IsFlicker) into s_Half3.
            float currentGradient[kPerLane];
            float finalFlickeringGCS[kPerLane];
            float isFlicker[kPerLane];
            bool  thinGeometryRegion[kPerLane];
            for (int k = 0; k < kPerLane; ++k)
            {
                const int   i                = lane + k * kLaneCount;
                const ivec2 c                = TileCoord(i);
                const vec2  luma             = Half2At(s_Half0[i]); // (InputLuma, PrevFlickeringHistory)
                float       clampedEnergy    = 0.0;
                float       clampBlend       = 1.0;
                float       lumaModification = 0.0;
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const int  j      = TileTap(c, x, y);
                        const vec2 median = Half2At(s_Half2[j]);
                        clampedEnergy     = max(clampedEnergy, median.x);
                        clampBlend        = min(clampBlend, median.y);
                        lumaModification += (x == 0 ? 1.0 : 0.5) * (y == 0 ? 1.0 : 0.5) * Half2At(s_Half1[j]).x;
                    }
                }
                lumaModification *= kFilteringWeight;

                // UE MinMaxPlus3x3: the plus-shaped neighbourhood.
                float lumaMin = luma.x;
                float lumaMax = luma.x;
                for (int t = 0; t < 4; ++t)
                {
                    const ivec2 o = t < 2 ? ivec2(t * 2 - 1, 0) : ivec2(0, t * 2 - 5);
                    const float v = Half2At(s_Half0[TileTap(c, o.x, o.y)]).x;
                    lumaMin       = min(lumaMin, v);
                    lumaMax       = max(lumaMax, v);
                }

                currentGradient[k] = AntiFlickerCurrentGradient(luma.x, luma.y, clamp(luma.y, lumaMin, lumaMax),
                                                                clampedEnergy, delta[k], clampBlend, lumaModification,
                                                                finalFlickeringGCS[k]);
        #if TSR_THIN_GEOMETRY
                const float relaxation = ThinGeometryRelaxationAt(origin + c);
        #else
                const float relaxation = 0.0;
        #endif
                const float variation = AntiFlickerGradientVariation(
                     currentGradient[k], AntiFlickerUnpackHistory(prevMoire[k], isStatic[k]).Gradient, relaxation, cameraCut,
                     isFlicker[k], thinGeometryRegion[k]);
                s_Half3[i] = packHalf2x16(vec2(variation, isFlicker[k]));
            }
            barrier();

            // 8. UE :445 Max3x3(Max3x3((GradientVariation, IsFlicker))): the first Max3x3 into s_Half2.
            for (int i = lane; i < kTexels; i += kLaneCount)
            {
                const ivec2 c = TileCoord(i);
                vec2        m = vec2(0.0);
                for (int y = -1; y <= 1; ++y)
                    for (int x = -1; x <= 1; ++x)
                        m = max(m, Half2At(s_Half3[TileTap(c, x, y)]));
                s_Half2[i] = packHalf2x16(m);
            }
            barrier();

            // 9. The second Max3x3 and UE :447-490, the accumulation and the moire error.
            const vec2 countInvThresholds = AntiFlickerCountInvThresholds(FlickeringFramePeriod);
            for (int k = 0; k < kPerLane; ++k)
            {
                const int   i            = lane + k * kLaneCount;
                const ivec2 c            = TileCoord(i);
                vec2        contribution = vec2(0.0);
                for (int y = -1; y <= 1; ++y)
                    for (int x = -1; x <= 1; ++x)
                        contribution = max(contribution, Half2At(s_Half2[TileTap(c, x, y)]));

                const ivec2 pixel       = origin + c;
                const bool  disoccluded = texelFetch(ReprojectedGuideTexture, TsrClampRender(pixel), 0).a < 0.5;
                float       moireError;
                const vec4  history =
                     AntiFlickerAccumulate(AntiFlickerUnpackHistory(prevMoire[k], isStatic[k]), currentGradient[k],
                                           isFlicker[k], contribution, disoccluded, thinGeometryRegion[k],
                                           countInvThresholds, finalFlickeringGCS[k], Half2At(s_Half1[i]).x, isStatic[k],
                                           moireError);

                const ivec2 r = c - kRawOffset;
                if (all(greaterThanEqual(r, ivec2(0))) && all(lessThan(r, ivec2(kRaw))))
                    s_MoireError[r.y * kRaw + r.x] = moireError;
                const ivec2 t = c - kApron;
                if (all(greaterThanEqual(t, ivec2(0))) && all(lessThan(t, ivec2(kTile))) &&
                    all(lessThan(pixel, ivec2(RenderSize))))
                    imageStore(MoireOutTexture, pixel, history);
            }
            barrier();
        }

        // UE MeasureRejection (TSRShadingAnalysis.ush :496-644) over the group's tile, after RejectShadingCS's mutual
        // annihilation of the input and the guide (:704-709; AnnihilateMutually3x3 :767 for the resurrected frame,
        // the same operation): Blur3x3 -> clamp box -> Median3x3 -> MaxRGBMinA3x3. Every lane calls it (it has
        // barriers); the result is this lane's pixel.
        // @p withMoire: the flicker error widens the box (UE passes MoireError 0 for the resurrected frame).
        // @p tileLocal: this lane's output pixel in the tile (a lane past kTile reads the last one, writes none).
        void MeasureRejectionTile(ivec2 tileLocal, int lane, ivec2 origin, bool resurrected, bool withMoire,
                                  out float blendFinal, out float clampBlend)
        {
            // 1. Clamp3x3(Guide, ToClamp) of both, in SMCS: plane A = the guide clamped into the input's 3x3 box,
            // plane B = the input clamped into the guide's.
            for (int i = lane; i < kTexels; i += kLaneCount)
            {
                const ivec2 c          = TileCoord(i);
                const vec3  inputSm      = GCSToSMCS(s_Input[i]);
                const vec3  history    = GuideSMCS(i, resurrected);
                vec3        inputMin   = inputSm;
                vec3        inputMax   = inputSm;
                vec3        historyMin = history;
                vec3        historyMax = history;
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const int  j = TileTap(c, x, y);
                        const vec3 n = GCSToSMCS(s_Input[j]);
                        const vec3 h = GuideSMCS(j, resurrected);
                        inputMin     = min(inputMin, n);
                        inputMax     = max(inputMax, n);
                        historyMin   = min(historyMin, h);
                        historyMax   = max(historyMax, h);
                    }
                }
                StorePlaneA(i, clamp(history, inputMin, inputMax));
                StorePlaneB(i, clamp(inputSm, historyMin, historyMax));
            }
            barrier();

            // 2. InputC2 = Clamp3x3(Input, A) into plane A, HistoryC2 = Clamp3x3(History, B) into plane B; held in
            // registers, as the step reads its neighbours' planes.
            vec3 inputC2[kPerLane];
            vec3 historyC2[kPerLane];
            for (int k = 0; k < kPerLane; ++k)
            {
                const int   i    = lane + k * kLaneCount;
                const ivec2 c    = TileCoord(i);
                vec3        aMin = PlaneA(i);
                vec3        aMax = aMin;
                vec3        bMin = PlaneB(i);
                vec3        bMax = bMin;
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const int  j = TileTap(c, x, y);
                        const vec3 a = PlaneA(j);
                        const vec3 b = PlaneB(j);
                        aMin         = min(aMin, a);
                        aMax         = max(aMax, a);
                        bMin         = min(bMin, b);
                        bMax         = max(bMax, b);
                    }
                }
                inputC2[k]   = clamp(GCSToSMCS(s_Input[i]), aMin, aMax);
                historyC2[k] = clamp(GuideSMCS(i, resurrected), bMin, bMax);
            }
            barrier();
            for (int k = 0; k < kPerLane; ++k)
            {
                StorePlaneA(lane + k * kLaneCount, inputC2[k]);
                StorePlaneB(lane + k * kLaneCount, historyC2[k]);
            }
            barrier();

            // 3. :511, :523 FilteredHistory = Blur3x3(HistoryC2), FilteredInput = Blur3x3(InputC2) (UE: 1, 0.5
            // cross, 0.25 diagonal, normalised by FilteringWeight).
            for (int i = lane; i < kBlur * kBlur; i += kLaneCount)
            {
                const ivec2 c   = ivec2(i % kBlur, i / kBlur) + 1;
                vec3        sIn = vec3(0.0);
                vec3        sHi = vec3(0.0);
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const float w = (x == 0 ? 1.0 : 0.5) * (y == 0 ? 1.0 : 0.5);
                        const int   j = (c.y + y) * kLoad + c.x + x;
                        sIn += w * PlaneA(j);
                        sHi += w * PlaneB(j);
                    }
                }
                s_BlurInput[i]   = sIn * kFilteringWeight;
                s_BlurHistory[i] = sHi * kFilteringWeight;
            }
            barrier();

            // 4. :513-514 min(|TotalVariation3x3(|InputC0 - InputC2|)|, |TotalVariation3x3(InputC2)|) into plane B
            // (HistoryC2 is blurred); UE TSRConvolutionNetwork.ush TotalVariation3x3 :662-666 = 1.125 X - 0.125 Sum3x3.
            for (int i = lane; i < kTexels; i += kLaneCount)
            {
                const ivec2 c       = TileCoord(i);
                vec3        sumDiff = vec3(0.0);
                vec3        sumC2   = vec3(0.0);
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const int  j  = TileTap(c, x, y);
                        const vec3 c2 = PlaneA(j);
                        sumDiff += abs(GCSToSMCS(s_Input[j]) - c2);
                        sumC2 += c2;
                    }
                }
                const vec3 c2 = PlaneA(i);
                const vec3 totalVarInputDiffC0C2 = abs(1.125 * abs(GCSToSMCS(s_Input[i]) - c2) - 0.125 * sumDiff);
                const vec3 totalVarInputC2       = abs(1.125 * c2 - 0.125 * sumC2);
                StorePlaneB(i, min(totalVarInputDiffC0C2, totalVarInputC2));
            }
            barrier();

        #if TSR_THIN_GEOMETRY
            // 4b. UE MeasureRejection :530-547 (thin geometry; never for the resurrected frame): the filtered input's
            // 3x3 box lerped toward the filtered history's 3x3 box by the relaxation weight, and the filtered
            // history clamped into it, on the 12x12 region the raw factors' Min/Max3x3 below reads.
            for (int i = lane; i < kLerpClamp * kLerpClamp; i += kLaneCount)
            {
                const ivec2 c          = ivec2(i % kLerpClamp, i / kLerpClamp) + 2; // in the 16x16 tile
                const ivec2 b          = c - 1;                                     // in the 14x14 blurred tile
                const float relaxation = resurrected ? 0.0 : ThinGeometryRelaxationAt(origin + c);
                vec3        boxMin     = s_BlurInput[b.y * kBlur + b.x];
                vec3        boxMax     = boxMin;
                vec3        historyMin = s_BlurHistory[b.y * kBlur + b.x];
                vec3        historyMax = historyMin;
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const int j = (b.y + y) * kBlur + b.x + x;
                        boxMin      = min(boxMin, s_BlurInput[j]);
                        boxMax      = max(boxMax, s_BlurInput[j]);
                        historyMin  = min(historyMin, s_BlurHistory[j]);
                        historyMax  = max(historyMax, s_BlurHistory[j]);
                    }
                }
                s_LerpClamped[i] = clamp(s_BlurHistory[b.y * kBlur + b.x], mix(boxMin, historyMin, relaxation),
                                         mix(boxMax, historyMax, relaxation));
            }
            barrier();
        #endif

            // 5. MeasureRejection's raw factors on the inner region (12x12, or 10x10 thin).
            for (int i = lane; i < kRaw * kRaw; i += kLaneCount)
            {
                const ivec2 c = ivec2(i % kRaw, i / kRaw) + kRawOffset; // in the 16x16 tile
                const ivec2 b = c - 1;                                   // in the 14x14 blurred tile

                vec3 inputMin       = PlaneA(c.y * kLoad + c.x);
                vec3 inputMax       = inputMin;
                vec3 boxMin         = s_BlurInput[b.y * kBlur + b.x];
                vec3 boxMax         = boxMin;
                vec3 totalVariation = vec3(0.0);
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const int  j       = (c.y + y) * kLoad + c.x + x;
                        const vec3 c2      = PlaneA(j);
                        const vec3 blurred = s_BlurInput[(b.y + y) * kBlur + b.x + x];
                        inputMin           = min(inputMin, c2);
                        inputMax           = max(inputMax, c2);
                        boxMin             = min(boxMin, blurred);
                        boxMax             = max(boxMax, blurred);
                        totalVariation += (x == 0 ? 1.0 : 0.5) * (y == 0 ? 1.0 : 0.5) * PlaneB(j);
                    }
                }
        #if TSR_THIN_GEOMETRY
                // UE :549-556: a relaxed pixel's box is the 3x3 box of the lerp-clamped history.
                if (!resurrected && ThinGeometryRelaxationAt(origin + c) > 0.0)
                {
                    const ivec2 l = c - 2; // in the 12x12 lerp-clamped tile
                    boxMin        = s_LerpClamped[l.y * kLerpClamp + l.x];
                    boxMax        = boxMin;
                    for (int y = -1; y <= 1; ++y)
                    {
                        for (int x = -1; x <= 1; ++x)
                        {
                            const vec3 clampedHistory = s_LerpClamped[(l.y + y) * kLerpClamp + l.x + x];
                            boxMin                    = min(boxMin, clampedHistory);
                            boxMax                    = max(boxMax, clampedHistory);
                        }
                    }
                }
        #endif
                // :516-520 the clamp error: the quantization, Blur3x3 of the total variation, InputC2's box size.
                const vec3 inputBoxSize = inputMax - inputMin;
                const vec3 quantization = vec3(kQuantizationError);
                vec3       clampError   = max(quantization, totalVariation * kFilteringWeight);
                clampError              = max(clampError, inputBoxSize * (kFilteringWeight * 0.25));
                clampError              = clampError + quantization;
                const vec3 filteredInput   = s_BlurInput[b.y * kBlur + b.x];
                const vec3 filteredHistory = s_BlurHistory[b.y * kBlur + b.x];
                boxMin -= clampError;
                boxMax += clampError;

                vec3        clamped     = clamp(filteredHistory, boxMin, boxMax);
                vec3        boxSize     = inputBoxSize * kFilteringWeight + quantization * (2.0 * kFilteringWeight);
                const float moireError  = withMoire ? s_MoireError[i] : 0.0;
                if (moireError > 0.0)
                {
                    const vec3 moireSize = vec3(kMoireLumaToChannel * moireError);
                    clamped = clamp(filteredHistory, min(boxMin, boxMax - moireSize), max(boxMax, boxMin + moireSize));
                    const vec3  energy   = abs(clamped - filteredHistory);
                    const float sum      = energy.r + energy.g + energy.b;
                    const vec3  amount   = sum > 0.0 ? energy / sum : vec3(0.0);
                    boxSize              = max(boxSize, amount * (kFilteringWeight * 3.0 * moireError));
                }

                const vec3 delta     = max(abs(filteredInput - filteredHistory), boxSize);
                const vec3 rawEnergy = abs(clamped - filteredHistory);
                const vec3 rawFactor = clamp(1.0 - rawEnergy / delta, 0.0, 1.0);
                s_Raw[i]   = vec4(rawEnergy, min(rawFactor.r, min(rawFactor.g, rawFactor.b)));
                s_Delta[i] = delta;
            }
            barrier();

            // 6. Median3x3 of (energy, rejection) on the median region (10x10, or 8x8 thin).
            for (int i = lane; i < kMedian * kMedian; i += kLaneCount)
            {
                const ivec2 c = ivec2(i % kMedian, i / kMedian) + 1; // in the raw tile
                vec4        taps[9];
                for (int t = 0; t < 9; ++t)
                    taps[t] = s_Raw[(c.y + t / 3 - 1) * kRaw + c.x + t % 3 - 1];
                s_Median[i] = Median9(taps);
            }
            barrier();

            // 7. UE MaxRGBMinA3x3: the largest clamped energy and the smallest rejection of the 3x3.
            const ivec2 m              = tileLocal + 1; // in the median tile
            vec3        filteredEnergy = vec3(0.0);
            clampBlend                 = 1.0;
            for (int y = -1; y <= 1; ++y)
            {
                for (int x = -1; x <= 1; ++x)
                {
                    const vec4 median = s_Median[(m.y + y) * kMedian + m.x + x];
                    filteredEnergy    = max(filteredEnergy, median.rgb);
                    clampBlend        = min(clampBlend, median.a);
                }
            }
            const ivec2 r              = tileLocal + 2; // in the raw tile
            const vec3  filteredFactor = clamp(1.0 - filteredEnergy / s_Delta[r.y * kRaw + r.x], 0.0, 1.0);
            blendFinal                 = min(filteredFactor.r, min(filteredFactor.g, filteredFactor.b));
            // The tiles are reused by the next measure.
            barrier();
        }

        // UE IsResurrectedFrameCloserThanPreviousFrame's per-pixel term: how much closer the resurrected guide is
        // to the input than the reprojected one, summed over the channels, in the shading-measurement space.
        float MatchDiff(int j)
        {
            const vec3 shadingInput = GCSToSMCS(s_Input[j]);
            return dot(abs(shadingInput - GCSToSMCS(s_History[j])) - abs(shadingInput - GCSToSMCS(s_Resurrected[j])),
                       vec3(1.0));
        }

        void main()
        {
            const ivec2 local               = ivec2(gl_LocalInvocationID.xy);
            const int   lane                = local.y * kLanes + local.x;
            const ivec2 origin              = ivec2(gl_WorkGroupID.xy) * kTile - kApron;
            const float exposure            = TsrExposure(ExposureTexture, PointClampSampler);
            // A lane past the output tile (thin geometry: 6x6 of 8x8) loads and filters, and writes nothing.
            const bool  ownsPixel           = all(lessThan(local, ivec2(kTile)));
            const ivec2 tileLocal           = min(local, ivec2(kTile - 1));
            const ivec2 pixel               = ivec2(gl_WorkGroupID.xy) * kTile + tileLocal;
            const bool  inside              = ownsPixel && all(lessThan(pixel, ivec2(RenderSize)));
            const bool  resurrectionEnabled = ResurrectionEnabled > 0.5;

            // 1. The input, the reprojected guide and the resurrected one of the 16x16 tile, in the guide space.
            for (int i = lane; i < kLoad * kLoad; i += kLaneCount)
            {
                const ivec2 p    = TsrClampRender(origin + ivec2(i % kLoad, i / kLoad));
                s_Input[i]       = LinearToGCS(max(texelFetch(SceneColorTexture, p, 0).rgb, vec3(0.0)) * exposure);
                s_History[i]     = texelFetch(ReprojectedGuideTexture, p, 0).rgb;
                s_Resurrected[i] = resurrectionEnabled ? texelFetch(ResurrectedGuideTexture, p, 0).rgb : vec3(0.0);
            }
            if (lane == 0)
                s_WantResurrection = 0u;
            barrier();

            // 2. UE TotalMatchDiff = Sum3x3(MatchDiff), on the region around the tile the closer-test's Sum3x3 reads.
            if (resurrectionEnabled)
            {
                for (int i = lane; i < kMatch * kMatch; i += kLaneCount)
                {
                    const ivec2 c   = ivec2(i % kMatch, i / kMatch) + kApron - 1; // in the 16x16 tile
                    float       sum = 0.0;
                    for (int y = -1; y <= 1; ++y)
                        for (int x = -1; x <= 1; ++x)
                            sum += MatchDiff((c.y + y) * kLoad + c.x + x);
                    s_MatchSum[i] = sum;
                }
                barrier();
            }

            // 3. The flickering history and its moire error (UE RejectShadingCS :470-537). Off, the history is reset
            // and the moire error is 0. EnableFlickeringHeuristic is uniform, so are the barriers.
            if (EnableFlickeringHeuristic > 0.5)
            {
                ComputeMoireErrorTile(lane, origin);
            }
            else
            {
                for (int i = lane; i < kRaw * kRaw; i += kLaneCount)
                    s_MoireError[i] = 0.0;
                if (inside)
                    imageStore(MoireOutTexture, pixel, kAntiFlickerResetHistory);
                barrier();
            }

            // 4. The rejection of the reprojected guide.
            float blendFinal;
            float clampBlend;
            MeasureRejectionTile(tileLocal, lane, origin, false, true, blendFinal, clampBlend);

            const ivec2 clampedPixel = TsrClampRender(pixel);
            const bool  valid        = texelFetch(ReprojectedGuideTexture, clampedPixel, 0).a > 0.5;

            // 5. History resurrection (UE :716-790). ResurrectionEnabled is uniform, so are the barriers below.
            bool resurrect = false;
            if (resurrectionEnabled)
            {
                const ivec2 m      = tileLocal + 1; // in the match-sum tile
                float       closer = 0.0;
                for (int y = -1; y <= 1; ++y)
                    for (int x = -1; x <= 1; ++x)
                        closer += s_MatchSum[(m.y + y) * kMatch + m.x + x] > 0.05 * 3.0 * 9.0 ? 1.0 : 0.0;
                const bool onScreen             = texelFetch(ResurrectedGuideTexture, clampedPixel, 0).a > 0.5;
                const bool resurrectionIsCloser = closer > 4.0 && onScreen && inside;
                if (resurrectionIsCloser && blendFinal < 0.5)
                    atomicOr(s_WantResurrection, 1u);
                barrier();

                // The same shared value in every lane: the branch (and the measure's barriers) is group-uniform.
                if (s_WantResurrection != 0u)
                {
                    float resurrectionBlendFinal;
                    float resurrectionClampBlend;
                    MeasureRejectionTile(tileLocal, lane, origin, true, false, resurrectionBlendFinal,
                                         resurrectionClampBlend);
                    resurrect = resurrectionIsCloser && (resurrectionBlendFinal - blendFinal) > 0.1;
                    if (resurrect)
                    {
                        blendFinal = resurrectionBlendFinal;
                        clampBlend = resurrectionClampBlend;
                    }
                }
            }

            if (!inside)
                return;

            const uint bits   = (valid ? kRejectionNotDisoccluded : 0u) | (resurrect ? kRejectionResurrected : 0u);
            const bool usable = valid || resurrect;
            imageStore(HistoryRejectionTexture, pixel,
                       usable ? vec4(blendFinal, clampBlend, 1.0 - blendFinal, float(bits) / 255.0)
                              : vec4(0.0, 0.0, 1.0, float(bits) / 255.0));

            const vec3 current = s_Input[(tileLocal.y + kApron) * kLoad + tileLocal.x + kApron];
            imageStore(GuideOutTexture, pixel, vec4(current, 1.0));

            // The spatial anti-aliaser's input: UE ComputeSpatialAntiAliaserLumaLDR (luma of the pre-exposed colour,
            // l / (0.5 + l)), IsAliasingVisible (the 3x3 input box in the shading-measurement space) and
            // ShouldSpatialAntiAlias.
            {
                const vec3  aaLumaWeights = vec3(0.299, 0.587, 0.114);
                const float linearLuma    = dot(GCSToLinear(current), aaLumaWeights);
                const float ldrLuma       = linearLuma / (0.5 + linearLuma);
                vec3        boxMin        = GCSToSMCS(current);
                vec3        boxMax        = boxMin;
                for (int y = -1; y <= 1; ++y)
                {
                    for (int x = -1; x <= 1; ++x)
                    {
                        const vec3 c =
                             GCSToSMCS(s_Input[(tileLocal.y + kApron + y) * kLoad + tileLocal.x + kApron + x]);
                        boxMin       = min(boxMin, c);
                        boxMax       = max(boxMax, c);
                    }
                }
                const bool aliasingIsVisible = dot(boxMax - boxMin, aaLumaWeights) > 0.05;
                const bool spatialAntiAlias  = aliasingIsVisible && (blendFinal < 0.25 || (!valid && !resurrect));
                imageStore(AntiAliasInputTexture, pixel, vec4(ldrLuma, spatialAntiAlias ? 1.0 : 0.0, 0.0, 0.0));
            }
        }
    }
}
