// DesertAsset {"Kind":"Shader","Guid":"eb0a4c9802ec402c905865c171a87576","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-AA-PAR - "Shadows: Sun Visibility Filter X" / "... Filter Y" (View/SunVisibilityResolve.hpp THE PASSES).
Shader "SunVisibilityFilter"
{
    Compute
    {
        // THE RECONSTRUCTION HALF OF INTERLEAVED SAMPLING (A. Keller, W. Heidrich, "Interleaved Sampling", EGSR
        // 2001; J. Jimenez, "Next Generation Post Processing in Call of Duty: Advanced Warfare", SIGGRAPH 2014).
        // Every pixel of "Shadows.SunVisibilityRaw" holds ONE sample set of the sun's visibility: the contact march
        // started at an offset dithered by the pixel, the mask cast a few cone rays hashed by the pixel. The pixels
        // around it hold the other sets; this pass averages them along one axis (m_PushConstants.Axis), the second
        // dispatch along the other, so each pixel ends with 5 x 5 = 25 sets: the integral a temporal method
        // converges to over frames, taken over neighbours instead - no history, no frame index, no jitter, the same
        // in every anti-aliasing method.
        //   Five taps on the axis (the pixel and two each way), EQUAL weights: equal weights keep the mean of the
        //   samples, so the field's average light is the one the temporal methods converge to.
        //   A tap counts only when its view depth is within kSunVisibilitySameSurface of the centre's: the canopy's
        //   neighbours are the same surface's other samples, a wall behind the field is another surface.
        //   g (the contact factor) skips a tap whose r is 0: no march ran there (Programs/Shadows/SunContactTrace
        //   .shader), its g of 1 is not a sample. On the second axis r is the first axis' average; an average of 0
        //   means every tap it took held a raw 0, so the rule is the same.
        //   A pixel whose only accepted tap is itself keeps its value.

        LocalSize(8, 8, 1);

        Uniform sampler PointClampSampler; // texelFetch only: the weights are the filter
        Uniform(0) texture2D SunVisibilityIn; // rg: r = the sun's mask, g = its contact factor (1 = lit)
        #define SunVisibilityIn sampler2D(SunVisibilityIn, PointClampSampler)
        Uniform(1) texture2D GBufferDepthTexture; // device depth, reversed-Z (0 = nothing drawn)
        #define GBufferDepthTexture sampler2D(GBufferDepthTexture, PointClampSampler)
        // Two UNORM8 channels at the render extent (the qualifier and the node's format change together).
        layout(binding = 2, rg8) restrict writeonly uniform image2D SunVisibilityOut;

        PushConstant SunVisibilityFilterPush
        {
        	ivec2 Axis; // (1, 0): the X pass, (0, 1): the Y pass
        }
        m_PushConstants;

        // How far a tap's view depth may stand from the centre's and still be the same surface: 3 %.
        const float kSunVisibilitySameSurface = 0.03;
        // The taps each way along the axis.
        const int kSunVisibilityRadius = 2;

        // True when the tap at device depth @p tap is the surface of the centre at device depth @p centre.
        // A reversed-Z perspective depth is d = n (f - z) / (z (f - n)) (Core/Projection.hpp), so the view depth z is
        // proportional to 1 / d to within z / f - under 0.1 % at 50 m before the 50 km far plane: the relative test
        // |z_tap - z_centre| <= 3 % z_centre is |d_centre - d_tap| <= 3 % d_tap, with no matrix. A tap with nothing
        // drawn (d = 0, the sky) is never the centre's surface.
        bool SameSurface(const float centre, const float tap)
        {
        	return tap > 0.0 && abs(centre - tap) <= kSunVisibilitySameSurface * tap;
        }

        void main()
        {
        	const ivec2 size  = imageSize(SunVisibilityOut);
        	const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
        	if (pixel.x >= size.x || pixel.y >= size.y)
        		return;

        	const vec2  own         = texelFetch(SunVisibilityIn, pixel, 0).rg;
        	const float centreDepth = texelFetch(GBufferDepthTexture, pixel, 0).r;
        	// Nothing drawn: the lighting never reads the texel; it keeps its value.
        	if (centreDepth <= 0.0)
        	{
        		imageStore(SunVisibilityOut, pixel, vec4(own, 0.0, 0.0));
        		return;
        	}

        	const ivec2 axis        = m_PushConstants.Axis;
        	float       maskSum     = 0.0;
        	float       maskTaps    = 0.0;
        	float       contactSum  = 0.0;
        	float       contactTaps = 0.0;
        	for (int i = -kSunVisibilityRadius; i <= kSunVisibilityRadius; ++i)
        	{
        		const ivec2 tap = pixel + axis * i;
        		if (tap.x < 0 || tap.y < 0 || tap.x >= size.x || tap.y >= size.y)
        			continue;
        		if (i != 0 && !SameSurface(centreDepth, texelFetch(GBufferDepthTexture, tap, 0).r))
        			continue;
        		const vec2 value = i == 0 ? own : texelFetch(SunVisibilityIn, tap, 0).rg;
        		maskSum  += value.r;
        		maskTaps += 1.0;
        		if (value.r > 0.0)
        		{
        			contactSum  += value.g;
        			contactTaps += 1.0;
        		}
        	}
        	// maskTaps >= 1: the centre is always its own surface.
        	const float mask    = maskSum / maskTaps;
        	const float contact = contactTaps > 0.0 ? contactSum / contactTaps : own.g;
        	imageStore(SunVisibilityOut, pixel, vec4(mask, contact, 0.0, 0.0));
        }
    }
}
