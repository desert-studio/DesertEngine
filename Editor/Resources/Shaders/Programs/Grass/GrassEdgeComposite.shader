// DesertAsset {"Kind":"Shader","Guid":"acdd63c29428411a9d1af0a4e5f6b986","Versions":{"SHDR":1},"Dependencies":[]}
// GRASS-ROOT - "Grass: Edge Composite" (View/BladeEdgeComposite.hpp WHERE IT RUNS).
Shader "GrassEdgeComposite"
{
    Compute
    {
        // THE BLADE'S AREA OF A PIXEL (E. Persson, "Geometry Buffer Anti-Aliasing" and "Phone-wire AA", GPU Pro 3,
        // 2012). The raster gave every pixel to one surface whole; the grass visibility resolve wrote, for each
        // pixel a blade owns, where the blade's nearest edge runs and how opaque the blade is ("Grass.BladeEdge",
        // Common/BladeEdgeCoverage.glslh - the format and every share below are that file's, none is restated
        // here). This pass turns the lit scene colour into the colour of the areas:
        //   a pixel a blade OWNS keeps BladeEdgeOwnShare of itself, the rest is the pixel across the edge;
        //   a pixel no blade owns takes BladeEdgeNeighbourShare from each of its four neighbours whose blade's
        //   nearest edge faces it (the raster missed this pixel's centre, the blade still covers part of it).
        // The interior of a blade at full opacity has a share of 1 and is written back untouched, so nothing but
        // the edges changes. No frame index, no jitter, no history: the same pose gives the same colour, which is
        // what every anti-aliasing method after this pass (TAA, TSR, the spatial upscale, none) starts from.
        // Depth and velocity are not this pass's: the pixel still belongs to the surface the raster gave it to.
        // Linear pre-exposed HDR in, the same out: a share of an area is a share of the radiance.

        LocalSize(8, 8, 1);

        #include <Common/BladeEdgeCoverage.glslh>

        // texelFetch only: the shares are the filter, the sampler filters nothing.
        Uniform(3) sampler PointClampSampler;
        Uniform(0) texture2D SceneColorTexture;
        Uniform(1) texture2D BladeEdgeTexture;
        #define SceneColorTexture sampler2D(SceneColorTexture, PointClampSampler)
        #define BladeEdgeTexture sampler2D(BladeEdgeTexture, PointClampSampler)
        // ViewTargetFormats::kSceneColor: the qualifier and that constant change together.
        layout(binding = 2, rgba16f) restrict writeonly uniform image2D DestinationColorTexture;

        // The four pixels a blade can share an edge with (BladeEdgeNeighbour steps one axis).
        const ivec2 kEdgeSteps[4] = ivec2[4](ivec2(1, 0), ivec2(-1, 0), ivec2(0, 1), ivec2(0, -1));

        bool InFrame(const ivec2 p, const ivec2 size)
        {
            return p.x >= 0 && p.y >= 0 && p.x < size.x && p.y < size.y;
        }

        void main()
        {
            const ivec2 size  = imageSize(DestinationColorTexture);
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            if (!InFrame(pixel, size))
                return;

            const vec4      own  = texelFetch(SceneColorTexture, pixel, 0);
            const BladeEdge edge = BladeEdgeDecode(texelFetch(BladeEdgeTexture, pixel, 0));
            vec3            color = own.rgb;
            if (edge.Owned)
            {
                // The owner: the blade's share of its own pixel; the rest shows what lies across the nearest edge.
                const float share  = BladeEdgeOwnShare(edge);
                const ivec2 across = pixel + BladeEdgeNeighbour(edge.Offset);
                if (share < 1.0 && InFrame(across, size))
                    color = own.rgb * share + texelFetch(SceneColorTexture, across, 0).rgb * (1.0 - share);
            }
            else
            {
                // The neighbour: what each blade beside it hands over. Only a blade whose nearest edge faces THIS
                // pixel does; two blades can reach in from two sides, and together they cover at most the pixel.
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
                    handed += texelFetch(SceneColorTexture, from, 0).rgb * share;
                    total  += share;
                }
                if (total > 0.0)
                {
                    const float covered = min(total, 1.0);
                    color = own.rgb * (1.0 - covered) + handed * (covered / total);
                }
            }
            imageStore(DestinationColorTexture, pixel, vec4(color, own.a));
        }
    }
}
