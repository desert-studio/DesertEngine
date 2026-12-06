// DesertAsset {"Kind":"Shader","Guid":"b33d429efe8d4b8da540c2b3f32826f4","Versions":{"SHDR":1},"Dependencies":[]}
Shader "TemporalAA"
{
    Compute
    {
        // TAA1-B / TAA-FINISH. The temporal resolve of TAA (same extent) and TAAU (OutputExtent > RenderExtent),
        // ported from UE 5.8 Engine/Shaders/Private/TemporalAA.usf (FilterCurrentFrameInputSamples :1520-1693,
        // ComputeSampleWeigth / ComputePixelWeigth :1463-1512, the blend amount :2196-2320), adapted: one compute
        // pass, YCoCg variance clip instead of UE's min/max, the responsive mask a colour target instead of a
        // stencil bit (our depth has none). One invocation per OUTPUT pixel:
        //   1. the output pixel's centre in the JITTERED render image (PPCo) and the render pixel K holding it;
        //   2. the closest depth of K's 3x3 picks the velocity texel (UE's velocity dilation); a pixel nothing
        //      wrote velocity for (velocity 0 and depth 0: reversed-Z far plane, the sky) is reprojected through
        //      the camera (unjittered inverse view-projection, previous view-projection);
        //   3. the CURRENT frame filtered from K's 3x3: each sample weighted by its distance to PPCo (UE's
        //      1 - 1.9x^2 + 0.905x^4 kernel, one output pixel wide, widened when the history is missing or the
        //      pixel moves, never wider than one render pixel) and by its HdrWeight. Under TAAU the output
        //      pixel's own temporal weight is the same kernel at its distance to the nearest sample, times u2
        //      (UE ComputePixelWeigth): an output pixel no sample landed near this frame keeps its history (that
        //      IS the reconstruction);
        //   4. history at uv - velocity * (0.5, -0.5) (View/Velocity.hpp), rejected against K's neighbourhood
        //      (TAA_QUALITY below; under TAAU UE's sample-distance / plus+diagonal min/max clamp, Catmull-Rom
        //      fetch at every quality); on thin geometry (foliage), still or moving, the box's luma widened to the
        //      anti-flicker envelope (Common/TemporalAntiFlicker.glslh, a second history beside the colour); off
        //      screen or no valid history: the filtered current alone;
        //   5. blend: UE r.TemporalAA.CurrentFrameWeight 4 %, raised toward 20 % with the output-pixel motion
        //      (1/40 px) and toward UE's responsive 1/4 by the responsive-AA mask (translucency that writes no
        //      velocity of its own: glass, particles); in a tonemapped weight space so a bright sample cannot
        //      dominate the average (UE HdrWeight);
        //   6. convergence at rest (THE STILL HISTORY below): a pixel that has stood still with its history kept
        //      for N frames takes 1 / (N + 1) of the current frame once that is below the 4 %, N up to
        //      kMaxStillFrames, so the jitter stops showing in a frame at rest (UE TSRUpdateHistory.usf
        //      :1110-1168: the current contribution over the history's accumulated validity);
        //   7. THE CYCLE (TAA-CYCLE): the jitter and every per-frame noise repeat together every CycleLength frames,
        //      so a pixel AT REST through a whole cycle (Common/TemporalAntiFlicker.glslh AntiFlickerCycleRest)
        //      closes it into the exact mean of one sample sequence, which stands as its history and output until
        //      the next cycle closes; motion, a shading change or the first cycle take steps 4-6. Whether a
        //      shading change left rest is judged against the box's travel over the closed cycle, stored in a
        //      fourth history (THE STORED TRAVEL), never against this frame's box alone.
        // Writes the same value to HistoryOutTexture (next frame's history) and ResolvedColorTexture (the post chain's input; the
        // overlays draw into that one, never into the history).
        //
        // TAA_QUALITY is a shader variant, set by the C++ for every pipeline (TemporalAA::PipelineFor):
        //   0 Low    — 5-tap cross min/max clamp, bilinear history fetch;
        //   1 Medium — 3x3 YCoCg variance clip, bilinear history fetch;
        //   2 High   — 3x3 YCoCg variance clip, 5-tap Catmull-Rom history fetch, dynamic anti-ghosting (the
        //              history's alpha = "a moving object covered this pixel", UE AA_DYNAMIC_ANTIGHOST).
        // The program compiled with no define (the shader census, the default variant) is Medium.
        #ifndef TAA_QUALITY
        #define TAA_QUALITY 1
        #endif

        LocalSize(8, 8, 1);

        #include <Common/ReconstructPosition.glslh>
        #include <Common/Velocity.glslh>

        // Shared sampler states (UE's shared samplers): every input below is a separate texture read through one
        // of these, bound once by the pass; a same-name macro after each texture keeps the sampled form.
        Uniform(9) sampler LinearClampSampler;
        Uniform(10) sampler PointClampSampler;
        Uniform(0) texture2D SceneColorTexture; // linear HDR, RenderExtent, jittered (texel fetches only)
        #define SceneColorTexture sampler2D(SceneColorTexture, LinearClampSampler)
        Uniform(1) texture2D SceneDepthTexture; // reversed-Z device depth, RenderExtent
        #define SceneDepthTexture sampler2D(SceneDepthTexture, PointClampSampler)
        Uniform(2) texture2D VelocityTexture;   // NDC current - previous, RenderExtent
        #define VelocityTexture sampler2D(VelocityTexture, PointClampSampler)
        Uniform(4) texture2D PreviousResolvedColorTexture;    // previous resolve, this pass's extent
        #define PreviousResolvedColorTexture sampler2D(PreviousResolvedColorTexture, LinearClampSampler)
        layout(binding = 5, rgba16f) restrict writeonly uniform image2D HistoryOutTexture;
        layout(binding = 6, rgba16f) restrict writeonly uniform image2D ResolvedColorTexture;

        // The C++ side is Graphic::TemporalAAParams (View/TemporalAA.hpp), offsets pinned by static_asserts.
        #include <Generated/Post/TemporalAAParams.glslh>
        layout(std430, binding = 7) readonly buffer TemporalAABuffer { DESERT_TemporalAAParams_MEMBERS };
        Uniform(8) texture2D ResponsiveAaTexture; // R8 coverage of responsive translucency, RenderExtent
        #define ResponsiveAaTexture sampler2D(ResponsiveAaTexture, PointClampSampler)
        // GRASS-STABLE: the anti-flicker relaxation of the history clamp on thin geometry (Common/TemporalAntiFlicker.glslh,
        // THE LUMA ENVELOPE). The material class of each render pixel (0 none, 0.5 a regular surface, 1 foliage).
        Uniform(11) texture2D ThinGeometryCoverageTexture; // RenderExtent
        #define ThinGeometryCoverageTexture sampler2D(ThinGeometryCoverageTexture, PointClampSampler)
        // The envelope history (x, y min / max of the YCoCg luma box over the last closed cycle, z, w over the open
        // one; linear and pre-exposed as the colour history), this pass's extent: read at the reprojected texel,
        // written for the next frame.
        Uniform(12) texture2D PreviousFlickerEnvelopeTexture;
        #define PreviousFlickerEnvelopeTexture sampler2D(PreviousFlickerEnvelopeTexture, PointClampSampler)
        layout(binding = 13, rgba16f) restrict writeonly uniform image2D FlickerEnvelopeOutTexture;
        // TAA-CYCLE: the cycle accumulator (rgb the sum of weight x filtered over the open cycle, a the sum of the
        // weights, a < 0 the cycle was broken; pre-exposed as the colour history), this pass's extent.
        Uniform(14) texture2D PreviousCycleAccumTexture;
        #define PreviousCycleAccumTexture sampler2D(PreviousCycleAccumTexture, PointClampSampler)
        layout(binding = 15, rgba16f) restrict writeonly uniform image2D CycleAccumOutTexture;
        // GRASS-ZERO: the travel history (Common/TemporalAntiFlicker.glslh THE STORED TRAVEL: x the closed cycle's
        // travel of the luma box, y the open cycle's so far; linear and pre-exposed as the envelope), this pass's
        // extent: read at the reprojected texel, written for the next frame.
        Uniform(16) texture2D PreviousCycleTravelTexture;
        #define PreviousCycleTravelTexture sampler2D(PreviousCycleTravelTexture, PointClampSampler)
        layout(binding = 17, rg16f) restrict writeonly uniform image2D CycleTravelOutTexture;

        #include <Common/TemporalAntiFlicker.glslh>
        #include <Common/ThinGeometryCoverage.glslh>


        const float kCurrentWeight       = 0.04;  // UE r.TemporalAA.CurrentFrameWeight
        const float kMovingCurrentWeight = 0.2;   // UE: lerp(BlendFinal, 0.2, saturate(Velocity / 40))
        const float kMovingPixels        = 40.0;
        const bool  kCompensatedHistory  = true;
        const float kResponsiveWeight    = 0.25;  // UE: "Responsive forces 1/4 of new frame."
        const float kClipGamma           = 1.25;
        // THE STILL HISTORY. The jittered current frame differs from the history every frame (another sub-pixel
        // sample of every texture and edge), so a frame at rest never stands: measured on a meadow at rest, 95 %
        // of the output pixels changed every frame (GRASS-STILL-KO: 1.0 / 255 mean with every stochastic pass
        // off, 0.001 with the jitter off). The history therefore counts the frames it has converged over (the
        // history's alpha, with the dynamic flag as its sign) and, past 1 / kCurrentWeight frames, the current
        // frame's share is the running mean's 1 / (N + 1), in the tonemapped weights of step 5 (UE TSR weighs the
        // current contribution against the history's validity the same way). The count multiplies by the
        // stillness of the pixel (AntiFlickerStillness: a moving pixel is back at the 4 % of UE's TAA), by what the
        // responsive mask leaves, by the share of the history the rejection box kept (UE MeasureRejection: the
        // clamped energy over max(|input - history|, box size)) and by the share of this frame's luma range the
        // pixel has shown over the last cycles (the anti-flicker envelope before this frame: a range it has
        // not shown is a shading change, not the jitter). kMaxStillFrames is the ceiling of UE's
        // r.TSR.History.SampleCount: a change inside those ranges reaches a still pixel within that many frames.
        // The ceiling of the count, 128: a camera pan keeps the history valid, and the jittered current frame's
        // share is what leaks the jitter into the moving picture (MOTION-K0: the meadow under a 0.4 px/frame pan
        // wobbled with the Halton phase at a 1 / 33 share, 0.067 px; 0.012 with the jitter frozen).
        const float kMaxStillFrames = 128.0;
        // THE CONVERGED BOX. A pixel off object motion whose history has converged over kWidenFrames frames
        // clips against its box widened up to kConvergedBoxScale times: the 3x3 box of one jittered frame moves
        // with the jitter's sample of every sub-pixel blade, and a converged history clipped to it carries that
        // phase forward (MOTION-K0: 0.035 px with the box as it is, 0.020 widened 4x, 0.015 with no clip). A
        // real change still collapses it: the clamped energy drops the count (step 6), and the next frame clips
        // against the frame's own box again.
        const float kConvergedBoxScale = 4.0;
        const float kWidenFrames       = 32.0;
        // THE CYCLE (step 7; its hold, accumulation and close are Common/TemporalAntiFlicker.glslh THE CYCLE
        // ACCUMULATOR, shared with TSR). The history alpha's magnitude kClosedCycle + 1 marks a history that IS a
        // closed cycle's mean (above every still-frame count + 1); a pixel at rest holds it.
        const float kClosedCycle = kMaxStillFrames + 1.0;

        // UE ComputeSampleWeigth / ComputePixelWeigth: 1 - 1.9 x^2 + 0.905 x^4 of x^2 = saturate(u2 * d.d), d in
        // render pixels, u2 = (upscale * filter scale)^2. Never negative (0.005 at x^2 = 1).
        float KernelWeight(vec2 d, float u2)
        {
            const float x2 = clamp(u2 * dot(d, d), 0.0, 1.0);
            return (0.905 * x2 - 1.9) * x2 + 1.0;
        }

        float Luma(vec3 c)
        {
            return dot(c, vec3(0.2126, 0.7152, 0.0722));
        }

        vec3 RGBToYCoCg(vec3 c)
        {
            return vec3(dot(c, vec3(0.25, 0.5, 0.25)), dot(c, vec3(0.5, 0.0, -0.5)), dot(c, vec3(-0.25, 0.5, -0.25)));
        }

        vec3 YCoCgToRGB(vec3 c)
        {
            return vec3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
        }

        // The tonemapped weight of a sample (UE HdrWeight), on the pre-exposed colour times the constant
        // WeightExposure (UE TSR HdrWeightY, Exposure = 1). Never the adapted luminance: the auto exposure meters
        // this pass's output, so a weight reading it would move the next cycle's closed mean with this one's.
        float HdrWeight(vec3 c, float exposure)
        {
            return 1.0 / (1.0 + Luma(c) * exposure);
        }

        // Whether render pixel p shows an object that moves on its own (UE: the velocity texture's "dynamic"
        // encoding, written only by primitives that moved, TemporalAA.usf AA_DYNAMIC_ANTIGHOST). Our geometry writes
        // velocity for every surface (motion blur and the reprojection want the foliage wind's motion too), so the
        // object's own motion is not the velocity but its OBJECT-MOTION FLAG, the velocity's w (Common/Velocity.glslh
        // DesertVelocity; each vertex stage sets v_Surface.ObjectMoved: Vertex_Static the transform changed,
        // Vertex_Instanced the instance moved, Vertex_Skinned the skeleton, particles always, the wind and the grass
        // blades never). A crown swaying in the wind is therefore not dynamic, so the static pixels around its leaves
        // keep their history (FOLIAGE-WIND-POP: the leaf edge flickered as the anti-ghost dropped it every frame). The
        // sky (cleared to 0) never moves on its own.
        bool IsDynamicPixel(ivec2 p)
        {
            p = clamp(p, ivec2(0), ivec2(RenderSize) - 1);
            return texelFetch(VelocityTexture, p, 0).w > 0.5;
        }

        vec3 FetchRender(ivec2 p)
        {
            return texelFetch(SceneColorTexture, clamp(p, ivec2(0), ivec2(RenderSize) - 1), 0).rgb;
        }

        // 5-tap Catmull-Rom (the 4x4 kernel folded onto bilinear taps, corners dropped). TAA_QUALITY 2, and every
        // TAAU quality (UE MainUpsampling sets AA_BICUBIC at every quality: a bilinear history fetch re-blurs the
        // upscaled history every frame it moves).
        vec3 SampleHistoryCatmullRom(vec2 uv)
        {
            const vec2 size     = vec2(textureSize(PreviousResolvedColorTexture, 0));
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

            vec3 sum = textureLod(PreviousResolvedColorTexture, vec2(tex12.x, tex0.y), 0.0).rgb * (w12.x * w0.y);
            sum += textureLod(PreviousResolvedColorTexture, vec2(tex0.x, tex12.y), 0.0).rgb * (w0.x * w12.y);
            sum += textureLod(PreviousResolvedColorTexture, tex12, 0.0).rgb * (w12.x * w12.y);
            sum += textureLod(PreviousResolvedColorTexture, vec2(tex3.x, tex12.y), 0.0).rgb * (w3.x * w12.y);
            sum += textureLod(PreviousResolvedColorTexture, vec2(tex12.x, tex3.y), 0.0).rgb * (w12.x * w3.y);
            const float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
            return max(sum / weight, vec3(0.0));
        }

        // Catmull-Rom weights of the 4 texels around a fraction f (offsets -1..2).
        void CatmullRomWeights1D(float f, out float c[4])
        {
            c[0] = f * (-0.5 + f * (1.0 - 0.5 * f));
            c[1] = 1.0 + f * f * (-2.5 + 1.5 * f);
            c[2] = f * (0.5 + f * (2.0 - 1.5 * f));
            c[3] = f * f * (-0.5 + 0.5 * f);
        }

        // The resampling kernel with its own loss compensated (BFECC, Dupont & Liu 2003): reprojecting history
        // every frame multiplies it by the kernel's response H; this kernel is H (3 - |H|^2) / 2, whose gain never
        // exceeds 1 (stable in the feedback loop) and is 1 - O((1 - H)^2) where H is near 1. 1D taps offsets -4..5.
        void CompensatedWeights1D(float f, out float w[10])
        {
            float c[4];
            CatmullRomWeights1D(f, c);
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

        vec3 SampleHistoryCompensated(vec2 uv)
        {
            const ivec2 isize    = textureSize(PreviousResolvedColorTexture, 0);
            const vec2  position = uv * vec2(isize);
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
                    row += texelFetch(PreviousResolvedColorTexture, clamp(origin + ivec2(x, y), ivec2(0), isize - 1), 0).rgb * wx[x];
                sum += row * wy[y];
            }
            return max(sum / (sx * sy), vec3(0.0));
        }

        vec3 SampleHistory(vec2 uv, bool upsample)
        {
            if (kCompensatedHistory)
                return SampleHistoryCompensated(uv);
        #if TAA_QUALITY >= 2
            return SampleHistoryCatmullRom(uv);
        #else
            return upsample ? SampleHistoryCatmullRom(uv) : textureLod(PreviousResolvedColorTexture, uv, 0.0).rgb;
        #endif
        }

        // Pulls @p history toward @p center until it lies inside the box of half-size @p extents (clip, not clamp:
        // the hue of the history survives).
        vec3 ClipToBox(vec3 history, vec3 center, vec3 extents)
        {
            const vec3  d    = history - center;
            const vec3  unit = abs(d / max(extents, vec3(1e-5)));
            const float m    = max(unit.x, max(unit.y, unit.z));
            return m > 1.0 ? center + d / m : history;
        }

        void main()
        {
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            if (any(greaterThanEqual(pixel, ivec2(OutputSize))))
                return;

            const vec2  uv          = (vec2(pixel) + 0.5) / OutputSize;
            const ivec2 renderLimit = ivec2(RenderSize) - 1;

            // 1. The output pixel's centre in the jittered render image: the scene at output uv sits at
            // uv + jitter there. K is the render pixel holding it, dKO the offset from K's centre (UE PPCo / PPCk).
            const vec2  ppco        = uv * RenderSize + JitterUv * RenderSize;
            const ivec2 renderPixel = clamp(ivec2(floor(ppco)), ivec2(0), renderLimit);
            const vec2  dKO         = ppco - (vec2(renderPixel) + 0.5);
            const float upscale     = OutputSize.x / RenderSize.x; // 1 for TAA, 2 for TAAU at 50 %
            const bool  upsample    = upscale > 1.001;

            // 2. Velocity of the closest surface of the 3x3 (reversed-Z: the largest depth is the closest).
            float closestDepth = -1.0;
            ivec2 closestPixel = renderPixel;
            for (int y = -1; y <= 1; ++y)
            {
                for (int x = -1; x <= 1; ++x)
                {
                    const ivec2 p = clamp(renderPixel + ivec2(x, y), ivec2(0), renderLimit);
                    const float d = texelFetch(SceneDepthTexture, p, 0).r;
                    if (d > closestDepth)
                    {
                        closestDepth = d;
                        closestPixel = p;
                    }
                }
            }
            vec2 velocity = texelFetch(VelocityTexture, closestPixel, 0).xy;

            // The sky: nothing wrote velocity; reproject the view direction (a point at infinity, w = 0 kept
            // homogeneous, so the far plane needs no finite distance).
            if (velocity == vec2(0.0) && closestDepth <= 0.0)
                velocity = DesertCameraVelocityAtInfinity(ScreenUVToNdc(uv), PreviousViewProjection * InverseViewProjection);
            // The motion in OUTPUT pixels (NDC spans two uv units).
            const float velocityPixels = length(velocity * 0.5 * OutputSize);

            const vec2 historyUv     = uv - velocity * vec2(0.5, -0.5);
            const bool onScreen      = all(greaterThanEqual(historyUv, vec2(0.0))) && all(lessThanEqual(historyUv, vec2(1.0)));
            bool ignoreHistory = HistoryValid < 0.5 || !onScreen;
            // The ONE history texel the reprojection lands in (the anti-ghost flag and the envelope: neither blends).
            const ivec2 historyTexel = clamp(ivec2(historyUv * vec2(textureSize(PreviousResolvedColorTexture, 0))),
                                             ivec2(0), textureSize(PreviousResolvedColorTexture, 0) - 1);
            // That texel of the colour history: its alpha (the anti-ghost sign, the still-frame count or the CLOSED
            // mark) and, for a pixel at rest on a closed cycle, the colour it holds.
            const vec4  historyAtTexel = texelFetch(PreviousResolvedColorTexture, historyTexel, 0);

            // Dynamic anti-ghosting (UE AA_DYNAMIC_ANTIGHOST, TemporalAA.usf :2175-2190, :2336-2337; High). The
            // history's alpha says whether a MOVING object covered that pixel when it was resolved. A pixel whose
            // plus of K is all static now, but whose history was dynamic, is the trail a moving object leaves behind
            // (the wall it uncovers keeps the object's colour wherever the neighbourhood clamp lets it through):
            // drop that history. The flag is written for K (UE Dynamic4) as the SIGN of the history's alpha: negative
            // = dynamic; the magnitude is the still-frame count + 1 (THE STILL HISTORY), never 0.
        #if TAA_QUALITY >= 2
            const bool dynamicK   = IsDynamicPixel(renderPixel);
            const bool dynamicAny = dynamicK || IsDynamicPixel(renderPixel + ivec2(0, -1)) ||
                                    IsDynamicPixel(renderPixel + ivec2(-1, 0)) ||
                                    IsDynamicPixel(renderPixel + ivec2(1, 0)) || IsDynamicPixel(renderPixel + ivec2(0, 1));
            // The flag of the ONE history texel the reprojection lands in, never a bilinear blend of four: a blend
            // is above 0 wherever ANY of four texels was dynamic, which dropped the history of every static pixel
            // bordering a swaying leaf or blade every frame -- that edge then showed the jittered, aliased current
            // frame alone and blinked (FOLIAGE-WIND-POP: half the frame-to-frame flicker of a windy field).
            if (!ignoreHistory && !dynamicAny && historyAtTexel.a < 0.0)
                ignoreHistory = true;
            const float historySign = dynamicK ? -1.0 : 1.0;
        #else
            const float historySign = 1.0;
        #endif

            // The weights' exposure is a constant (TemporalAALayout.hpp WeightExposure): the cycle's weights, its
            // held mean and its accumulator depend on the adapted luminance only through the power-of-two
            // PreExposure, whose history rescale is exact.
            const float exposure = WeightExposure;

            // 3. The filtered current frame and the neighbourhood statistics of K's 3x3. The filter scale (UE
            // InvFilterScaleFactor, TemporalAA.usf :2203-2220): 1, 0 without history (as wide as the kernel goes),
            // LOWERED by the motion — a lower scale is a WIDER kernel, UE "blur input according to input pixel
            // velocity to reduce blocky filtering caused by narrow filter on low screen percentage" — and never below
            // the screen percentage (the input is not blurred more than its own resolution). At 1x it is a no-op.
            const float screenPercentage = 1.0 / upscale;
            float       filterScale      = ignoreHistory ? 0.0 : 1.0;
            filterScale                  = max(filterScale - velocityPixels * upscale * 0.1, screenPercentage);
            const float u2               = upscale * upscale * filterScale * filterScale;

            vec3  filteredSum    = vec3(0.0);
            float filteredWeight = 0.0;
            vec3  m1             = vec3(0.0);
            vec3  m2             = vec3(0.0);
            vec3  lo             = vec3(1e30);
            vec3  hi             = vec3(-1e30);
            // TAAU history box (UE ComputeNeighborhoodBoundingbox under AA_UPSAMPLE): only the samples NEAR the
            // output pixel bound its history. K's whole 3x3 spans six output pixels at 50 %, so on a one-texel
            // window frame it holds both the frame and the wall behind it and lets any history through: every
            // output pixel keeps whatever the reprojection last smeared into it, the zipper on thin vertical edges
            // under horizontal motion. High: UE HISTORY_CLAMPING_BOX_SAMPLE_DISTANCE (the samples within
            // lerp(1.51, 1.3, upscale - 1) render pixels of PPCo, K always); Low/Medium: UE MIN_MAX with
            // AA_SAMPLES 6 (the plus and the diagonal toward PPCo). A clamp, as UE's (AA_CLIP 0).
            vec3        upLo          = vec3(1e30);
            vec3        upHi          = vec3(-1e30);
            const float distThreshold = mix(1.51, 1.3, clamp(upscale - 1.0, 0.0, 1.0));
            const ivec2 fifthOffset   = ivec2(dKO.x < 0.0 ? -1 : 1, dKO.y < 0.0 ? -1 : 1);
            // The thin-geometry class of K's 3x3: the ground beside a blade flickers with the blade's sub-pixel
            // coverage under the jitter, so the neighbourhood decides (UE TSRDetectThinGeometry looks at the 3x3).
            float thinCoverage = 0.0;
            for (int y = -1; y <= 1; ++y)
            {
                for (int x = -1; x <= 1; ++x)
                {
                    thinCoverage = max(thinCoverage, texelFetch(ThinGeometryCoverageTexture,
                                                                clamp(renderPixel + ivec2(x, y), ivec2(0), renderLimit), 0).r);
                    const vec3  c = max(FetchRender(renderPixel + ivec2(x, y)), vec3(0.0));
                    const float w = KernelWeight(vec2(x, y) - dKO, u2) * HdrWeight(c, exposure);
                    filteredSum += c * w;
                    filteredWeight += w;

                    const vec3 s = RGBToYCoCg(c);
                    m1 += s;
                    m2 += s * s;
                    if (abs(x) + abs(y) <= 1) // the 5-tap cross of TAA_QUALITY 0
                    {
                        lo = min(lo, s);
                        hi = max(hi, s);
                    }
                    const vec2 dPP = vec2(x, y) - dKO;
        #if TAA_QUALITY >= 2
                    const bool inUpsampleBox = (x == 0 && y == 0) || dot(dPP, dPP) < distThreshold * distThreshold;
        #else
                    const bool inUpsampleBox = abs(x) + abs(y) <= 1 || ivec2(x, y) == fifthOffset;
        #endif
                    if (inUpsampleBox)
                    {
                        upLo = min(upLo, s);
                        upHi = max(upHi, s);
                    }
                }
            }
            const vec3 filtered = filteredWeight > 1e-6 ? filteredSum / filteredWeight
                                                        : max(FetchRender(renderPixel), vec3(0.0));
            // Under TAAU the output pixel's own weight this frame: how near the nearest sample landed, times u2
            // (UE ComputePixelWeigth: "multiply pixel weight ^ 2 by upscale factor because have only a probability
            // = screen percentage ^ 2 to return 1" — without it a TAAU pixel converges upscale^2 times slower than
            // TAA and the stale reprojected history dominates every moving edge).
            const float temporalWeight = upsample ? u2 * KernelWeight(dKO, u2) : 1.0;

            // 4a. The rejection box in YCoCg: under TAAU the samples near the output pixel; under TAA the 5-tap cross
            // (Low) or mean +- kClipGamma sigma of the 3x3 (Medium / High, a clip toward its centre).
        #if TAA_QUALITY == 0
            vec3 boxLo = lo;
            vec3 boxHi = hi;
        #else
            const vec3 mean  = m1 / 9.0;
            const vec3 sigma = sqrt(max(m2 / 9.0 - mean * mean, vec3(0.0)));
            vec3       boxLo = mean - kClipGamma * sigma;
            vec3       boxHi = mean + kClipGamma * sigma;
        #endif
            if (upsample)
            {
                boxLo = upLo;
                boxHi = upHi;
            }

            // 4b. The anti-flicker envelope (Common/TemporalAntiFlicker.glslh THE CYCLE ENVELOPE, UE
            // TSRRejectShading.usf :464-520, :644-720). A thin-geometry pixel's luma box widens to the envelope: a
            // blade's sub-pixel coverage changes with the jitter, the box of one frame holds only that frame's share
            // and clamped the converged history to it (the meadow at rest flickered under TAA alone, GRASS-STABLE D6;
            // a moving blade was rejected like an opaque surface, GRASS-ZERO D5). Still, to the range it showed over
            // its last closed cycle and the open one; moving, to the open cycle's alone (AntiFlickerRelaxedRange,
            // linear in the stillness, so no velocity draws an edge in the picture); scaled by UE's
            // HistoryRelaxationWeight of K's 3x3 class (DesertThinGeometryRelaxationWeight). Every pixel off foliage
            // keeps the frame's own box. The envelope and the travel reset with the colour history
            // (FlickerHistoryValid).
            const vec2  frameBox     = vec2(boxLo.x, boxHi.x);
            const float stillness    = AntiFlickerStillness(velocityPixels);
            const float relaxation   = DesertThinGeometryRelaxationWeight(thinCoverage);
            const float hold         = AntiFlickerHold(stillness, relaxation);
            const bool  keepEnvelope = !ignoreHistory && FlickerHistoryValid > 0.5;
            const vec4  prevEnvelope =
                 keepEnvelope ? texelFetch(PreviousFlickerEnvelopeTexture, historyTexel, 0) * HistoryPreExposureCorrection
                              : frameBox.xyxy;
            const vec2  prevTravel =
                 keepEnvelope ? texelFetch(PreviousCycleTravelTexture, historyTexel, 0).xy * HistoryPreExposureCorrection
                              : vec2(0.0);
            const vec2  prevRange    = AntiFlickerEnvelopeRange(prevEnvelope); // before this frame
            const vec4  envelope     = AntiFlickerCycleEnvelope(prevEnvelope, frameBox, CyclePhase);
            const vec2  travel       = AntiFlickerCycleTravel(prevTravel, prevEnvelope, frameBox, CyclePhase);
            const vec2  relaxedRange = AntiFlickerRelaxedRange(envelope, stillness);
            boxLo.x = mix(boxLo.x, relaxedRange.x, relaxation);
            boxHi.x = mix(boxHi.x, relaxedRange.y, relaxation);

            // 7a. AT REST: still for a whole cycle, not responsive, a history kept, and this frame's box within the
            // frame noise of the range of the last closed cycle (envelope.xy: the cycle that closed before this
            // frame), half that cycle's stored travel (travel.x; kAntiFlickerRestExcursion).
            const float responsive = clamp(texelFetch(ResponsiveAaTexture, renderPixel, 0).r, 0.0, 1.0);
            const bool  atRest     = !ignoreHistory && AntiFlickerCycleRest(envelope.xy, travel.x, frameBox,
                                                                            velocityPixels, CycleLength, responsive);
            const bool  closedHistory = abs(historyAtTexel.a) > kClosedCycle + 0.5;

            vec3  result       = filtered;
            float stillFrames  = 0.0; // frames the kept history has converged over at rest; 0 without history
            float historyCount = 1.0; // the history alpha's magnitude: stillFrames + 1, or kClosedCycle + 1
            if (atRest && closedHistory)
            {
                // 7b. The closed cycle's mean stands: the history as it is, no clip, no blend (the picture at rest
                // does not move until the next cycle closes).
                result       = AntiFlickerCycleHold(historyAtTexel.rgb, HistoryPreExposureCorrection);
                historyCount = kClosedCycle + 1.0;
            }
            else if (!ignoreHistory)
            {
                vec3 history = SampleHistory(historyUv, upsample) * HistoryPreExposureCorrection;
                if (any(isnan(history)) || any(isinf(history)))
                    history = filtered;

                // 4c. Neighbourhood rejection in YCoCg.
                const vec3 historyYCoCg = RGBToYCoCg(history);
                const bool objectMotion = IsDynamicPixel(closestPixel) || IsDynamicPixel(renderPixel);
                {
                    const float converged = objectMotion ? 0.0 : clamp(abs(historyAtTexel.a) / kWidenFrames, 0.0, 1.0);
                    const vec3  centre    = 0.5 * (boxLo + boxHi);
                    const vec3  halfSize  = 0.5 * (boxHi - boxLo) * mix(1.0, kConvergedBoxScale, converged);
                    boxLo = centre - halfSize;
                    boxHi = centre + halfSize;
                }
        #if TAA_QUALITY == 0
                history = YCoCgToRGB(clamp(historyYCoCg, boxLo, boxHi));
        #else
                history = upsample ? YCoCgToRGB(clamp(historyYCoCg, boxLo, boxHi))
                                   : YCoCgToRGB(ClipToBox(historyYCoCg, 0.5 * (boxLo + boxHi), 0.5 * (boxHi - boxLo)));
        #endif
                history = max(history, vec3(0.0));

                // 5. The current frame's share.
                float blend = temporalWeight * kCurrentWeight;
                blend       = mix(blend, kMovingCurrentWeight, clamp(velocityPixels / kMovingPixels, 0.0, 1.0));
                blend = mix(blend, kResponsiveWeight, responsive);

                // 6. Convergence at rest (THE STILL HISTORY). The count: last frame's (read at the one texel the
                // reprojection lands in, a count does not blend) times the share of the history the box kept, the
                // share of this frame's luma range the envelope held before it, the pixel's stillness and what the
                // responsive mask leaves. Past 1 / kCurrentWeight frames the share is the running mean's.
                const float clampedEnergy = abs(RGBToYCoCg(history).x - historyYCoCg.x);
                const float clampDelta    = max(abs(RGBToYCoCg(filtered).x - historyYCoCg.x), boxHi.x - boxLo.x);
                const float kept          = 1.0 - clamp(clampedEnergy / max(clampDelta, 1e-6), 0.0, 1.0);
                const float unseen = max(prevRange.x - frameBox.x, 0.0) + max(frameBox.y - prevRange.y, 0.0);
                const float seen   = 1.0 - clamp(unseen / max(prevRange.y - prevRange.x, 1e-6), 0.0, 1.0);
                const float prevFrames = abs(historyAtTexel.a);
                // Camera motion keeps a valid history: the count holds through a pan, and the envelope's share
                // weighs in only as the pixel stands (a pan moves every pixel to ranges it has not shown). Object
                // motion counts only as the pixel stands, as before.
                const float motionKeep = objectMotion ? seen * stillness : mix(1.0, seen, stillness);
                stillFrames  = min(prevFrames * kept * motionKeep * (1.0 - responsive), kMaxStillFrames);
                historyCount = stillFrames + 1.0;
                if (stillFrames + 1.0 > 1.0 / kCurrentWeight)
                    blend = temporalWeight / (stillFrames + 1.0);

                // Feedback in the weighted space (UE WeightedLerpFactors).
                const float wCurrent = blend * HdrWeight(filtered, exposure);
                const float wHistory = (1.0 - blend) * HdrWeight(history, exposure);
                result = (filtered * wCurrent + history * wHistory) / max(wCurrent + wHistory, 1e-6);
            }

            // 7c. The cycle accumulator: phase 0 opens it at a pixel at rest; every later frame at rest adds to an
            // unbroken one; a frame not at rest breaks it until the next phase 0. The weight is step 6's (the
            // output pixel's temporal weight x the tonemapped HdrWeight), so the closed mean is the quantity the
            // running mean converges to: no brightness step between rest and motion.
            // A frame weighs at most max(1, upscale^2) (temporalWeight's u2 <= upscale^2, HdrWeight <= 1): the
            // capacity of one cycle.
            const float cycleWeight   = temporalWeight * HdrWeight(filtered, exposure);
            const float cycleCapacity = CycleLength * max(1.0, upscale * upscale);
            const vec4  prevAccum     = atRest && CyclePhase > 0.5 && CycleHistoryValid > 0.5
                                            ? texelFetch(PreviousCycleAccumTexture, historyTexel, 0)
                                            : kAntiFlickerCycleBroken;
            vec4 cycleAccum = AntiFlickerCycleAccumulate(atRest, prevAccum, filtered, cycleWeight, CyclePhase,
                                                         CycleHistoryValid, cycleCapacity, HistoryPreExposureCorrection);
            // 7d. The last phase closes an unbroken cycle: its mean becomes the history and the output, marked
            // CLOSED. The accumulator is consumed: the next frame is phase 0 and opens a new one.
            vec3 closedMean;
            if (AntiFlickerCycleClose(cycleAccum, CyclePhase, CycleLength, closedMean))
            {
                result       = closedMean;
                historyCount = kClosedCycle + 1.0;
            }

            imageStore(HistoryOutTexture, pixel, vec4(result, historySign * historyCount));
            imageStore(ResolvedColorTexture, pixel, vec4(result, 1.0));
            imageStore(FlickerEnvelopeOutTexture, pixel, AntiFlickerEnvelopeToKeep(envelope, frameBox, hold));
            imageStore(CycleTravelOutTexture, pixel, vec4(AntiFlickerTravelToKeep(travel, hold), 0.0, 0.0));
            imageStore(CycleAccumOutTexture, pixel, cycleAccum);
        }
    }
}
