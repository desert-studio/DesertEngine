// DesertAsset {"Kind":"Shader","Guid":"a1ace64b6cb84e3588046ff8d330f5aa","Versions":{"SHDR":1},"Dependencies":[]}
Shader "SSDTemporalAccumulation"
{
    // The screen-space denoiser's TEMPORAL ACCUMULATION, every signal (UE SSDTemporalAccumulation.usf).
    //  1) REPROJECTION. The history is read where the pixel's signal was last frame. For reflections that is the
    //     REFLECTED point (UE's reflection reprojection): what lies d beyond the surface along the view ray (the
    //     virtual image a mirror forms; d = the coverage-weighted distance to the hit points of the 2x2 trace
    //     texels nearest the pixel, SsrTraceTexture / TraceRayTexture), projected through last frame's camera - a reflection
    //     stays on what it reflects while the camera moves; with nothing hit, the point at infinity. For diffuse
    //     light d = 0: the surface point itself. The surface's own motion (its velocity less the camera's share)
    //     is added, so a moving surface carries its signal. Each of the four history texels around that point is
    //     read on its own (UE MegaLightsDenoiserTemporal.usf): bilinear weight where the surface that wrote it
    //     stands at this surface's previous view depth, nothing where it does not - the light of a silhouette's
    //     background never enters the foreground's history. With none left the history restarts (count 0).
    //  2) REJECTION (UE HISTORY_REJECTION_VAR_BOUNDARIES): the history is clamped, in luma/chroma (YCoCg) and
    //     coverage, to the mean +- 1.25 standard deviations of this frame's neighbourhood (5x5, 2 px apart); the further the
    //     clamp moved it, the fewer of its samples are kept (UE's rejection factor: the log-luma change, the
    //     chroma change, the coverage change). A disoccluded or changed signal restarts instead of ghosting.
    //  3) ACCUMULATION BY SAMPLE COUNT (UE TargetedSampleCount): the history carries how many frames it holds
    //     (HistoryCountTexture); a frame adds one, and the history may keep at most the target - 1. Reflections target
    //     the specular lobe's footprint in pixels (a sharp lobe needs few samples, a mirror's would be one - it
    //     cannot average what it does not blur), floored at Params.w; diffuse light targets Params.z.
    //     new = (history * kept + current) / (kept + 1); count = kept + 1.
    //  4) MOMENTS (UE MegaLightsDenoiserTemporal.usf, the second moment beside the lighting): the luminance's mean and
    //     mean square accumulate with the same texels and the same count, UNCLAMPED - what the history convolution
    //     reads the signal's own deviation from. One frame's neighbourhood cannot give it: where one pixel in
    //     twenty is lit the 3x3 around an unlit one has no deviation at all, and the light would be weighed away.
    //  5) THE REST CYCLE (GRASS-GI-STILL; View/ViewFrame.hpp RestCycleOf, Common/TemporalAntiFlicker.glslh). In a
    //     view without jitter nothing after this pass integrates the signal, and 2) and 3) never stand: the box of
    //     a noisy frame clamps the history every frame and the count cap lets 1 / target of new noise in for good.
    //     While Cycle.x (the cycle's length) is not 0, a pixel AT REST - the cycle history holds the previous
    //     phase, the history was found on the pixel's own texel, the reprojection moves it less than
    //     kAntiFlickerRestTravelPixels over a whole cycle, and this frame's luminance lies within the closed
    //     cycle's range widened by kAntiFlickerRestExcursion of its width (AntiFlickerCycleRest; one pixel's
    //     "box" is a point) - sums its frames from phase 0; the last phase closes the sum of exactly Length frames
    //     into the mean, written as the history in the same premultiplied form. A pixel at rest on a closed cycle
    //     HOLDS: its own history texel, count and moments are written back unchanged, no clamp, no accumulation.
    //     Any frame not at rest breaks the open cycle and drops the closed one (the history then runs again).
    //     The closed range exists only while the history holds that cycle's mean, so the first close after the
    //     camera stops is tested against no range. Length 0: the cycle images are 1x1 stand-ins never touched,
    //     and 1) - 4) are today's to the bit.
    // Everything is premultiplied (rgb * a, a) - Common/ScreenSpaceDenoise.glslh.

    Compute
    {
        // Shared sampler states (UE shared samplers): each input below is a separate texture read through one of
        // these, bound once by the pass by name and numbered by the program build (SharedSamplerBinding.hpp).
        // Declared before Common/ScreenSpaceDenoise.glslh, whose SSDLoadSceneInfo reads the G-buffer through PointClampSampler.
        Uniform sampler PointClampSampler;
        #include <Common/ScreenSpaceDenoise.glslh>
        #include <Common/SSDHistoryDepth.glslh>
        #include <Common/TemporalAntiFlicker.glslh>

        Uniform(1) texture2D GBufferNormalTexture;   // rgb = world normal, a = roughness
        Uniform(2) texture2D GBufferDepthTexture;    // device depth (nearest)
        Uniform(3) texture2D ReconstructedSignalTexture;          // this frame's reconstruction, premultiplied
        #define ReconstructedSignalTexture sampler2D(ReconstructedSignalTexture, PointClampSampler)
        Uniform(4) texture2D SsrTraceTexture;           // reflections: SSR's half-res trace (a = coverage); diffuse: black
        #define SsrTraceTexture sampler2D(SsrTraceTexture, PointClampSampler)
        Uniform(6) texture2D TraceRayTexture;        // reflections: its hit points (xyz); diffuse: black
        #define TraceRayTexture sampler2D(TraceRayTexture, PointClampSampler)
        Uniform(5) texture2D AccumulatedSignalTexture;         // last frame's accumulation, premultiplied
        #define AccumulatedSignalTexture sampler2D(AccumulatedSignalTexture, PointClampSampler)
        Uniform(7) texture2D HistoryCountTexture;    // last frame's: r = sample count, g = its surface's view depth (cm)
        #define HistoryCountTexture sampler2D(HistoryCountTexture, PointClampSampler)
        Uniform(8) texture2D VelocityTexture;        // NDC current - previous per pixel (View/Velocity.hpp), unjittered
        #define VelocityTexture sampler2D(VelocityTexture, PointClampSampler)
        layout(binding = 9, rgba16f) writeonly uniform image2D NewHistoryTexture;      // premultiplied
        layout(binding = 10, rg16f) writeonly uniform image2D NewHistoryCountTexture;
        // Params2.y = 1: the signal's luminance moments beside its history, r = the mean, g = sqrt(the mean square)
        // (a half holds a light's luminance, not its square); last frame's and this frame's.
        Uniform(11) texture2D HistoryMomentsTexture;
        #define HistoryMomentsTexture sampler2D(HistoryMomentsTexture, PointClampSampler)
        layout(binding = 12, rg16f) writeonly uniform image2D NewHistoryMomentsTexture;
        // 5) THE REST CYCLE's images, last frame's (read at the pixel itself, only with Cycle.z = 1) and this
        // frame's. Sum: rgba = the premultiplied signal summed over the open cycle (its frame count is the phase
        // + 1: a cycle is unbroken only through consecutive phases at rest). Range: xy = the CLOSED cycle's
        // luminance range, zw = the OPEN cycle's; x > y = no closed cycle (the history holds no cycle mean),
        // z > w = the open cycle is broken.
        Uniform(13) texture2D CycleSumHistory;
        #define CycleSumHistory sampler2D(CycleSumHistory, PointClampSampler)
        Uniform(14) texture2D CycleRangeHistory;
        #define CycleRangeHistory sampler2D(CycleRangeHistory, PointClampSampler)
        layout(binding = 15, rgba16f) writeonly uniform image2D NewCycleSum;
        layout(binding = 16, rgba16f) writeonly uniform image2D NewCycleRange;

        // ScreenSpaceDenoiser::ViewUniforms (std140).
        Uniform(0) DenoiserViewUB
        {
        	mat4 ViewProjection;            // THIS frame's world -> clip, unjittered (the velocity's space)
        	mat4 PreviousViewProjection;        // LAST frame's world -> clip, unjittered
        	mat4 InverseJitteredViewProjection; // THIS frame's: world position from GBufferDepthTexture
        };

        PushConstant PushConstants
        {
        	// x = 1 when AccumulatedSignalTexture holds the view's previous frame, y = signal (kSSDSignal*),
        	// z = the most frames a history may hold, w = the fewest a reflection targets
        	vec4 Params;
        	// x = 1 under the traced reflections' gate (ScreenSpaceDenoiser::SignalGate; reflections only),
        	// y = 1 when the signal keeps its luminance moments (ScreenSpaceDenoiser::KeepsMoments), zw unused
        	vec4 Params2;
        	// 5) THE REST CYCLE (ScreenSpaceDenoiser, RestCycleOf this view frame): x = its length (0 = no cycle:
        	// today's path), y = this frame's phase (0 .. x - 1), z = 1 when CycleSumHistory / CycleRangeHistory hold
        	// the previous frame's cycle at the phase before this one, w unused
        	vec4 Cycle;
        };

        LocalSize(8, 8, 1);

        // World point (w = 1) or direction (w = 0, a point at infinity) -> NDC xy through @p viewProj; false
        // behind that camera.
        bool ProjectNdc(mat4 viewProj, vec4 p, out vec2 ndc)
        {
        	const vec4 clip = viewProj * p;
        	if (clip.w <= 0.0)
        		return false;
        	ndc = clip.xy / clip.w;
        	return true;
        }

        vec4 ToRejectionSpace(vec4 s)
        {
        	return vec4(SSDRGBToYCoCg(s.rgb), s.a);
        }

        // 5) No closed cycle (xy) and a broken open one (zw): a low bound above the high one.
        const vec4 kSSDCycleNoRanges = vec4(1.0, 0.0, 1.0, 0.0);

        // Writes the rest cycle's images when the view keeps a cycle (Cycle.x > 0); with none the 1x1 stand-ins
        // bound in their place are never touched.
        void StoreCycle(ivec2 pixel, vec4 sum, vec4 ranges)
        {
        	if (Cycle.x < 0.5)
        		return;
        	imageStore(NewCycleSum, pixel, sum);
        	imageStore(NewCycleRange, pixel, ranges);
        }

        void main()
        {
        	const ivec2 viewSize = textureSize(sampler2D(GBufferNormalTexture, PointClampSampler), 0);
        	const ivec2 pixel    = ivec2(gl_GlobalInvocationID.xy);
        	if (pixel.x >= viewSize.x || pixel.y >= viewSize.y)
        		return;
        	const int signal = int(Params.y + 0.5);
        	if (!SSDPixelHasSignal(signal, texelFetch(sampler2D(GBufferNormalTexture, PointClampSampler), pixel, 0), Params2.x >= 0.5))
        	{
        		imageStore(NewHistoryTexture, pixel, vec4(0.0));
        		imageStore(NewHistoryCountTexture, pixel, vec4(0.0));
        		if (Params2.y >= 0.5)
        			imageStore(NewHistoryMomentsTexture, pixel, vec4(0.0));
        		StoreCycle(pixel, vec4(0.0), kSSDCycleNoRanges);
        		return;
        	}
        	const vec4 current = texelFetch(ReconstructedSignalTexture, pixel, 0);

        	const vec2         size = vec2(viewSize);
        	const vec2         uv   = (vec2(pixel) + 0.5) / size;
        	const SSDSceneInfo ref  = SSDLoadSceneInfo(GBufferNormalTexture, GBufferDepthTexture, InverseJitteredViewProjection,
        	                                           pixel, size);
        	const vec3         V    = SSDViewVector(uv, ref.Position, InverseJitteredViewProjection);

        	const float pixelRadius = SSDPixelWorldRadius(uv, texelFetch(sampler2D(GBufferDepthTexture, PointClampSampler), pixel, 0).r, ref.Position,
        	                                              1.0 / size, InverseJitteredViewProjection);
        	const float viewDepth   = SSDStoredDepth((ViewProjection * vec4(ref.Position, 1.0)).w);
        	const bool  keepsMoments = Params2.y >= 0.5;

        	// --- The targeted sample count. ---
        	float target = Params.z;
        	if (signal == kSSDSignalReflections)
        	{
        		const vec3  nearPoint   = ReconstructWorldPosition(uv, 1.0, InverseJitteredViewProjection);
        		const vec2  radii       = SSDLobePixelRadii(ref.Roughness, abs(dot(ref.Normal, V)), pixelRadius,
        		                                            distance(nearPoint, ref.Position));
        		target = clamp(kSSDPi * radii.x * radii.y, Params.w, Params.z);
        	}

        	// --- Reprojection: the reflected point (d = 0: the surface) plus the surface's own motion. ---
        	float historyCount = 0.0;
        	vec4  history      = vec4(0.0);
        	vec2  moments      = vec2(0.0); // mean, mean square
        	// 5) What the rest test reads of the reprojection: how far it moves the pixel this frame (pixels), and
        	// whether the history texel the pixel stands on was written by this surface.
        	float travelPixels = 0.0;
        	bool  ownTexel     = false;
        	if (Params.x > 0.5)
        	{
        		// The distance to what the pixel reflects: the hits of the 2x2 trace texels around it, weighed by
        		// their coverage (diffuse: no trace, d = 0 - the surface itself).
        		float       d         = 0.0;
        		{
        			const ivec2 traceSize = textureSize(SsrTraceTexture, 0);
        			const vec2  t0        = vec2(pixel) * (vec2(traceSize) / size) - 0.5;
        			float       dSum = 0.0, aSum = 0.0;
        			for (int j = 0; j <= 1; ++j)
        				for (int i = 0; i <= 1; ++i)
        				{
        					const ivec2 t = clamp(ivec2(floor(t0)) + ivec2(i, j), ivec2(0), traceSize - 1);
        					const float a = texelFetch(SsrTraceTexture, t, 0).a;
        					dSum += a * distance(texelFetch(TraceRayTexture, t, 0).xyz, ref.Position);
        					aSum += a;
        				}
        			d = aSum > 0.0 ? dSum / aSum : 0.0;
        		}
        		const vec4  reflected = signal == kSSDSignalReflections && current.a <= 0.0
        		                             ? vec4(-V, 0.0)
        		                             : vec4(ref.Position - V * d, 1.0);
        		vec2 surfaceNow, surfacePrev, reflectedPrev;
        		if (ProjectNdc(ViewProjection, vec4(ref.Position, 1.0), surfaceNow) &&
        		    ProjectNdc(PreviousViewProjection, vec4(ref.Position, 1.0), surfacePrev) &&
        		    ProjectNdc(PreviousViewProjection, reflected, reflectedPrev))
        		{
        			const vec2 objectMotion = texelFetch(VelocityTexture, pixel, 0).xy - (surfaceNow - surfacePrev);
        			const vec2 prevNdc      = reflectedPrev - objectMotion;
        			const vec2 prevUV       = vec2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5); // Y-flipped
        			if (prevUV.x > 0.0 && prevUV.x < 1.0 && prevUV.y > 0.0 && prevUV.y < 1.0)
        			{
        				const float previousDepth =
        				     SSDStoredDepth((PreviousViewProjection * vec4(ref.Position, 1.0)).w);
        				const float tolerance =
        				     SSDHistoryDepthTolerance(previousDepth, pixelRadius, dot(ref.Normal, V));
        				const vec2  texel         = prevUV * size - 0.5;
        				if (Cycle.x > 0.5)
        				{
        					const vec2 ownStored = texelFetch(HistoryCountTexture, pixel, 0).rg;
        					travelPixels         = length((prevUV - uv) * size);
        					ownTexel             = ownStored.x > 0.0 && abs(ownStored.y - previousDepth) <= tolerance;
        				}
        				const ivec2 corner        = ivec2(floor(texel));
        				const vec2  f             = texel - vec2(corner);
        				vec4  historySum = vec4(0.0);
        				vec2  momentSum  = vec2(0.0);
        				float countSum   = 0.0;
        				float weightSum  = 0.0;
        				for (int j = 0; j <= 1; ++j)
        					for (int i = 0; i <= 1; ++i)
        					{
        						const ivec2 t = corner + ivec2(i, j);
        						if (any(lessThan(t, ivec2(0))) || any(greaterThanEqual(t, viewSize)))
        							continue;
        						const vec2  stored = texelFetch(HistoryCountTexture, t, 0).rg;
        						const float w      = (i == 0 ? 1.0 - f.x : f.x) * (j == 0 ? 1.0 - f.y : f.y);
        						if (stored.x <= 0.0 || abs(stored.y - previousDepth) > tolerance)
        							continue;
        						historySum += texelFetch(AccumulatedSignalTexture, t, 0) * w;
        						countSum   += stored.x * w;
        						if (keepsMoments)
        						{
        							const vec2 m = texelFetch(HistoryMomentsTexture, t, 0).rg;
        							momentSum += vec2(m.x, m.y * m.y) * w;
        						}
        						weightSum  += w;
        					}
        				if (weightSum > 0.0)
        				{
        					history      = historySum / weightSum;
        					historyCount = countSum / weightSum;
        					moments      = momentSum / weightSum;
        				}
        			}
        		}
        	}

        	// --- 5) The rest test, on the reprojection alone (before the rejection, which measures this frame's
        	// noise, not a change of the scene): the cycle history holds the previous phase, the history was found
        	// on the pixel's own texel, the pixel travels under kAntiFlickerRestTravelPixels over a whole cycle, and
        	// with a closed cycle this frame's luminance lies within its range (AntiFlickerCycleRest: the closed
        	// range's width is its travel, one pixel's box is a point). ---
        	const float cycleLength  = Cycle.x;
        	const float cyclePhase   = Cycle.y;
        	const float luminance    = SSDLuminance(current.rgb);
        	vec4        prevCycleSum = vec4(0.0);
        	vec4        prevRanges   = kSSDCycleNoRanges;
        	if (cycleLength > 0.5 && Cycle.z > 0.5)
        	{
        		prevCycleSum = texelFetch(CycleSumHistory, pixel, 0);
        		prevRanges   = texelFetch(CycleRangeHistory, pixel, 0);
        	}
        	const bool closedCycle = prevRanges.x <= prevRanges.y;
        	const bool inRange     = !closedCycle ||
        	                         AntiFlickerCycleRest(prevRanges.xy, prevRanges.y - prevRanges.x, vec2(luminance),
        	                                              travelPixels, cycleLength, 0.0);
        	const bool atRest = cycleLength > 0.5 && Cycle.z > 0.5 && historyCount > 0.0 && ownTexel &&
        	                    travelPixels * cycleLength < kAntiFlickerRestTravelPixels && inRange;
        	const bool hold   = atRest && closedCycle;

        	vec4  next;
        	float count;
        	if (hold)
        	{
        		// The closed cycle's mean stands: the pixel's own history texel, its count and its moments as they
        		// are - no clamp, no accumulation.
        		next  = texelFetch(AccumulatedSignalTexture, pixel, 0);
        		count = texelFetch(HistoryCountTexture, pixel, 0).r;
        		if (keepsMoments)
        		{
        			const vec2 m = texelFetch(HistoryMomentsTexture, pixel, 0).rg;
        			moments      = vec2(m.x, m.y * m.y);
        		}
        	}
        	else
        	{
        		// --- Rejection: clamp to the variance box, keep fewer samples the further it moved. ---
        		if (historyCount > 0.0)
        		{
        			// The neighbourhood's first and second moments: 5x5 taps two pixels apart. The reconstruction
        			// shares most of its trace texels between adjacent pixels, so a 3x3 box of it (UE's rejection
        			// set, taken over decorrelated samples) is spatially correlated: its spread is far below the
        			// frame-to-frame noise and the box would reject converged history every frame. Taps that far
        			// apart read other texel sets.
        			vec4 m1 = vec4(0.0);
        			vec4 m2 = vec4(0.0);
        			for (int y = -2; y <= 2; ++y)
        				for (int x = -2; x <= 2; ++x)
        				{
        					const vec4 s = ToRejectionSpace(texelFetch(ReconstructedSignalTexture,
        					                                           clamp(pixel + ivec2(x, y) * 2, ivec2(0), viewSize - 1), 0));
        					m1 += s;
        					m2 += s * s;
        				}
        			m1 /= 25.0;
        			m2 /= 25.0;
        			const vec4 stdDev = sqrt(abs(m2 - m1 * m1));
        			const vec4 boxMin = m1 - 1.25 * stdDev;
        			const vec4 boxMax = m1 + 1.25 * stdDev;

        			const vec4 transformed = ToRejectionSpace(history);
        			const vec4 clamped     = clamp(transformed, boxMin, boxMax);
        			const vec4 diff        = abs(clamped - transformed);
        			float rejection = abs(log2(1.0 + max(clamped.x, 0.0)) - log2(1.0 + max(transformed.x, 0.0)));
        			rejection = max(rejection, max(diff.y, diff.z) / (1.0 + max(clamped.x, 0.0)));
        			rejection = max(rejection, diff.w);
        			historyCount *= clamp(1.0 - rejection, 0.0, 1.0);
        			// Back to RGB: Y + Co - Cg, Y + Cg, Y - Co - Cg.
        			history = vec4(clamped.x + clamped.y - clamped.z, clamped.x + clamped.z,
        			               clamped.x - clamped.y - clamped.z, clamped.w);
        			history = max(history, vec4(0.0));
        		}

        		// --- Accumulation by sample count. ---
        		const float kept = min(historyCount, max(target - 1.0, 0.0));
        		next  = (history * kept + current) / (kept + 1.0);
        		count = kept + 1.0;
        		if (keepsMoments)
        			moments = (moments * kept + vec2(luminance, luminance * luminance)) / (kept + 1.0);
        	}

        	// --- 5) The cycle: phase 0 opens it at a pixel at rest, every later phase at rest adds to an unbroken
        	// one (unbroken at phase p = p + 1 frames summed: the cycle history is read only at the phase after its
        	// own), anything else breaks it. The last phase closes it into the mean of its Length frames, which
        	// becomes the history (premultiplied, as the accumulation keeps it) and the closed range. ---
        	vec4 cycleSum = vec4(0.0);
        	vec4 ranges   = kSSDCycleNoRanges;
        	if (atRest)
        	{
        		if (cyclePhase < 0.5)
        		{
        			cycleSum  = current;
        			ranges.zw = vec2(luminance);
        		}
        		else if (prevRanges.z <= prevRanges.w)
        		{
        			cycleSum  = prevCycleSum + current;
        			ranges.zw = vec2(min(prevRanges.z, luminance), max(prevRanges.w, luminance));
        		}
        		// The closed cycle stays while its mean is held; a pixel at rest without one gets one only by a close.
        		if (hold)
        			ranges.xy = prevRanges.xy;
        		if (cyclePhase > cycleLength - 1.5 && ranges.z <= ranges.w)
        		{
        			next      = cycleSum / cycleLength;
        			ranges.xy = ranges.zw;
        			ranges.zw = kSSDCycleNoRanges.zw;
        			cycleSum  = vec4(0.0);
        		}
        	}

        	imageStore(NewHistoryTexture, pixel, next);
        	imageStore(NewHistoryCountTexture, pixel, vec4(count, viewDepth, 0.0, 0.0));
        	if (keepsMoments)
        		imageStore(NewHistoryMomentsTexture, pixel, vec4(moments.x, sqrt(moments.y), 0.0, 0.0));
        	StoreCycle(pixel, cycleSum, ranges);
        }
    }
}
