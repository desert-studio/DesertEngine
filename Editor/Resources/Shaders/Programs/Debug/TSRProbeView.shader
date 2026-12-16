// DesertAsset {"Kind":"Shader","Guid":"a8ce844b500a4eb5bf82b84a67c8506d","Versions":{"SHDR":1},"Dependencies":[]}
Shader "TSRProbeView"
{
    Compute
    {
        // TSR.ProbeView, the "TSR Probe" view mode (DeferredDebugMode::TSRProbe; UE TSRVisualize.usf,
        // r.TSR.Visualize): TemporalSuperResolution::AddPasses dispatches it over the resolve grid in place of the
        // chain's output. Each output pixel shows the history texel under it, nearest - one texel's verdict is one
        // colour, never a blend of two: red = rebuilt from this frame alone, green = the share of the history kept,
        // blue = the noise filter (Common/TSRRebuild.glslh TsrProbePack, written by the TSR_PROBE 1 variant of
        // TSR.UpdateHistory). The view is display-referred (DebugViewState.hpp IsDisplayReferredView): the shares
        // reach the tonemap as they are.
        LocalSize(8, 8, 1);

        #extension GL_EXT_samplerless_texture_functions : require // texelFetch, no sampler
        #include <Common/TSRCommon.glslh>
        #include <Common/TSRRebuild.glslh>

        Uniform(1) texture2D ProbeTexture; // TSR.Probe, HistoryExtent, RGBA16F
        layout(binding = 2, rgba16f) restrict writeonly uniform image2D OutputTexture; // the resolve grid

        void main()
        {
            const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
            if (any(greaterThanEqual(pixel, ivec2(OutputSize))))
                return;
            const ivec2 texel = clamp(ivec2((vec2(pixel) + 0.5) * HistorySize / OutputSize), ivec2(0),
                                      ivec2(HistorySize) - ivec2(1));
            imageStore(OutputTexture, pixel, vec4(TsrProbeColour(texelFetch(ProbeTexture, texel, 0)), 1.0));
        }
    }
}
