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
        // SP_TEMPORAL_NO_HISTORY (a frame without the view's previous set, UE !VALID_HISTORY): slots 4 and 8..11
        // are not declared - nothing stands in for the history - and the new set starts at this frame's value.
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
        Uniform(16) utexture2D GBufferShadingWord;     // the foliage flag (DesertHasBackfaceDiffuse)
        #define GBufferShadingWord usampler2D(GBufferShadingWord, PointClampSampler)

        #include <Generated/ShadingModels.glslh>
#ifdef SP_TEMPORAL_NO_HISTORY
        #define SCREEN_PROBE_FOLIAGE_DECLARED
#else
        #define SCREEN_PROBE_HISTORY_DECLARED
#endif
        #include <Common/ScreenProbeTemporal.glslh>

        void main()
        {
            const ivec2 pixel  = ivec2( gl_GlobalInvocationID.xy );
            if ( any( greaterThanEqual( pixel, ivec2( giFrame.screen.xy ) ) ) )
                return;
            const vec4 gb = texelFetch( GBufferBTexture, pixel, 0 );
            if ( dot( gb.xyz, gb.xyz ) <= 0.001 )
            {
                imageStore( NewHistoryDiffuseIndirect, pixel, vec4( 0.0 ) );
                imageStore( NewHistoryRoughSpecularIndirect, pixel, vec4( 0.0 ) );
                imageStore( NewHistoryBackfaceDiffuseIndirect, pixel, vec4( 0.0 ) );
                imageStore( NewHistoryGuide, pixel, vec4( 0.0 ) );
                return;
            }
            const vec2  uv       = ( vec2( pixel ) + 0.5 ) * giFrame.screen.zw;
            const float depth    = texelFetch( GBufferDepthTexture, pixel, 0 ).r;
            const vec3  p        = ReconstructWorldPosition( uv, depth, giFrame.invViewProjection );
            const vec3  n        = normalize( gb.xyz );
            const float distance = max( length( p - giFrame.camera.xyz ), 1e-3 );
            const bool  foliage  = SPPixelIsFoliage( pixel );

            vec3        diffuse       = texelFetch( DiffuseIndirect, pixel, 0 ).rgb;
            const vec4  newSpecular   = texelFetch( RoughSpecularIndirect, pixel, 0 );
            vec3        specular      = newSpecular.rgb;
            const float lightIsMoving = newSpecular.a;
            vec3        backface      = texelFetch( BackfaceDiffuseIndirect, pixel, 0 ).rgb;

            float frames        = 0.0;
            float fastUpdateOut = 0.0; // UE OutFastUpdateModeAmount: this frame's amount, into the history
#ifndef SP_TEMPORAL_NO_HISTORY
            // Reprojected and tested once, by the history classification (UE's PackedPixelData).
            const SPHistoryTaps taps = SPUnpackHistoryTaps( texelFetch( ScreenProbeHistoryTaps, pixel, 0 ).xy );
            // UE (VALID_HISTORY): this frame's amount from the moving share, held at least at the history's (it
            // stabilises the amount and keeps propagating around where the moving object was last frame).
            const vec4 historySpecular = SPHistoryAverage( RoughSpecularIndirectHistory, taps );
            fastUpdateOut              = SPFastUpdateModeAmount( lightIsMoving, screenProbeParams.temporal.y );
            const float fastUpdate =
                 max( fastUpdateOut, min( historySpecular.a, screenProbeParams.temporal.y ) );
            if ( SPHistoryAnyValid( taps ) )
            {
                frames = min( min( SPHistoryFrames( taps ) + 1.0, screenProbeParams.temporal.x ),
                              ( 1.0 - fastUpdate ) * screenProbeParams.temporal.x );
                const float alpha = 1.0 / ( 1.0 + frames );
                diffuse  = mix( SPHistoryAverage( DiffuseIndirectHistory, taps ).rgb, diffuse, alpha );
                specular = mix( historySpecular.rgb, specular, alpha );
                backface = mix( SPHistoryAverage( BackfaceDiffuseIndirectHistory, taps ).rgb, backface, alpha );
            }
#endif
            imageStore( NewHistoryDiffuseIndirect, pixel, vec4( diffuse, distance ) );
            imageStore( NewHistoryRoughSpecularIndirect, pixel, vec4( specular, fastUpdateOut ) );
            imageStore( NewHistoryBackfaceDiffuseIndirect, pixel, vec4( backface, 1.0 ) );
            imageStore( NewHistoryGuide, pixel, vec4( n, SPPackGuideW( frames, foliage ) ) );
        }
    }
}
