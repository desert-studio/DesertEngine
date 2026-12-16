// DesertAsset {"Kind":"Shader","Guid":"3a02605d9d834e589e5e39869562f1e3","Versions":{"SHDR":1},"Dependencies":[]}
// Ported from UE 5.8 Shaders/Private/Lumen/LumenScreenProbeGatherTemporal.usf ScreenProbeTemporalReprojectionCS
// (the history weights, NumFramesAccumulated and the 1 / (1 + frames) blend of the diffuse, rough specular and
// backface diffuse), adapted: the history taps come packed from this frame's history classification
// (ScreenProbeDisocclusion, Common/ScreenProbeTemporal.glslh SPHistoryReproject - UE's classification pass and
// PackedPixelData: depth reprojected by the velocity's depth, the foliage threshold and material test); the
// fast-update mode as UE's (:486-500: LightIsMoving - the traces' moving share, ScreenProbeFilter, interpolated by
// the integrate into the rough specular's alpha - turns into a fast-update amount that caps the frames the history
// may hold; the amount kept in the new rough specular history's alpha, UE's FastUpdateMode_NumFramesAccumulated)
// without its neighbourhood clamp (UE r.Lumen.ScreenProbeGather.Temporal.FastUpdateModeUseNeighborhoodClamp,
// off by default). The short-range AO keeps its own history (ScreenProbeShortRangeAO, the same packed taps and
// the same 1 / (1 + frames) blend), which the integrate already multiplied into the diffuse and specular.
// THE SCREEN PROBE GATHER, TEMPORAL FILTER: one thread per G-buffer pixel. The integrated lighting of this frame
// blended with the pixel's reprojected history, by how many frames the history holds: a pixel the history does
// not hold (disoccluded, off-screen last frame, a cut) restarts at this frame's value and converges in a few
// frames (1/2, 1/3, ...), a held one keeps up to screenProbeParams.temporal.x - fewer where the probes'
// rays hit something moving relative to them (fast update: moving lighting leaves no trail). Writes the view's new
// history set (SceneViewState ScreenProbeGatherHistory), which the deferred composite reads this frame.
// RESTIR-GI LAND: the screen probes' own integrates carry this filter fused in (ScreenProbeIntegrate
// SP_INTEGRATE_TEMPORAL, FPS-SP-INTEGRATE), so this pass is the ReSTIR final gather's: its resolve
// (ReSTIRGIResolve) writes the three intermediates, which no integrate thread holds to blend in place.
// GRASS-GI-STILL: the blend and the view's rest cycle are one function for both passes (Common/ScreenProbeTemporal.glslh
// SPTemporalResolve, SPTemporalStore): this pass only reads its inputs and writes the result.
Shader "ScreenProbeTemporal"
{
    Compute
    {
        LocalSize(8, 8, 1);

        #include <Common/GIFrame.glslh>
        #include <Common/ScreenProbes.glslh>
        #include <Common/ReconstructPosition.glslh>

        ReadBuffer(0) ScreenProbeParamsUB
        {
            ScreenProbeParams screenProbeParams;
        };
        ReadBuffer(1) GIFrameUB
        {
            GIFrame giFrame;
        };
        Uniform sampler PointClampSampler;
        Uniform(2) texture2D GBufferDepthTexture;
        #define GBufferDepthTexture sampler2D(GBufferDepthTexture, PointClampSampler)
        Uniform(3) texture2D GBufferBTexture;
        #define GBufferBTexture sampler2D(GBufferBTexture, PointClampSampler)
#ifndef SP_TEMPORAL_NO_HISTORY
        Uniform(4) utexture2D ScreenProbeHistoryTaps;  // the packed taps (ScreenProbeDisocclusion, this frame)
        #define ScreenProbeHistoryTaps usampler2D(ScreenProbeHistoryTaps, PointClampSampler)
#endif
        Uniform(5) texture2D DiffuseIndirect;          // this frame's integrate
        #define DiffuseIndirect sampler2D(DiffuseIndirect, PointClampSampler)
        Uniform(6) texture2D RoughSpecularIndirect;    // .a = LightIsMoving (ScreenProbeIntegrate)
        #define RoughSpecularIndirect sampler2D(RoughSpecularIndirect, PointClampSampler)
        Uniform(7) texture2D BackfaceDiffuseIndirect;
        #define BackfaceDiffuseIndirect sampler2D(BackfaceDiffuseIndirect, PointClampSampler)
        // SP_TEMPORAL_NO_HISTORY (a frame without the view's previous set, UE !VALID_HISTORY): slots 4, 8..11 and
        // 17..20 are not declared - nothing stands in for the history - and the new set starts at this frame's value
        // with a broken cycle.
#ifndef SP_TEMPORAL_NO_HISTORY
        Uniform(8) texture2D DiffuseIndirectHistory;   // the view's previous set
        Uniform(9) texture2D RoughSpecularIndirectHistory; // .a = the fast-update amount
        Uniform(10) texture2D BackfaceDiffuseIndirectHistory;
        Uniform(11) texture2D HistoryGuide;
#endif
        layout(binding = 12, rgba16f) restrict writeonly uniform image2D NewHistoryDiffuseIndirect;
        layout(binding = 13, rgba16f) restrict writeonly uniform image2D NewHistoryRoughSpecularIndirect;
        layout(binding = 14, rgba16f) restrict writeonly uniform image2D NewHistoryBackfaceDiffuseIndirect;
        layout(binding = 15, rgba16f) restrict writeonly uniform image2D NewHistoryGuide;
        // THE REST CYCLE (Common/ScreenProbeTemporal.glslh THE TEMPORAL RESOLVE): the view's previous cycle set (black
        // where it has none) and its new one; 1x1 and never touched while screenProbeParams.temporal.z is 0.
#ifndef SP_TEMPORAL_NO_HISTORY
        Uniform(17) texture2D CycleDiffuseHistory;
        Uniform(18) texture2D CycleSpecularHistory;
        Uniform(19) texture2D CycleBackfaceHistory;
        Uniform(20) texture2D CycleOpenHistory;
#endif
        layout(binding = 21, rgba16f) restrict writeonly uniform image2D NewCycleDiffuse;
        layout(binding = 22, rgba16f) restrict writeonly uniform image2D NewCycleSpecular;
        layout(binding = 23, rgba16f) restrict writeonly uniform image2D NewCycleBackface;
        layout(binding = 24, rg16f) restrict writeonly uniform image2D NewCycleOpen;
        Uniform(16) utexture2D GBufferShadingWord;     // the foliage flag (DesertHasBackfaceDiffuse)
        #define GBufferShadingWord usampler2D(GBufferShadingWord, PointClampSampler)

        #include <Generated/ShadingModels.glslh>
#ifdef SP_TEMPORAL_NO_HISTORY
        #define SCREEN_PROBE_FOLIAGE_DECLARED
#else
        #define SCREEN_PROBE_HISTORY_DECLARED
#endif
        #define SCREEN_PROBE_TEMPORAL_RESOLVE
        #include <Common/ScreenProbeTemporal.glslh>

        void main()
        {
            const ivec2 pixel  = ivec2( gl_GlobalInvocationID.xy );
            if ( any( greaterThanEqual( pixel, ivec2( giFrame.screen.xy ) ) ) )
                return;
            const vec4 gb = texelFetch( GBufferBTexture, pixel, 0 );
            if ( dot( gb.xyz, gb.xyz ) <= 0.001 )
            {
                SPTemporalStoreEmpty( pixel );
                return;
            }
            const vec2  uv       = ( vec2( pixel ) + 0.5 ) * giFrame.screen.zw;
            const float depth    = texelFetch( GBufferDepthTexture, pixel, 0 ).r;
            const vec3  p        = ReconstructWorldPosition( uv, depth, giFrame.invViewProjection );
            const float distance = max( length( p - giFrame.camera.xyz ), 1e-3 );
            const vec4  specular = texelFetch( RoughSpecularIndirect, pixel, 0 );
            const SPTemporalResult r =
                 SPTemporalResolve( pixel, texelFetch( DiffuseIndirect, pixel, 0 ).rgb, specular.rgb,
                                    texelFetch( BackfaceDiffuseIndirect, pixel, 0 ).rgb, specular.a );
            SPTemporalStore( pixel, r, normalize( gb.xyz ), distance, SPPixelIsFoliage( pixel ) );
        }
    }
}
