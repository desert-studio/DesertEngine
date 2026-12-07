// DesertAsset {"Kind":"Shader","Guid":"acdd63c29428411a9d1af0a4e5f6b986","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-ROOT - "Grass: Edge Composite" (View/BladeEdgeComposite.hpp WHERE IT RUNS).
Shader "GrassEdgeComposite"
{
    Compute
    {
        // THE BLADE'S AREA OF A PIXEL (E. Persson, "Geometry Buffer Anti-Aliasing" and "Phone-wire AA", GPU Pro 3,
        // 2012). The raster gave every pixel to one surface whole; the two grass visibility resolves wrote, for
        // each pixel a grass surface owns - a blade (its strip outline or mask cut) or a masked mesh card (its mask
        // cut, GRASS-FLICKER-FINAL) - where its nearest edge runs and how opaque it is ("Grass.BladeEdge",
        // Common/BladeEdgeCoverage.glslh - the format, every share and the order below are that file's, none is
        // restated here; "blade" below is any such owner). Nothing here tells a blade from a card: the pass reads
        // the edge texels and the scene depth only. This pass turns the lit scene colour into the colour of the
        // areas:
        //   a pixel a blade OWNS keeps BladeEdgeOwnShare of itself, the rest is what lies behind the blade;
        //   EVERY pixel then takes BladeEdgeNeighbourShare from each of its four neighbours whose blade's nearest
        //   edge faces it and stands in front of it (the raster missed this pixel's centre, the blade still
        //   covers part of it) - the ground behind a blade and a farther blade's own pixel alike.
        // The scene depth gives the order (BladeEdgeInFront): a blade behind a fence, a character or a nearer
        // blade hands that surface nothing and is not thinned against it.
        // The interior of a blade at full opacity has a share of 1 and is written back untouched unless a nearer
        // blade's edge crosses it. No frame index, no jitter, no history: the same pose gives the same colour,
        // which is what every anti-aliasing method after this pass (TAA, TSR, the spatial upscale, none) starts
        // from. Depth is only read and velocity is not this pass's: the pixel still belongs to the surface the
        // raster gave it to. Linear pre-exposed HDR in, the same out: a share of an area is a share of the
        // radiance.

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

        // The four pixels a blade can share an edge with (BladeEdgeNeighbour steps one axis).
        const ivec2 kEdgeSteps[4] = ivec2[4](ivec2(1, 0), ivec2(-1, 0), ivec2(0, 1), ivec2(0, -1));

        bool InFrame(const ivec2 p, const ivec2 size)
        {
            return p.x >= 0 && p.y >= 0 && p.x < size.x && p.y < size.y;
        }

        // WHAT LIES BEHIND THE BLADE of @p pixel (scene depth @p bladeDepth, nearest edge toward the neighbour
        // @p toward): the colour the blade's uncovered part of its pixel shows. The neighbour across the edge when
        // the blade stands in front of it. When that neighbour is the nearer surface the blade's edge is hidden
        // by it and its colour is not behind the blade; the pixel opposite is then the other candidate (the far
        // side of a thin blade, the same blade's interior of a wide one) and the farther of the two is taken - a
        // blade thinner than its strip never covers its whole pixel, whatever stands around it. At the frame's
        // border one of the two is missing and the other counts only when the blade stands in front of it.
        // False when no pixel qualifies: the blade's pixel keeps its colour.
        bool BehindBlade(const ivec2 pixel, const ivec2 toward, const ivec2 size, const float bladeDepth,
                         out vec3 behind)
        {
            const ivec2 across   = pixel + toward;
            const ivec2 opposite = pixel - toward;
            ivec2       from     = across;
            bool        found    = false;
            if (InFrame(across, size))
            {
                const float acrossDepth = texelFetch(SceneDepthTexture, across, 0).r;
                found                   = BladeEdgeInFront(bladeDepth, acrossDepth);
                if (!found && InFrame(opposite, size))
                {
                    found = true;
                    if (BladeEdgeInFront(acrossDepth, texelFetch(SceneDepthTexture, opposite, 0).r))
                        from = opposite;
                }
            }
            else if (InFrame(opposite, size))
            {
                from  = opposite;
                found = BladeEdgeInFront(bladeDepth, texelFetch(SceneDepthTexture, opposite, 0).r);
            }
            behind = found ? texelFetch(SceneColorTexture, from, 0).rgb : vec3(0.0);
            return found;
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
            if (edge.Owned)
            {
                // The owner: the blade's share of its own pixel; the rest shows what lies behind the blade.
                const float share = BladeEdgeOwnShare(edge);
                vec3        behind;
                if (share < 1.0 && BehindBlade(pixel, BladeEdgeNeighbour(edge.Offset), size, depth, behind))
                    color = own.rgb * share + behind * (1.0 - share);
            }

            // The neighbour, a blade's own pixel or not: what each blade beside it hands over. Only a blade whose
            // nearest edge faces THIS pixel and which stands in front of this pixel's surface does; two blades
            // can reach in from two sides, and together they cover at most the pixel.
            vec3  handed = vec3(0.0);
            float total  = 0.0;
            for (int i = 0; i < 4; ++i)
            {
                const ivec2 from = pixel + kEdgeSteps[i];
                if (!InFrame(from, size))
                    continue;
                const BladeEdge theirs = BladeEdgeDecode(texelFetch(BladeEdgeTexture, from, 0));
                if (!theirs.Owned || BladeEdgeNeighbour(theirs.Offset) != -kEdgeSteps[i])
                    continue;
                const float share = BladeEdgeNeighbourShare(theirs);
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
