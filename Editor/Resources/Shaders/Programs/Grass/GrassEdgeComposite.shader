// DesertAsset {"Kind":"Shader","Guid":"acdd63c29428411a9d1af0a4e5f6b986","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-ROOT, GRASS-MOTION - "Grass: Edge Composite" (View/BladeEdgeComposite.hpp WHERE IT RUNS).
Shader "GrassEdgeComposite"
{
    Compute
    {
        // THE BLADE'S AREA OF A PIXEL (E. Persson, "Geometry Buffer Anti-Aliasing" and "Phone-wire AA", GPU Pro 3,
        // 2012). The raster gave every pixel to one surface whole; the two grass visibility resolves wrote, for
        // each pixel a grass surface owns - a blade or a masked mesh card - how much of its own pixel and of its two
        // axis neighbours that surface covers ("Grass.BladeEdge"). The format, every share, the order and what
        // this pass does with them are stated once in Common/BladeEdgeCoverage.glslh (THE LAW, THE ORDER, WHAT THE
        // READER DOES WITH A TEXEL); this pass is that reading and restates none of it. Nothing here tells a blade
        // from a card: the pass reads the edge texels and the scene depth only, and turns the lit scene colour into
        // the colour of the areas.
        // No frame index, no jitter, no history: the same pose gives the same colour, which is what every
        // anti-aliasing method after this pass (TAA, TSR, the spatial upscale, none) starts from. Depth is only
        // read and velocity is not this pass's: the pixel still belongs to the surface the raster gave it to.
        // Linear pre-exposed HDR in, the same out: a share of an area is a share of the radiance.

        LocalSize(8, 8, 1);

        #include <Common/BladeEdgeCoverage.glslh>

        // texelFetch only: the shares are the filter, the sampler filters nothing.
        Uniform(3) sampler PointClampSampler;
        Uniform(0) texture2D SceneColorTexture;
        Uniform(1) texture2D BladeEdgeTexture;
        Uniform(4) texture2D SceneDepthTexture; // reversed-Z device depth, the extent of the scene colour
        #define SceneColorTexture sampler2D(SceneColorTexture, PointClampSampler)
        #define BladeEdgeTexture sampler2D(BladeEdgeTexture, PointClampSampler)
        #define SceneDepthTexture sampler2D(SceneDepthTexture, PointClampSampler)
        // ViewTargetFormats::kSceneColor: the qualifier and that constant change together.
        layout(binding = 2, rgba16f) restrict writeonly uniform image2D DestinationColorTexture;

        // The four pixels a blade can hand a share to: one axis step each way (BladeAxisStep).
        const ivec2 kEdgeSteps[4] = ivec2[4](ivec2(1, 0), ivec2(-1, 0), ivec2(0, 1), ivec2(0, -1));

        bool InFrame(const ivec2 p, const ivec2 size)
        {
            return p.x >= 0 && p.y >= 0 && p.x < size.x && p.y < size.y;
        }

        // The owner's remainder: of its two axis neighbours @p lower and @p upper, those the blade (scene depth
        // @p bladeDepth) stands in front of; the farther of them gives the colour behind the blade. False when
        // neither qualifies (both nearer, at the blade's depth or off the frame): the pixel keeps its colour.
        bool BehindAlongAxis(const ivec2 lower, const ivec2 upper, const ivec2 size, const float bladeDepth,
                             out vec3 behind)
        {
            const bool  lowerIn     = InFrame(lower, size);
            const bool  upperIn     = InFrame(upper, size);
            const float lowerDepth  = lowerIn ? texelFetch(SceneDepthTexture, lower, 0).r : 0.0;
            const float upperDepth  = upperIn ? texelFetch(SceneDepthTexture, upper, 0).r : 0.0;
            const bool  lowerBehind = lowerIn && BladeEdgeInFront(bladeDepth, lowerDepth);
            const bool  upperBehind = upperIn && BladeEdgeInFront(bladeDepth, upperDepth);
            if (!lowerBehind && !upperBehind)
            {
                behind = vec3(0.0);
                return false;
            }
            // Reversed-Z: the farther surface has the smaller depth. With both behind the blade the upper one is
            // taken only when it is strictly farther, so the choice is the same every frame.
            const bool fromUpper = upperBehind && (!lowerBehind || BladeEdgeInFront(lowerDepth, upperDepth));
            behind = texelFetch(SceneColorTexture, fromUpper ? upper : lower, 0).rgb;
            return true;
        }

        void main()
        {
            const ivec2 size  = imageSize(DestinationColorTexture);
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            if (!InFrame(pixel, size))
                return;

            const vec4      own   = texelFetch(SceneColorTexture, pixel, 0);
            const float     depth = texelFetch(SceneDepthTexture, pixel, 0).r;
            const BladeEdge edge  = BladeEdgeDecode(texelFetch(BladeEdgeTexture, pixel, 0));
            vec3            color = own.rgb;
            if (edge.Owned && edge.Own < 1.0)
            {
                const ivec2 axisStep = BladeAxisStep(edge.AxisY);
                vec3        behind;
                if (BehindAlongAxis(pixel - axisStep, pixel + axisStep, size, depth, behind))
                    color = own.rgb * edge.Own + behind * (1.0 - edge.Own);
            }

            // Every pixel, a blade's own or not: what the blade of each of its four neighbours hands it along that
            // blade's axis, when that blade stands in front of this pixel's surface; together at most the pixel.
            vec3  handed = vec3(0.0);
            float total  = 0.0;
            for (int i = 0; i < 4; ++i)
            {
                const ivec2 from = pixel + kEdgeSteps[i];
                if (!InFrame(from, size))
                    continue;
                const float share =
                    BladeEdgeHandedAlong(BladeEdgeDecode(texelFetch(BladeEdgeTexture, from, 0)), -kEdgeSteps[i]);
                if (share <= 0.0 || !BladeEdgeInFront(texelFetch(SceneDepthTexture, from, 0).r, depth))
                    continue;
                handed += texelFetch(SceneColorTexture, from, 0).rgb * share;
                total  += share;
            }
            if (total > 0.0)
            {
                const float covered = min(total, 1.0);
                color = color * (1.0 - covered) + handed * (covered / total);
            }
            imageStore(DestinationColorTexture, pixel, vec4(color, own.a));
        }
    }
}
